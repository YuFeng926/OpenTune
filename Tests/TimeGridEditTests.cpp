#include "Utils/TimeGridEdit.h"
#include <cmath>
#include <iostream>
#include <memory>
#include <utility>
#include <vector>

namespace {

using namespace OpenTune;

TimeHandle handle(uint64_t id, double source, double output, HandleKind kind = HandleKind::UserAdded)
{
    TimeHandle result;
    result.id = id;
    result.source_seconds = source;
    result.output_seconds = output;
    result.kind = kind;
    return result;
}

std::shared_ptr<const TimeGridSnapshot> grid(std::vector<TimeHandle> handles)
{
    return TimeGridSnapshot::makeFromHandles(std::move(handles));
}

std::shared_ptr<const TimeGridSnapshot> dragGrid()
{
    return grid({
        handle(10, 0.0, 0.0, HandleKind::ClipStart),
        handle(11, 0.4, 0.4),
        handle(12, 0.8, 0.8),
        handle(13, 1.0, 0.84),
        handle(14, 1.2, 1.2, HandleKind::ClipEnd)
    });
}

std::shared_ptr<const TimeGridSnapshot> warpGrid()
{
    return grid({
        handle(20, 0.0, 0.0, HandleKind::ClipStart),
        handle(21, 1.0, 1.5),
        handle(22, 2.0, 2.0, HandleKind::ClipEnd)
    });
}

bool checkSlicePreservesLocalWarp()
{
    const auto original = warpGrid();
    if (original == nullptr)
        return false;

    const auto sliced = original->sliceToLocalRange(0.5, 1.5);
    if (sliced == nullptr || sliced->handles().size() != 3)
        return false;
    if (std::abs(sliced->totalDurationSeconds() - 1.0) > 1e-12)
        return false;
    // 内部 handle 保持父坐标（0.5, 0.75），局部斜率 1.5 不变；尾段延到总时长守恒。
    const auto& inner = sliced->handles()[1];
    if (std::abs(inner.source_seconds - 0.5) > 1e-12 || std::abs(inner.output_seconds - 0.75) > 1e-12)
        return false;
    if (std::abs(sliced->tauForward(0.25) - 0.375) > 1e-12)
        return false;
    const auto& last = sliced->handles().back();
    return last.kind == HandleKind::ClipEnd
        && std::abs(last.source_seconds - 1.0) < 1e-12
        && std::abs(last.output_seconds - 1.0) < 1e-12;
}

bool checkSlicePreservesMinimumTailSpacing()
{
    const auto original = grid({
        handle(20, 0.0, 0.0, HandleKind::ClipStart),
        handle(21, 1.85, 1.8),
        handle(22, 2.0, 2.0, HandleKind::ClipEnd)
    });
    const auto sliced = original->sliceToLocalRange(0.0, 2.0);
    return sliced && sliced->handles().size() == 3
        && sliced->handles()[1].id == 21
        && sliced->handles()[1].source_seconds == 1.85
        && sliced->handles()[1].output_seconds == 1.8;
}

bool checkSliceUnrepresentableWarpIsIdentity()
{
    const auto original = grid({
        handle(20, 0.0, 0.0, HandleKind::ClipStart),
        handle(21, 0.5, 1.2),
        handle(22, 2.0, 2.0, HandleKind::ClipEnd)
    });
    const auto sliced = original->sliceToLocalRange(0.0, 1.0);
    return sliced && sliced->isIdentity() && sliced->totalDurationSeconds() == 1.0;
}

bool checkSliceIdentityAndEmptyWindow()
{
    const auto identity = TimeGridSnapshot::makeIdentity(2.0);
    if (identity == nullptr)
        return false;
    const auto slicedIdentity = identity->sliceToLocalRange(0.5, 1.5);
    if (slicedIdentity == nullptr || slicedIdentity->handles().size() != 2)
        return false;
    if (std::abs(slicedIdentity->totalDurationSeconds() - 1.0) > 1e-12)
        return false;
    if (std::abs(slicedIdentity->tauForward(0.3) - 0.3) > 1e-12)
        return false;

    // 窗口内没有内部 handle：守恒约束下退化为恒等。
    const auto flat = warpGrid()->sliceToLocalRange(0.0, 0.9);
    if (flat == nullptr || flat->handles().size() != 2)
        return false;
    return std::abs(flat->tauForward(0.45) - 0.45) < 1e-12;
}

bool checkSingleHandleClamp()
{
    const auto original = dragGrid();
    bool validationRejected = false;
    const auto result = planTimeGridDrag(
        original, 11, 0.4, 1.0, 11, {}, false, validationRejected);
    return result != nullptr
        && !validationRejected
        && result->handles()[1].output_seconds == 0.77
        && result->handles()[2].output_seconds == 0.8;
}

bool checkSelectedGroupTwoPassClamp()
{
    const auto original = dragGrid();
    bool validationRejected = false;
    const auto result = planTimeGridDrag(
        original, 11, 0.4, 1.0, 11, { 13 }, false, validationRejected);
    if (result == nullptr || validationRejected)
        return false;
    return result->handles()[1].output_seconds == 0.77
        && result->handles()[2].output_seconds == 0.8
        && result->handles()[3].output_seconds == 1.17
        && result->handles()[4].output_seconds == 1.2;
}

bool checkTightGroupRegionAborts()
{
    const auto original = grid({
        handle(20, 0.0, 0.0, HandleKind::ClipStart),
        handle(21, 0.2, 0.2),
        handle(22, 0.4, 0.21),
        handle(23, 0.6, 0.22),
        handle(24, 1.0, 0.6),
        handle(25, 1.2, 1.2, HandleKind::ClipEnd)
    });
    if (original == nullptr)
        return false;
    bool validationRejected = false;
    const auto result = planTimeGridDrag(
        original, 21, 0.2, 0.5, 21, { 22, 23 }, false, validationRejected);
    return result == nullptr && !validationRejected;
}

std::shared_ptr<const TimeGridSnapshot> insertGrid()
{
    return grid({
        handle(31, 0.0, 0.0, HandleKind::ClipStart),
        handle(47, 0.4, 0.3),
        handle(35, 0.8, 0.8),
        handle(39, 1.2, 1.2, HandleKind::ClipEnd)
    });
}

bool checkInsertMappingIdAndKind()
{
    const auto result = planTimeGridInsert(insertGrid(), 0.55);
    if (result.status != TimeGridInsertStatus::Inserted || result.snapshot == nullptr
        || result.insertedHandleId != 48 || result.snapshot->handles().size() != 5)
        return false;
    const auto& inserted = result.snapshot->handles()[2];
    return inserted.id == 48
        && inserted.kind == HandleKind::UserAdded
        && std::abs(inserted.source_seconds - 0.6) < 1e-12
        && inserted.output_seconds == 0.55;
}

bool checkInsertOutputAndSourceGapRejections()
{
    const auto outputGap = planTimeGridInsert(insertGrid(), 0.32);
    const auto sourceGap = planTimeGridInsert(insertGrid(), 0.4);
    return outputGap.status == TimeGridInsertStatus::OutputSpacing
        && outputGap.snapshot == nullptr
        && sourceGap.status == TimeGridInsertStatus::SourceSpacing
        && sourceGap.snapshot == nullptr;
}

bool checkInsertBoundariesRejected()
{
    const auto atStart = planTimeGridInsert(insertGrid(), 0.0);
    const auto atExistingHandle = planTimeGridInsert(insertGrid(), 0.3);
    const auto beyondEnd = planTimeGridInsert(insertGrid(), 1.25);
    return atStart.status == TimeGridInsertStatus::InvalidTime
        && atExistingHandle.status == TimeGridInsertStatus::OutputSpacing
        && beyondEnd.status == TimeGridInsertStatus::SourceSpacing;
}

bool checkDeleteSelectedHandleAndEndpoints()
{
    const auto original = insertGrid();
    const auto deleted = planTimeGridDelete(original, 47);
    const auto clipStart = planTimeGridDelete(original, 31);
    const auto clipEnd = planTimeGridDelete(original, 39);
    const auto missing = planTimeGridDelete(original, 99);
    return deleted.status == TimeGridDeleteStatus::Deleted
        && deleted.snapshot != nullptr
        && deleted.snapshot->handles().size() == 3
        && deleted.snapshot->handles()[1].id == 35
        && clipStart.status == TimeGridDeleteStatus::Endpoint
        && clipStart.snapshot == nullptr
        && clipEnd.status == TimeGridDeleteStatus::Endpoint
        && clipEnd.snapshot == nullptr
        && missing.status == TimeGridDeleteStatus::NotFound
        && missing.snapshot == nullptr;
}

} // namespace

