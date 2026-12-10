#include "../Source/Plugin/Capture/CaptureSession.h"
#include "../Source/Utils/PitchCurve.h"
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

constexpr uint64_t kEqSegmentId = 5;
constexpr int kEqPcmSamples = 4410;

std::shared_ptr<OpenTune::PitchCurve> makePitchCurve()
{
    const auto snapshot = std::make_shared<const OpenTune::PitchCurveSnapshot>(
        std::vector<float>{110.0f, 220.0f},
        std::vector<float>{0.5f, 0.6f},
        std::vector<OpenTune::PitchCorrectionSegment>{}, 512, 44100.0);
    return OpenTune::PitchCurve::fromSnapshot(snapshot);
}

// 三条滤波器的合法链：slot 唯一、其中一条 bypassed，覆盖 v10 的全部 EQ 字段。
OpenTune::EqSettings makeNoteEq()
{
    OpenTune::EqSettings eq;
    eq.active = true;
    eq.filters = {
        {OpenTune::EqFilterType::LowShelf, 500.0f, 0.0f, 2.0f, 0, false},
        {OpenTune::EqFilterType::Peak, 3000.0f, -3.5f, 1.5f, 1, true},
        {OpenTune::EqFilterType::HighShelf, 8000.0f, 2.0f, 2.0f, 2, false},
    };
    return eq;
}

// 单段单音符档：EQ 原样进模型再存盘（写入端不校验，读端负责整份拒收）。
juce::MemoryBlock archiveWithNoteEq(const OpenTune::EqSettings& eq)
{
    OpenTune::Note note;
    note.startTime = 0.0;
    note.endTime = 0.1;
    note.pitch = 220.0f;
    note.originalPitch = 220.0f;
    note.eq = eq;

    OpenTune::ContentState state;
    state.audioBuffer = makeAudio(kEqPcmSamples);
    state.sampleRate = 44100.0;
    state.analysis.pitchCurve = makePitchCurve();
    state.notes = {note};

    CaptureSession source({});
    source.testInjectSegment(std::move(state), OpenTune::Capture::SegmentState::Edited,
                             0.0, 0.1, kEqSegmentId, 44100.0);
    return source.serialize();
}

// 有效 EQ 往返：active、type/frequency/gain/q、slot 唯一性、bypassed 逐字段一致。
bool testNoteEqRoundTrips()
{
    const auto expected = makeNoteEq();
    CaptureSession restored({});
    if (!restored.deserialize(archiveWithNoteEq(expected)))
        return false;

    auto* seg = restored.findSegmentByContentKey(
        ContentKey{DomainKind::RegularVST3Capture, kEqSegmentId, 0});
    if (seg == nullptr || !seg->content)
        return false;
    const auto snap = seg->content->snapshotContent();
    if (snap->notes.size() != 1 || !snap->notes.front().eq.has_value())
        return false;

    const auto& eq = *snap->notes.front().eq;
    return eq.active == expected.active
        && eq.filters.size() == expected.filters.size()
        && std::equal(eq.filters.begin(), eq.filters.end(), expected.filters.begin())
        && eq.filters[1].bypassed
        && eq.filters[0].paletteSlot == 0
        && eq.filters[1].paletteSlot == 1
        && eq.filters[2].paletteSlot == 2;
}

// filterCount==0（空链）：写端原样写出，读端按既有规则整份拒收。
bool testEmptyNoteEqChainRejected()
{
    OpenTune::EqSettings eq;
    eq.filters.clear();
    CaptureSession restored({});
    return !restored.deserialize(archiveWithNoteEq(eq));
}

// slot==-1：逐项判定已删除，拒收由 EqSettings::isValid() 的 slot 范围判定承担。
bool testOutOfRangeNoteEqSlotRejected()
{
    auto eq = makeNoteEq();
    eq.filters[1].paletteSlot = -1;
    CaptureSession restored({});
    return !restored.deserialize(archiveWithNoteEq(eq));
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

    if (!testNoteEqRoundTrips())
    {
        std::fputs("FAIL: capture note EQ must round-trip field by field\n", stderr);
        return 1;
    }

    if (!testEmptyNoteEqChainRejected())
    {
        std::fputs("FAIL: capture restore must reject an empty note EQ chain\n", stderr);
        return 1;
    }

    if (!testOutOfRangeNoteEqSlotRejected())
    {
        std::fputs("FAIL: capture restore must reject an out-of-range note EQ slot\n", stderr);
        return 1;
    }

    std::puts("CapturePersistence tests passed.");
    return 0;
}
