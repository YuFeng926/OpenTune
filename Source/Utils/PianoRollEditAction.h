#pragma once

#include "UndoManager.h"
#include "Note.h"
#include "PitchCurve.h"
#include "Content/ContentKey.h"
#include "Content/ContentEditCommands.h"
#include <memory>
#include <vector>
#include <cstdint>

namespace OpenTune {

// Range-scoped undo action: stores only the correction segments of each write
// region W, the note second ranges N and the join boundaries of the before and
// after states. On undo/redo, the content command merges the patch with the
// current data outside those ranges; an empty N group is a pure-curve replay,
// an empty W group is a pure-note replay.
class PianoRollEditAction : public UndoAction {
public:
    PianoRollEditAction(std::shared_ptr<ContentEditCommands> commands,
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
                        std::vector<float> beforeOriginalF0InRange = {},
                        std::vector<float> afterOriginalF0InRange = {},
                        std::vector<F0FrameRange> beforeErasedRanges = {},
                        std::vector<F0FrameRange> afterErasedRanges = {});

    void undo() override;
    void redo() override;
    void setErasedRangePatch() noexcept { hasErasedRangePatch_ = true; }
    juce::String getDescription() const override { return description_; }
    bool dependsOnContent(ContentKey key) const noexcept override { return contentKey_ == key; }

private:
    std::shared_ptr<ContentEditCommands> commands_;
    ContentKey contentKey_;
    juce::String description_;
    std::vector<Note> beforeNotes_, afterNotes_;
    std::vector<PitchCorrectionSegment> beforeSegments_, afterSegments_;
    std::vector<NoteRangeSeconds> beforeNoteRanges_, afterNoteRanges_;
    std::vector<int> beforeJoinAt_, afterJoinAt_;
    std::vector<float> beforeOriginalF0_, afterOriginalF0_;
    std::vector<F0FrameRange> beforeErasedRanges_, afterErasedRanges_;
    bool hasErasedRangePatch_ = false;
    std::vector<ContentEditRangeFrames> writes_;
};

} // namespace OpenTune
