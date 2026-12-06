#include "SelectedNoteParameterEdit.h"
#include "Content/EditableContentSnapshot.h"
#include <algorithm>
#include <utility>

namespace OpenTune {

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
    float vibratoRateDefault)
{
    if (!contentKey.isValid() || snapshot.notesRevision != expectedNotesRevision
        || snapshot.pitchCurve == nullptr
        || parameterId == AudioEditingScheme::ParameterId::NoteSplit)
        return std::nullopt;

    const auto curveSnapshot = snapshot.pitchCurve;
    if (curveSnapshot->size() <= 0)
        return std::nullopt;

    ContentNoteValueEditRequest request;
    for (const int noteIndex : selectedNoteIndices) {
        if (noteIndex >= 0 && noteIndex < static_cast<int>(snapshot.notes.size()))
            request.edits.push_back(ContentNoteValueEdit{
                ContentNoteValueEdit::Kind::Parameters,
                static_cast<std::size_t>(noteIndex)});
    }
    if (request.edits.empty())
        return std::nullopt;

    switch (parameterId) {
        case AudioEditingScheme::ParameterId::RetuneSpeed:
            for (auto& edit : request.edits) edit.retuneSpeed = value;
            break;
        case AudioEditingScheme::ParameterId::VibratoDepth:
            for (auto& edit : request.edits) edit.vibratoDepth = value;
            break;
        case AudioEditingScheme::ParameterId::VibratoRate:
            for (auto& edit : request.edits) edit.vibratoRate = value;
            break;
        case AudioEditingScheme::ParameterId::NoteSplit: return std::nullopt;
    }
    auto valuePlan = commands.planNoteValueEdit(snapshot.notes, request);
    SelectedNoteParameterPatch patch;
    patch.contentKey = contentKey;
    patch.changed = !valuePlan.changedPositions.empty();
    patch.afterNotes = std::move(valuePlan.notes);

    // N 只在 note 字段实际变化时非空；参数值相同也要重算 F0，不能被字段相等挡住。
    std::vector<std::size_t> targetPositions;
    targetPositions.reserve(request.edits.size());
    for (const auto& edit : request.edits)
        targetPositions.push_back(edit.position);
    for (const auto position : valuePlan.changedPositions) {
        const auto& before = snapshot.notes[position];
        const auto& after = patch.afterNotes[position];
        patch.noteRanges.push_back({std::min(before.startTime, after.startTime),
                                    std::max(before.endTime, after.endTime)});
    }

    // 每个目标音符各自的精确帧界：逐音符重算曲线，不做首尾包络。
    const auto ranges = ContentEditCommands::noteFrameRanges(
        *curveSnapshot, patch.afterNotes, targetPositions);
    if (ranges.empty())
        return patch; // 帧空短音没有曲线写区：按 N 纯音符提交

    NoteGeneratorParams params;
    params.retuneSpeed = retuneSpeedDefault;
    params.vibratoDepth = vibratoDepthDefault;
    params.vibratoRate = vibratoRateDefault;
    // NoteBased 段的参数快照镜像目标音符存储值。
    if (!targetPositions.empty() && targetPositions.front() < patch.afterNotes.size()) {
        const auto& target = patch.afterNotes[targetPositions.front()];
        params.retuneSpeed = target.retuneSpeed;
        params.vibratoDepth = target.vibratoDepth;
        params.vibratoRate = target.vibratoRate;
        params.pitchDriftScale = target.pitchDriftScale;
    }
    const auto correction = ContentEditCommands::planNoteCorrectionInRanges(
        snapshot, patch.afterNotes, ranges, patch.noteRanges, params);
    if (!correction)
        return patch;

    patch.afterSegments = correction->segments;
    patch.affectedRanges = correction->writes;
    patch.changed = true;
    return patch;
}

} // namespace OpenTune
