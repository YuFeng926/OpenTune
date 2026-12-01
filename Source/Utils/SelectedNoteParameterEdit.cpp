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
    if (!patch.changed)
        return patch;

    // 每个被改音符各自的精确帧界：逐音符重算曲线，不做首尾包络。
    const auto ranges = ContentEditCommands::noteFrameRanges(
        *curveSnapshot, valuePlan.notes, valuePlan.changedPositions);
    if (ranges.empty())
        return patch;

    NoteGeneratorParams params;
    params.retuneSpeed = retuneSpeedDefault;
    params.vibratoDepth = vibratoDepthDefault;
    params.vibratoRate = vibratoRateDefault;
    const auto correction = ContentEditCommands::planNoteCorrectionInRanges(
        snapshot, valuePlan.notes, ranges, params);
    if (!correction)
        return patch;

    patch.afterNotes = std::move(valuePlan.notes);
    patch.afterSegments = correction->segments;
    patch.affectedRanges = correction->writes;
    patch.noteRanges = correction->noteRanges;
    patch.joinAt = correction->joinAt;
    return patch;
}

} // namespace OpenTune