int main()
{
    if (!checkSingleHandleClamp()) {
        std::cerr << "TimeGrid single-handle clamp failed\n";
        return 1;
    }
    if (!checkSelectedGroupTwoPassClamp()) {
        std::cerr << "TimeGrid selected-group two-pass clamp failed\n";
        return 1;
    }
    if (!checkTightGroupRegionAborts()) {
        std::cerr << "TimeGrid tight group region abort failed\n";
        return 1;
    }
    if (!checkInsertMappingIdAndKind()) {
        std::cerr << "TimeGrid insert mapping/id/kind failed\n";
        return 1;
    }
    if (!checkInsertOutputAndSourceGapRejections()) {
        std::cerr << "TimeGrid insert spacing rejection failed\n";
        return 1;
    }
    if (!checkInsertBoundariesRejected()) {
        std::cerr << "TimeGrid insert boundary rejection failed\n";
        return 1;
    }
    if (!checkSlicePreservesLocalWarp()) {
        std::cerr << "TimeGrid slice local warp failed\n";
        return 1;
    }
    if (!checkSlicePreservesMinimumTailSpacing()) {
        std::cerr << "TimeGrid slice lost handle at 150 ms tail boundary\n";
        return 1;
    }
    if (!checkSliceUnrepresentableWarpIsIdentity()) {
        std::cerr << "TimeGrid slice with out-of-window output must be identity\n";
        return 1;
    }
    if (!checkSliceIdentityAndEmptyWindow()) {
        std::cerr << "TimeGrid slice identity/empty window failed\n";
        return 1;
    }
    if (!checkDeleteSelectedHandleAndEndpoints()) {
        std::cerr << "TimeGrid selected-handle delete failed\n";
        return 1;
    }
    return 0;
}
