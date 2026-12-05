#include "Content/EditableContentSnapshot.h"
#include "Utils/EraserStrokeEdit.h"
#include <iostream>
#include <memory>
#include <utility>
#include <vector>

namespace {

using namespace OpenTune;

EditableContentSnapshot makeSnapshot()
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 12;

    Note erased;
    erased.startTime = 0.4;
    erased.endTime = 0.9;
    Note retained;
    retained.startTime = 1.1;
    retained.endTime = 1.4;
    snapshot.notes = { erased, retained };

    PitchCorrectionSegment correction;
    correction.startFrame = 2;
    correction.endFrame = 12;
    correction.f0Data = { 102.0f, 103.0f, 104.0f, 105.0f, 106.0f,
                          107.0f, 108.0f, 109.0f, 110.0f, 111.0f };
    PitchCorrectionSegment outside;
    outside.startFrame = 12;
    outside.endFrame = 14;
    outside.f0Data = { 112.0f, 113.0f };
    std::vector<float> originalF0;
    for (int frame = 0; frame < 16; ++frame)
        originalF0.push_back(static_cast<float>(100 + frame));
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::move(originalF0), std::vector<float>{},
        std::vector<PitchCorrectionSegment>{ correction, outside }, 1, 10.0, 0,
        std::vector<F0FrameRange>{ { 1, 6 }, { 8, 11 }, { 13, 15 } });
    return snapshot;
}

bool checkStrokePlanSemantics()
{
    const auto snapshot = makeSnapshot();
    const auto plan = planEraserStrokeEdit(snapshot, { 6, 8 }, { 0 }, 12);
    if (plan.status != EraserStrokeEditStatus::Ready
        || plan.affectedRange.startFrame != 6
        || plan.affectedRange.endFrameExclusive != 8)
        return false;

    if (plan.beforeNotes.size() != 2 || plan.afterNotes.size() != 1
        || plan.afterNotes[0].startTime != 1.1
        || plan.afterNotes[0].endTime != 1.4)
        return false;

    // 音符只是视觉标记：擦除写区只等于笔刷，不扩到命中音符帧体。
    const std::vector<float> expectedBeforeF0{ 106.0f, 107.0f };
    const std::vector<float> expectedAfterF0{ 0.0f, 0.0f };
    if (plan.beforeOriginalF0 != expectedBeforeF0
        || plan.afterOriginalF0 != expectedAfterF0)
        return false;

    if (plan.noteRanges.size() != 1
        || plan.noteRanges[0].startSeconds != 0.4
        || plan.noteRanges[0].endSeconds != 0.9)
        return false;

    if (plan.beforeSegments.size() != 1
        || plan.beforeSegments[0].startFrame != 2
        || plan.beforeSegments[0].endFrame != 12)
        return false;

    // W 内清空后没有新段；W 外的段由核心保留，不在 plan 的 afterSegments 里重复。
    if (!plan.afterSegments.empty())
        return false;

    if (!plan.beforeErasedRanges.empty()
        || plan.afterErasedRanges.size() != 1
        || plan.afterErasedRanges[0].startFrame != 6
        || plan.afterErasedRanges[0].endFrameExclusive != 8)
        return false;
    return true;
}

bool checkBrushOnlyAndInvalidRanges()
{
    const auto snapshot = makeSnapshot();
    const auto brushOnly = planEraserStrokeEdit(snapshot, { 6, 8 }, {}, 12);
    if (brushOnly.status != EraserStrokeEditStatus::Ready
        || brushOnly.affectedRange.startFrame != 6
        || brushOnly.affectedRange.endFrameExclusive != 8
        || brushOnly.afterNotes.size() != snapshot.notes.size()
        || brushOnly.afterOriginalF0 != std::vector<float>{ 0.0f, 0.0f })
        return false;

    const auto empty = planEraserStrokeEdit(snapshot, { 6, 6 }, { 0 }, 12);
    const auto reversed = planEraserStrokeEdit(snapshot, { 8, 6 }, { 0 }, 12);
    const auto outside = planEraserStrokeEdit(snapshot, { 20, 22 }, { 0 }, 12);
    return empty.status == EraserStrokeEditStatus::InvalidRange
        && reversed.status == EraserStrokeEditStatus::InvalidRange
        && outside.status == EraserStrokeEditStatus::InvalidRange;
}

bool checkStaleRevisionAndInvalidIndices()
{
    const auto snapshot = makeSnapshot();
    const auto stale = planEraserStrokeEdit(snapshot, { 6, 8 }, { 0 }, 11);
    if (stale.status != EraserStrokeEditStatus::StaleRevision)
        return false;

    // 不删除音符时，音符视觉 revision 变化不阻断 F0 擦除。
    const auto visualRevisionOnly = planEraserStrokeEdit(snapshot, { 6, 8 }, {}, 11);
    if (visualRevisionOnly.status != EraserStrokeEditStatus::Ready
        || visualRevisionOnly.afterNotes.size() != snapshot.notes.size())
        return false;

    const auto valid = planEraserStrokeEdit(snapshot, { 6, 8 }, { -1, 99, 0, 0 }, 12);
    return valid.status == EraserStrokeEditStatus::Ready
        && valid.afterNotes.size() == 1
        && valid.afterNotes[0].startTime == 1.1;
}

} // namespace

int main()
{
    if (!checkStrokePlanSemantics()) {
        std::cerr << "Eraser stroke plan semantics check failed\n";
        return 1;
    }
    if (!checkBrushOnlyAndInvalidRanges()) {
        std::cerr << "Eraser brush-only or range status check failed\n";
        return 1;
    }
    if (!checkStaleRevisionAndInvalidIndices()) {
        std::cerr << "Eraser stale revision or index check failed\n";
        return 1;
    }
    return 0;
}
