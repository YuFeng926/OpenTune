#include "../Source/Plugin/Capture/CaptureSession.h"
#include "../Source/Utils/TimeCoordinate.h"

#include <algorithm>
#include <cstdio>
#include <vector>

#include "TestAssert.h"

namespace {

using OpenTune::ContentKey;
using OpenTune::DomainKind;
using OpenTune::Capture::CaptureSession;
using OpenTune::Capture::ProcessorBindings;

bool containsObjectId(const std::vector<ContentKey>& keys, uint64_t objectId)
{
    return std::any_of(keys.begin(), keys.end(), [objectId](const ContentKey& key) {
        return key.domainKind == DomainKind::RegularVST3Capture && key.objectId == objectId;
    });
}

std::shared_ptr<juce::AudioBuffer<float>> makeAudio(int samples)
{
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, samples);
    audio->clear();
    return audio;
}

bool testEmptyArchive()
{
    CaptureSession source({});
    const auto archive = source.serialize();

    CaptureSession restored({});
    return restored.deserialize(archive) && restored.listSegments().empty();
}

bool testReplaceRetireSemantics()
{
    CaptureSession archiveSource({});
    archiveSource.testInjectEditedSegment(0.0, 1.0, 5, makeAudio(44100), 44100.0);
    const auto archive = archiveSource.serialize();

    std::vector<ContentKey> retired;
    ProcessorBindings bindings;
    bindings.retireSegment = [&retired](ContentKey key) { retired.push_back(key); };
    CaptureSession restored(std::move(bindings));

    restored.testInjectEditedSegment(0.0, 1.0, 5, makeAudio(44100), 44100.0);
    restored.testInjectProcessingSegment(0.0, 2.0, 7, makeAudio(88200), 44100.0);

    // The restored archive reuses key 5 and replaces key 7. The stale owner of key 5
    // must not retire the cache the restored segment republishes.
    if (!restored.deserialize(archive))
        return false;

    for (int tick = 0; tick < 8; ++tick)
        restored.tick();

    const auto segments = restored.listSegments();
    return segments.size() == 1
        && segments.front().contentKey.objectId == 5
        && !containsObjectId(retired, 5)
        && containsObjectId(retired, 7);
}

bool nearlyEqual(double lhs, double rhs)
{
    return OpenTune::TestSupport::nearlyEqual(lhs, rhs, 1.0e-9);
}

// 恢复时 PCM 原点必须与来源窗口同一个数，且二次存盘不得损坏：
// hostStartSample=44100、takeOriginHostSample=22050（非零且不相等）的段
// 存盘 → 读回 → 再存 → 再读，五项原点/窗口数值必须原样不变。
bool testRestoreCarriesTakeOriginIntoPcmOrigin()
{
    constexpr int64_t kHostStartSamples = 44100;
    constexpr int64_t kTakeOriginSamples = 22050;
    constexpr int kPcmSamples = 4410;

    const auto checkRestored = [kTakeOriginSamples, kPcmSamples](CaptureSession& session,
                                                                 uint64_t segmentId) {
        auto* restoredSeg = session.findSegmentByContentKey(
            ContentKey{DomainKind::RegularVST3Capture, segmentId, 0});
        if (restoredSeg == nullptr)
            return false;
        const auto snap = restoredSeg->content->snapshotContent();
        return snap != nullptr
            && restoredSeg->takeOriginHostSample == kTakeOriginSamples
            && snap->nativeSource.firstSourceSample == kTakeOriginSamples
            && snap->firstCanonicalSample == kTakeOriginSamples
            && nearlyEqual(snap->sourceWindow.sourceStartSeconds, 0.5)
            && nearlyEqual(snap->sourceWindow.sourceEndSeconds - snap->sourceWindow.sourceStartSeconds,
                           OpenTune::TimeCoordinate::samplesToSeconds(kPcmSamples, 44100.0));
    };

    CaptureSession source({});
    const auto id = source.testInjectEditedSegment(0.0, 0.1, 5, makeAudio(kPcmSamples), 44100.0);
    auto* seg = source.findSegmentByContentKey(
        ContentKey{DomainKind::RegularVST3Capture, id, 0});
    if (seg == nullptr)
        return false;
    seg->hostStartSample.store(kHostStartSamples, std::memory_order_release);
    seg->takeOriginHostSample = kTakeOriginSamples;

    const auto archive = source.serialize();
    CaptureSession restored({});
    if (!restored.deserialize(archive))
        return false;
    if (!checkRestored(restored, id))
        return false;

    // 二次存盘：恢复态再存再读，同一组数值必须原样保留。
    const auto archive2 = restored.serialize();
    CaptureSession restored2({});
    return restored2.deserialize(archive2) && checkRestored(restored2, id);
}

} // namespace

int main()
{
    if (!testEmptyArchive())
    {
        std::fputs("FAIL: empty capture archive\n", stderr);
        return 1;
    }

    if (!testReplaceRetireSemantics())
    {
        std::fputs("FAIL: capture replace retire semantics\n", stderr);
        return 1;
    }

    if (!testRestoreCarriesTakeOriginIntoPcmOrigin())
    {
        std::fputs("FAIL: capture restore must carry take origin into PCM origin\n", stderr);
        return 1;
    }

    std::puts("CapturePersistence tests passed.");
    return 0;
}
