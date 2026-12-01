#pragma once

#include "AudioEditingScheme.h"
#include "Content/ContentEditCommands.h"
#include "Content/ContentKey.h"
#include "F0Timeline.h"
#include "Note.h"
#include "PitchCurve.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace OpenTune {

struct EditableContentSnapshot;

struct SelectedNoteParameterPatch
{
    ContentKey contentKey;
    // 曲线写区 W 与音符秒区 N：参数编辑不改音符拓扑，N = 被编辑音符的旧秒区 ∪ 新秒区。
    // W 为空而 N 非空是纯音符提交（帧空短音没有曲线写区，字段照常提交）。
    std::vector<F0FrameRange> affectedRanges;
    std::vector<NoteRangeSeconds> noteRanges;
    std::vector<int> joinAt;
    std::vector<Note> afterNotes;
    std::vector<PitchCorrectionSegment> afterSegments;
    bool changed = false;
};

struct SelectedNoteParameterEditResult
{
    AudioEditingScheme::ParameterEditStatus status = AudioEditingScheme::ParameterEditStatus::NoTarget;
    bool changed = false;
    std::vector<F0FrameRange> affectedRanges;
    std::shared_ptr<const EditableContentSnapshot> contentSnapshot;
};

std::optional<SelectedNoteParameterPatch> planSelectedNoteParameterEdit(
    const ContentEditCommands& commands,
    ContentKey contentKey,
    const EditableContentSnapshot& snapshot,
    const std::vector<int>& selectedNoteIndices,
    uint64_t expectedNotesRevision,
    AudioEditingScheme::ParameterId parameterId,
    float value,
    float retuneSpeedDefault,
    float vibratoDepthDefault,
    float vibratoRateDefault);

} // namespace OpenTune
