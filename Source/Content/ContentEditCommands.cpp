#include "ContentEditCommands.h"
#include "ContentPatchGeometry.h"
#include "EditableContentSnapshot.h"
#include "../Utils/LegacyNoteGenerator.h"
#include "../Utils/PitchUtils.h"
#include "../Utils/TuningConfig.h"
#include <algorithm>
#include <cmath>
#include <optional>

namespace OpenTune {

namespace {

// 裁到 [0, frameCount) 后按起点排序，合并重叠或相接的帧区间，空区间丢弃。
std::vector<F0FrameRange> mergeFrameRanges(std::vector<F0FrameRange> ranges, int frameCount)
{
    std::vector<F0FrameRange> clipped;
    clipped.reserve(ranges.size());
    for (const auto& range : ranges) {
        const F0FrameRange bounded{std::clamp(range.startFrame, 0, frameCount),
                                   std::clamp(range.endFrameExclusive, 0, frameCount)};
        if (!bounded.isEmpty())
            clipped.push_back(bounded);
    }
    std::sort(clipped.begin(), clipped.end(), [](const F0FrameRange& a, const F0FrameRange& b) {
        return a.startFrame < b.startFrame;
    });
    std::vector<F0FrameRange> merged;
    merged.reserve(clipped.size());
    for (const auto& range : clipped) {
        if (!merged.empty() && range.startFrame <= merged.back().endFrameExclusive)
            merged.back().endFrameExclusive = std::max(merged.back().endFrameExclusive,
                                                       range.endFrameExclusive);
        else
            merged.push_back(range);
    }
    return merged;
}

} // namespace

bool ContentEditCommands::canGenerateNotesOnly(const EditableContentSnapshot& snapshot)
{
    return snapshot.originalF0State == OriginalF0State::Ready && snapshot.hasUsableOriginalF0();
}

std::optional<ContentNoteRangePatch> ContentEditCommands::planGenerateNotesOnly(
    const EditableContentSnapshot& snapshot, const NoteGeneratorParams& params)
{
    if (!canGenerateNotesOnly(snapshot))
        return std::nullopt;

    const auto& curve = *snapshot.pitchCurve;
    const auto& f0 = curve.getOriginalF0();
    const int count = static_cast<int>(f0.size());
    auto generated = LegacyNoteGenerator::generate(
        f0.data(), count, nullptr, 0, count, curve.getHopSize(), curve.getSampleRate(), params);
    if (!LegacyNoteGenerator::validate(generated))
        return std::nullopt;
    for (auto& note : generated)
        if (note.originalPitch > 0.0f)
            note.pitch = note.originalPitch;

    const F0Timeline timeline{curve.getHopSize(), curve.getSampleRate(), count};
    ContentNoteRangePatch patch;
    patch.affectedRange = {0.0, timeline.timeAtFrame(count)};
    for (const auto& note : generated) {
        patch.affectedRange.startSeconds = std::min(patch.affectedRange.startSeconds, note.startTime);
        patch.affectedRange.endSeconds = std::max(patch.affectedRange.endSeconds, note.endTime);
    }
    patch.afterNotesInRange = std::move(generated);
    return patch;
}

std::optional<ContentNoteRangePatch> ContentEditCommands::planInitialNotesOnly(
    const EditableContentSnapshot& snapshot, const NoteGeneratorParams& params)
{
    if (snapshot.noteTopologyInitialized)
        return std::nullopt;
    return planGenerateNotesOnly(snapshot, params);
}

ContentNoteValueEditPlan ContentEditCommands::planNoteValueEdit(
    const std::vector<Note>& notes,
    const ContentNoteValueEditRequest& request) const
{
    ContentNoteValueEditPlan plan;
    plan.notes = notes;
    const float tuningHz = TuningConfig::currentTuningHz();

    const auto setParameter = [](float& field, const std::optional<double>& value) {
        if (!value)
            return false;
        const float target = static_cast<float>(*value);
        if (std::abs(static_cast<double>(field) - target) <= 1.0e-6)
            return false;
        field = target;
        return true;
    };

    for (const auto& edit : request.edits) {
        const auto position = edit.position;
        if (position >= plan.notes.size())
            continue;
        auto& note = plan.notes[position];
        bool changed = false;
        switch (edit.kind) {
            case ContentNoteValueEdit::Kind::TargetPitch: {
                const float pitch = PitchUtils::midiToFreq(static_cast<float>(edit.targetMidi), tuningHz);
                const double currentMidi = PitchUtils::freqToMidi(note.getAdjustedPitch(), tuningHz);
                const double targetMidi = PitchUtils::freqToMidi(pitch, tuningHz);
                if (note.pitchOffset != 0.0f || std::abs(currentMidi - targetMidi) >= 1.0e-4) {
                    note.pitch = pitch;
                    note.pitchOffset = 0.0f;
                    changed = true;
                }
                break;
            }
            case ContentNoteValueEdit::Kind::ShiftCents:
                if (std::abs(edit.deltaCents) > 1.0e-6) {
                    note.pitchOffset += static_cast<float>(edit.deltaCents / 100.0);
                    changed = true;
                }
                break;
            case ContentNoteValueEdit::Kind::SetPitchOffset:
                if (std::abs(note.pitchOffset - edit.pitchOffset) > 1.0e-3) {
                    note.pitchOffset = static_cast<float>(edit.pitchOffset);
                    changed = true;
                }
                break;
            case ContentNoteValueEdit::Kind::Parameters: {
                const auto retune = edit.retuneSpeed
                    ? std::optional<double>(std::clamp(*edit.retuneSpeed, 0.0, 1.0))
                    : std::nullopt;
                const auto depth = edit.vibratoDepth
                    ? std::optional<double>(std::clamp(*edit.vibratoDepth, 0.0, 100.0))
                    : std::nullopt;
                const auto rate = edit.vibratoRate
                    ? std::optional<double>(std::clamp(*edit.vibratoRate, 3.0, 12.0))
                    : std::nullopt;
                changed = setParameter(note.retuneSpeed, retune) || changed;
                changed = setParameter(note.vibratoDepth, depth) || changed;
                changed = setParameter(note.vibratoRate, rate) || changed;
                changed = setParameter(note.pitchDriftScale, edit.pitchDriftScale) || changed;
                break;
            }
        }
        if (changed) {
            note.dirty = true;
            plan.changedPositions.push_back(position);
        }
    }
    return plan;
}

std::vector<F0FrameRange> ContentEditCommands::noteFrameRanges(
    const PitchCurveSnapshot& curve,
    const std::vector<Note>& notes,
    const std::vector<std::size_t>& positions)
{
    const int count = static_cast<int>(curve.size());
    if (count <= 0)
        return {};
    const F0Timeline timeline{curve.getHopSize(), curve.getSampleRate(), count};
    std::vector<F0FrameRange> ranges;
    ranges.reserve(positions.size());
    for (const auto position : positions) {
        if (position >= notes.size())
            continue;
        const auto range = timeline.rangeForTimes(notes[position].startTime, notes[position].endTime);
        if (!range.isEmpty())
            ranges.push_back(range);
    }
    return mergeFrameRanges(std::move(ranges), count);
}

std::optional<ContentCorrectionRangesPlan> ContentEditCommands::planNoteCorrectionInRanges(
    const EditableContentSnapshot& before,
    const std::vector<Note>& notes,
    const std::vector<F0FrameRange>& ranges,
    const NoteGeneratorParams& params)
{
    if (before.pitchCurve == nullptr)
        return std::nullopt;
    const auto& curve = *before.pitchCurve;
    const int count = static_cast<int>(curve.size());
    if (count <= 0)
        return std::nullopt;
    const auto mergeable = mergeFrameRanges(ranges, count);
    if (mergeable.empty())
        return std::nullopt;

    auto scratch = PitchCurve::fromSnapshot(before.pitchCurve);
    const float pitchRatio = static_cast<float>(before.pitchShiftSettings.getPitchRatio());
    ContentCorrectionRangesPlan plan;
    for (const auto& range : mergeable) {
        scratch->applyCorrectionToRange(notes, range.startFrame, range.endFrameExclusive, pitchRatio,
                                        params.retuneSpeed, params.vibratoDepth, params.vibratoRate);
        const auto affected = expandRangeToCoverWholeManualSegments(
            curve.getCorrectionSegments(),
            PitchCurve::expandNoteBasedCorrectionRange(range.startFrame, range.endFrameExclusive, count));
        if (!affected.isEmpty())
            plan.affectedRanges.push_back(affected);
    }
    if (plan.affectedRanges.empty())
        return std::nullopt;

    plan.curve = scratch->getSnapshot();
    for (const auto& segment : scratch->copyCorrectionSegments())
        if (std::any_of(plan.affectedRanges.begin(), plan.affectedRanges.end(),
                        [&segment](const F0FrameRange& range) {
                            return halfOpenRangesOverlap(segment.startFrame, segment.endFrame,
                                                         range.startFrame, range.endFrameExclusive);
                        }))
            plan.segments.push_back(segment);
    return plan;
}

std::optional<ContentAutoTuneRangesPlan> ContentEditCommands::planAutoTuneRanges(
    const EditableContentSnapshot& snapshot,
    const std::vector<F0FrameRange>& ranges,
    const NoteGeneratorParams& params,
    const std::optional<ScaleSnapConfig>& scaleSnap)
{
    if (snapshot.pitchCurve == nullptr)
        return std::nullopt;
    const auto& curve = *snapshot.pitchCurve;
    const auto& f0 = curve.getOriginalF0();
    const int count = static_cast<int>(f0.size());
    if (count <= 0)
        return std::nullopt;

    const auto mergedRanges = mergeFrameRanges(ranges, count);
    if (mergedRanges.empty())
        return std::nullopt;

    const F0Timeline timeline{curve.getHopSize(), curve.getSampleRate(), count};
    auto notes = snapshot.notes;
    ContentAutoTuneRangesPlan plan;

    for (const auto& range : mergedRanges) {
        auto generated = LegacyNoteGenerator::generate(
            f0.data(), count, nullptr, range.startFrame, range.endFrameExclusive,
            curve.getHopSize(), curve.getSampleRate(), params);
        if (!LegacyNoteGenerator::validate(generated))
            continue;
        if (scaleSnap)
            scaleSnap->applyToNotes(generated);
        auto normalized = normalizeStoredNotes(std::move(generated));
        if (normalized.empty())
            continue;

        // 生成器末音 tailExtend 会越过段尾：裁到段尾后丢弃零长。
        const double rangeStartSeconds = timeline.timeAtFrame(range.startFrame);
        const double rangeEndSeconds = timeline.timeAtFrame(range.endFrameExclusive);
        std::vector<Note> bounded;
        bounded.reserve(normalized.size());
        for (auto& note : normalized) {
            note.endTime = std::min(note.endTime, rangeEndSeconds);
            if (note.endTime > note.startTime)
                bounded.push_back(std::move(note));
        }
        if (bounded.empty())
            continue;

        // 完全位于段外的旧音符原样保留，段内由生成结果替换，按 startTime 排序后归一化。
        std::vector<Note> merged;
        merged.reserve(notes.size() + bounded.size());
        for (const auto& note : notes)
            if (note.endTime <= rangeStartSeconds || note.startTime >= rangeEndSeconds)
                merged.push_back(note);
        merged.insert(merged.end(), bounded.begin(), bounded.end());
        std::sort(merged.begin(), merged.end(),
                  [](const Note& a, const Note& b) { return a.startTime < b.startTime; });
        notes = normalizeStoredNotes(std::move(merged));
        plan.generatedRanges.push_back(range);
    }
    if (plan.generatedRanges.empty())
        return std::nullopt;

    const auto correction = planNoteCorrectionInRanges(snapshot, notes, plan.generatedRanges, params);
    if (!correction)
        return std::nullopt;
    plan.notes = std::move(notes);
    plan.segments = correction->segments;
    plan.affectedRanges = correction->affectedRanges;
    return plan;
}

} // namespace OpenTune
