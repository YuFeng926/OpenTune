#include "SelectedNoteParameterEdit.h"
#include "Content/ContentPatchGeometry.h"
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
    const F0Timeline timeline(curveSnapshot->getHopSize(), curveSnapshot->getSampleRate(),
                              static_cast<int>(curveSnapshot->size()));
    if (timeline.isEmpty())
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

    const auto scope = scopeForNotes(timeline, valuePlan.notes, valuePlan.changedPositions);
    if (scope.writes.empty()) {
        // 无帧体音符（短音）：纯音符域变更，notes-only 提交。
        patch.afterNotes = valuePlan.notes;
        patch.noteRanges = scope.noteRanges;
        return patch;
    }
    NoteGeneratorParams params;
    params.retuneSpeed = retuneSpeedDefault;
    params.vibratoDepth = vibratoDepthDefault;
    params.vibratoRate = vibratoRateDefault;
    const auto correction = commands.planNoteCorrection(
        snapshot, valuePlan.notes, scope, params);
    if (!correction)
        return std::nullopt;

    patch.affectedRange = correction->affectedRange;
    patch.writes = correction->writes;
    patch.noteRanges = correction->noteRanges;
    patch.afterNotes = correction->notes;
    patch.afterSegments = correction->segments;
    patch.joinAt = correction->joinAt;
    return patch;
}

} // namespace OpenTune
