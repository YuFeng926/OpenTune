#include "PianoRollEditAction.h"
#include "Content/ContentEditCommands.h"
#include <limits>

namespace OpenTune {

PianoRollEditAction::PianoRollEditAction(std::shared_ptr<ContentEditCommands> commands,
                                         ContentKey key,
                                         juce::String description,
                                         std::vector<Note> beforeNotesInRange,
                                         std::vector<Note> afterNotesInRange,
                                         std::vector<PitchCorrectionSegment> beforeSegments,
                                         std::vector<PitchCorrectionSegment> afterSegments,
                                         std::vector<ContentEditRangeFrames> writes,
                                         std::vector<NoteRangeSeconds> beforeNoteRanges,
                                         std::vector<NoteRangeSeconds> afterNoteRanges,
                                         std::vector<int> beforeJoinAt,
                                         std::vector<int> afterJoinAt,
                                         std::vector<float> beforeOriginalF0InRange,
                                         std::vector<float> afterOriginalF0InRange,
                                         std::vector<F0FrameRange> beforeErasedRanges,
                                         std::vector<F0FrameRange> afterErasedRanges)
    : commands_(commands)
    , contentKey_(key)
    , description_(std::move(description))
    , beforeNotes_(std::move(beforeNotesInRange))
    , afterNotes_(std::move(afterNotesInRange))
    , beforeSegments_(std::move(beforeSegments))
    , afterSegments_(std::move(afterSegments))
    , beforeNoteRanges_(std::move(beforeNoteRanges))
    , afterNoteRanges_(std::move(afterNoteRanges))
    , beforeJoinAt_(std::move(beforeJoinAt))
    , afterJoinAt_(std::move(afterJoinAt))
    , beforeOriginalF0_(std::move(beforeOriginalF0InRange))
    , afterOriginalF0_(std::move(afterOriginalF0InRange))
    , beforeErasedRanges_(std::move(beforeErasedRanges))
    , afterErasedRanges_(std::move(afterErasedRanges))
    , writes_(std::move(writes))
{
    jassert(!writes_.empty() || !beforeNoteRanges_.empty() || !afterNoteRanges_.empty());
    for (const auto& write : writes_) {
        jassert(write.startFrame >= 0);
        jassert(write.endFrameExclusive >= write.startFrame);
    }
    jassert((beforeOriginalF0_.empty() && afterOriginalF0_.empty() && !hasErasedRangePatch_)
            || writes_.size() == 1);
}

void PianoRollEditAction::undo()
{
    if (!beforeOriginalF0_.empty() || hasErasedRangePatch_)
        commands_->commitNotesAndSegmentsWithOriginalF0(
            contentKey_, beforeNotes_, beforeSegments_, writes_.front(), beforeNoteRanges_,
            beforeOriginalF0_, beforeErasedRanges_, beforeJoinAt_);
    else
        commands_->commitNotesAndSegmentsInRanges(
            contentKey_, beforeNotes_, beforeSegments_, writes_, beforeNoteRanges_, beforeJoinAt_);
}

void PianoRollEditAction::redo()
{
    if (!afterOriginalF0_.empty() || hasErasedRangePatch_)
        commands_->commitNotesAndSegmentsWithOriginalF0(
            contentKey_, afterNotes_, afterSegments_, writes_.front(), afterNoteRanges_,
            afterOriginalF0_, afterErasedRanges_, afterJoinAt_);
    else
        commands_->commitNotesAndSegmentsInRanges(
            contentKey_, afterNotes_, afterSegments_, writes_, afterNoteRanges_, afterJoinAt_);
}

} // namespace OpenTune
