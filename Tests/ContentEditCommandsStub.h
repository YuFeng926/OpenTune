#pragma once

#include "Content/ContentEditCommands.h"
#include "Utils/PianoRollEditAction.h"

namespace OpenTune::TestSupport {

class ContentEditCommandsStub : public ContentEditCommands
{
public:
    ContentCommitSnapshot commitNotesAndSegmentsInRanges(
        ContentKey, std::vector<Note>, std::vector<PitchCorrectionSegment>,
        const std::vector<F0FrameRange>&, std::vector<NoteRangeSeconds>) override { return {}; }
    ContentCommitSnapshot commitNotesAndSegmentsWithOriginalF0(
        ContentKey, std::vector<Note>, std::vector<PitchCorrectionSegment>, F0FrameRange,
        std::vector<NoteRangeSeconds>, std::vector<float>,
        std::optional<std::vector<F0FrameRange>>) override { return {}; }
    ContentEditCommitResult commitNotesAndSegmentsUndoableInRanges(
        ContentKey, std::vector<Note>, std::vector<PitchCorrectionSegment>,
        const std::vector<F0FrameRange>&, std::vector<NoteRangeSeconds>,
        const juce::String&) override { return {}; }
    std::unique_ptr<PianoRollEditAction> createPianoRollEditAction(
        ContentKey, const std::vector<Note>&, const std::vector<PitchCorrectionSegment>&,
        ContentCommitSnapshot, const std::vector<F0FrameRange>&,
        std::vector<NoteRangeSeconds>, const juce::String&) const override { return {}; }
    ContentAutoSnapPlan planAutoSnap(
        const EditableContentSnapshot&, const std::optional<std::vector<std::size_t>>&,
        const ScaleSnapConfig&, const NoteGeneratorParams&) const override { return {}; }
    bool setTimeGrid(ContentKey, std::shared_ptr<const TimeGridSnapshot>) override { return false; }
    TimeGridEditAction* commitTimeGridEdit(
        ContentKey, std::shared_ptr<const TimeGridSnapshot>, std::shared_ptr<const TimeGridSnapshot>,
        const juce::String&) override { return nullptr; }
    std::optional<ContentDetectedKeyEditResult> setDetectedKey(ContentKey, const DetectedKey&) override
    {
        return std::nullopt;
    }
    bool applyPitchShiftState(ContentKey, const PitchShiftEditState&) override { return false; }
    PitchShiftEditAction* commitPitchShiftEdit(ContentKey, const PitchShiftSettings&) override { return nullptr; }
    ContentAutoTuneRangesCommitResult commitAutoTuneRangesUndoable(
        ContentKey, const std::vector<F0FrameRange>&, const NoteGeneratorParams&,
        const std::optional<ScaleSnapConfig>&, const juce::String&) override { return {}; }
    ContentCommitSnapshot generateNotesOnly(ContentKey, const NoteGeneratorParams&) override { return {}; }
    ContentCommitSnapshot commitGeneratedNotesOnly(ContentKey, ContentNoteRangePatch) override { return {}; }
    bool ensureTimeToolAnchorSeed(ContentKey) override { return false; }
    ContentCommitSnapshot commitVolumeEnvelope(ContentKey, AutomationLane) override { return {}; }
};

// 记录替身：把每次提交记到 noteCommits，并用 entry 标明实际走的是哪个提交入口，
// 让"提交走错入口"在条数相同的情况下也显式失败。
class RecordingCommands final : public ContentEditCommandsStub
{
public:
    enum class NoteEntry { InRanges, Undoable, WithOriginalF0 };

    struct NoteCommit
    {
        ContentKey key;
        std::vector<Note> notes;
        std::vector<PitchCorrectionSegment> segments;
        std::vector<F0FrameRange> writes;
        std::vector<NoteRangeSeconds> noteRanges;
        NoteEntry entry = NoteEntry::InRanges;
    };

    ContentKey lastKey;
    std::vector<NoteCommit> noteCommits;
    std::vector<Note> lastNotes;
    std::vector<PitchCorrectionSegment> lastSegments;
    std::vector<F0FrameRange> lastWrites;
    std::vector<NoteRangeSeconds> lastNoteRanges;
    int commits = 0;
    std::vector<AutomationLane> committed;

    ContentCommitSnapshot commitNotesAndSegmentsInRanges(
        ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
        const std::vector<F0FrameRange>& writes,
        std::vector<NoteRangeSeconds> noteRanges) override
    {
        recordNoteCommit(NoteEntry::InRanges, key, std::move(notes), std::move(segments),
                         writes, std::move(noteRanges));
        return {};
    }

    ContentCommitSnapshot commitNotesAndSegmentsWithOriginalF0(
        ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
        F0FrameRange write, std::vector<NoteRangeSeconds> noteRanges,
        std::vector<float>, std::optional<std::vector<F0FrameRange>>) override
    {
        recordNoteCommit(NoteEntry::WithOriginalF0, key, std::move(notes), std::move(segments),
                         std::vector<F0FrameRange>{ write }, std::move(noteRanges));
        return {};
    }

    ContentEditCommitResult commitNotesAndSegmentsUndoableInRanges(
        ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
        const std::vector<F0FrameRange>& writes,
        std::vector<NoteRangeSeconds> noteRanges, const juce::String&) override
    {
        recordNoteCommit(NoteEntry::Undoable, key, std::move(notes), std::move(segments),
                         writes, std::move(noteRanges));
        return {};
    }

    ContentCommitSnapshot commitVolumeEnvelope(ContentKey key, AutomationLane envelope) override
    {
        lastKey = key;
        committed.push_back(std::move(envelope));
        return {};
    }

private:
    void recordNoteCommit(NoteEntry entry, ContentKey key, std::vector<Note> notes,
                          std::vector<PitchCorrectionSegment> segments,
                          std::vector<F0FrameRange> writes,
                          std::vector<NoteRangeSeconds> noteRanges)
    {
        lastKey = key;
        noteCommits.push_back({ key, notes, segments, writes, noteRanges, entry });
        lastNotes = std::move(notes);
        lastSegments = std::move(segments);
        lastWrites = std::move(writes);
        lastNoteRanges = std::move(noteRanges);
        ++commits;
    }
};

} // namespace OpenTune::TestSupport
