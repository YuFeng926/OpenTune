#pragma once

// AP-05 旧实现参考（来自 HEAD f8b8dd4d 的 ContentEditCommands.cpp:99-174 与
// baseline SelectedNoteParameterEdit.cpp:8-82）。仅供 Tests/ 对拍使用，生产代码不可达。
// 旧控制流（if/continue/switch 顺序、merge 等步骤）原样保留，不用新实现拼接。

#include "Content/ContentEditCommands.h"
#include "Content/EditableContentSnapshot.h"
#include "Utils/AudioEditingScheme.h"
#include "Utils/Note.h"
#include "Utils/PitchCurve.h"
#include "Utils/SelectedNoteParameterEdit.h"
#include "Utils/TuningConfig.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

namespace OpenTune::TestSupport {

// HEAD ContentEditCommands.cpp:99-174 的旧 planNoteValueEdit 全文。
inline ContentNoteValueEditPlan oraclePlanNoteValueEdit(
    std::vector<Note> notes,
    const ContentNoteValueEditRequest& request)
{
    ContentNoteValueEditPlan plan;
    plan.notes = std::move(notes);
    const float tuningHz = TuningConfig::currentTuningHz();

    // 存储字段一律写入精确目标值。epsilon 只决定本次是否值得建立事务（material），
    // 以及是否标记该音符需要重算（stored，按存储值是否真的改变判断）。
    const auto setParameter = [](float& field, const std::optional<double>& value, bool& stored) {
        if (!value)
            return false;
        const float target = static_cast<float>(*value);
        const bool material = std::abs(static_cast<double>(field) - target) > 1.0e-6;
        stored = stored || field != target;
        field = target;
        return material;
    };

    for (const auto& edit : request.edits) {
        const auto position = edit.position;
        if (position >= plan.notes.size())
            continue;
        auto& note = plan.notes[position];
        bool changed = false;
        bool stored = false;
        switch (edit.kind) {
            case ContentNoteValueEdit::Kind::TargetPitch: {
                const float pitch = PitchUtils::midiToFreq(static_cast<float>(edit.targetMidi), tuningHz);
                const double currentMidi = PitchUtils::freqToMidi(note.getAdjustedPitch(), tuningHz);
                const double targetMidi = PitchUtils::freqToMidi(pitch, tuningHz);
                changed = note.pitchOffset != 0.0f || std::abs(currentMidi - targetMidi) >= 1.0e-4;
                stored = note.pitch != pitch || note.pitchOffset != 0.0f;
                note.pitch = pitch;
                note.pitchOffset = 0.0f;
                break;
            }
            case ContentNoteValueEdit::Kind::ShiftCents:
                if (std::abs(edit.deltaCents) > 1.0e-6) {
                    note.pitchOffset += static_cast<float>(edit.deltaCents / 100.0);
                    changed = true;
                    stored = true;
                }
                break;
            case ContentNoteValueEdit::Kind::SetPitchOffset: {
                const float target = static_cast<float>(edit.pitchOffset);
                changed = std::abs(note.pitchOffset - target) > 1.0e-3;
                stored = note.pitchOffset != target;
                note.pitchOffset = target;
                break;
            }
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
                changed = setParameter(note.retuneSpeed, retune, stored) || changed;
                changed = setParameter(note.vibratoDepth, depth, stored) || changed;
                changed = setParameter(note.vibratoRate, rate, stored) || changed;
                changed = setParameter(note.pitchDriftScale, edit.pitchDriftScale, stored) || changed;
                break;
            }
        }
        if (stored)
            note.dirty = true;
        if (changed)
            plan.changedPositions.push_back(position);
    }
    return plan;
}

// baseline SelectedNoteParameterEdit.cpp:8-82 的旧 planSelectedNoteParameterEdit 全文；
// 仅按当前生产签名给 planNoteCorrectionInRanges 补 snapshot.noteIndex 参数，
// 值编辑步骤接到本文件的旧 planNoteValueEdit，不调用生产实现。
inline std::optional<SelectedNoteParameterPatch> oraclePlanSelectedNoteParameterEdit(
    const ContentEditCommands&,
    ContentKey contentKey,
    const EditableContentSnapshot& snapshot,
    const std::vector<int>& selectedNoteIndices,
    uint64_t expectedNotesRevision,
    AudioEditingScheme::ParameterId parameterId,
    float value,
    float retuneSpeedDefault)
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
    auto valuePlan = oraclePlanNoteValueEdit(snapshot.notes, request);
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

    const auto correction = ContentEditCommands::planNoteCorrectionInRanges(
        snapshot, patch.afterNotes, *snapshot.noteIndex, ranges, patch.noteRanges, retuneSpeedDefault);
    if (!correction)
        return patch;

    patch.afterSegments = correction->segments;
    patch.affectedRanges = correction->writes;
    patch.changed = true;
    return patch;
}

} // namespace OpenTune::TestSupport
