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

    std::vector<F0FrameRange> clipped;
    clipped.reserve(ranges.size());
    for (const auto& range : ranges) {
        const F0FrameRange bounded{std::max(0, range.startFrame), std::min(count, range.endFrameExclusive)};
        if (!bounded.isEmpty())
            clipped.push_back(bounded);
    }
    std::sort(clipped.begin(), clipped.end(), [](const F0FrameRange& a, const F0FrameRange& b) {
        return a.startFrame < b.startFrame;
    });
    std::vector<F0FrameRange> mergedRanges;
    for (const auto& range : clipped) {
        if (mergedRanges.empty() || mergedRanges.back().endFrameExclusive < range.startFrame)
            mergedRanges.push_back(range);
        else
            mergedRanges.back().endFrameExclusive =
                std::max(mergedRanges.back().endFrameExclusive, range.endFrameExclusive);
    }
    if (mergedRanges.empty())
        return std::nullopt;

    const F0Timeline timeline{curve.getHopSize(), curve.getSampleRate(), count};
    const float pitchRatio = static_cast<float>(snapshot.pitchShiftSettings.getPitchRatio());
    auto notes = snapshot.notes;
    auto scratch = PitchCurve::fromSnapshot(snapshot.pitchCurve);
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

        // 与基线单段 AUTO 相同的合并语义：完全位于段外的旧音符原样保留，
        // 段内由生成结果替换，按 startTime 排序后归一化。
        std::vector<Note> merged;
        merged.reserve(notes.size() + bounded.size());
        for (const auto& note : notes)
            if (note.endTime <= rangeStartSeconds || note.startTime >= rangeEndSeconds)
                merged.push_back(note);
        merged.insert(merged.end(), bounded.begin(), bounded.end());
        std::sort(merged.begin(), merged.end(),
                  [](const Note& a, const Note& b) { return a.startTime < b.startTime; });
        notes = normalizeStoredNotes(std::move(merged));

        scratch->applyCorrectionToRange(notes, range.startFrame, range.endFrameExclusive, pitchRatio,
                                        params.retuneSpeed, params.vibratoDepth, params.vibratoRate);
        plan.affectedRanges.push_back(expandRangeToCoverWholeManualSegments(
            curve.getCorrectionSegments(),
            PitchCurve::expandNoteBasedCorrectionRange(range.startFrame, range.endFrameExclusive, count)));
        plan.generatedRanges.push_back(range);
    }
    if (plan.generatedRanges.empty())
        return std::nullopt;

    plan.notes = std::move(notes);
    for (const auto& segment : scratch->copyCorrectionSegments())
        if (std::any_of(plan.affectedRanges.begin(), plan.affectedRanges.end(),
                        [&segment](const F0FrameRange& range) {
                            return halfOpenRangesOverlap(segment.startFrame, segment.endFrame,
                                                         range.startFrame, range.endFrameExclusive);
                        }))
            plan.segments.push_back(segment);
    return plan;
}

} // namespace OpenTune
