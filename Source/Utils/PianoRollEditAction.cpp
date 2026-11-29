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
                                         std::vector<NoteRangeSeconds> affectedNoteRanges,
                                         std::vector<ContentEditRangeFrames> affectedRanges,
                                         std::vector<float> beforeOriginalF0InRange,
                                         std::vector<float> afterOriginalF0InRange,
                                         std::vector<F0FrameRange> beforeErasedRanges,
                                         std::vector<F0FrameRange> afterErasedRanges,
                                          std::vector<int> beforeJoinAt,
                                          std::vector<int> afterJoinAt)
    : commands_(commands)
    , contentKey_(key)
    , description_(std::move(description))
    , beforeNotes_(std::move(beforeNotesInRange))
    , afterNotes_(std::move(afterNotesInRange))
    , beforeSegments_(std::move(beforeSegments))
    , afterSegments_(std::move(afterSegments))
    , affectedNoteRanges_(std::move(affectedNoteRanges))
    , beforeOriginalF0_(std::move(beforeOriginalF0InRange))
    , afterOriginalF0_(std::move(afterOriginalF0InRange))
    , beforeErasedRanges_(std::move(beforeErasedRanges))
    , afterErasedRanges_(std::move(afterErasedRanges))
    , beforeJoinAt_(std::move(beforeJoinAt))
    , afterJoinAt_(std::move(afterJoinAt))
    , affectedRanges_(std::move(affectedRanges))
{
    // notes-only patch（短音变更等）不带帧写区；两类作用域至少其一非空。
    jassert(!affectedRanges_.empty() || !affectedNoteRanges_.empty());
    for (const auto& range : affectedRanges_) {
        jassert(range.startFrame >= 0);
        jassert(range.endFrameExclusive >= range.startFrame);
        juce::ignoreUnused(range);
    }
    jassert((beforeOriginalF0_.empty() && afterOriginalF0_.empty() && !hasErasedRangePatch_)
            || affectedRanges_.size() == 1);
}

void PianoRollEditAction::undo()
{
    if (!beforeOriginalF0_.empty() || hasErasedRangePatch_)
        commands_->commitNotesAndSegmentsWithOriginalF0(
            contentKey_, beforeNotes_, beforeSegments_, affectedRanges_.front(), affectedNoteRanges_,
            beforeOriginalF0_, beforeErasedRanges_, beforeJoinAt_);
    else
        commands_->commitNotesAndSegmentsInRanges(
            contentKey_, beforeNotes_, beforeSegments_, affectedRanges_, affectedNoteRanges_, beforeJoinAt_);
}

void PianoRollEditAction::redo()
{
    if (!afterOriginalF0_.empty() || hasErasedRangePatch_)
        commands_->commitNotesAndSegmentsWithOriginalF0(
            contentKey_, afterNotes_, afterSegments_, affectedRanges_.front(), affectedNoteRanges_,
            afterOriginalF0_, afterErasedRanges_, afterJoinAt_);
    else
        commands_->commitNotesAndSegmentsInRanges(
            contentKey_, afterNotes_, afterSegments_, affectedRanges_, affectedNoteRanges_, afterJoinAt_);
}

} // namespace OpenTune
