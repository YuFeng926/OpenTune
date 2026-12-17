#include "../Source/Plugin/Capture/CaptureSession.h"
#include "../Source/Plugin/Vst3ProcessorStateCodec.h"
#include "../Source/Utils/PitchCurve.h"
#include "../Source/Utils/TimeCoordinate.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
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

bool testInvalidSampleCountsPreserveSession()
{
    int notifications = 0;
    ProcessorBindings bindings;
    bindings.publishPlaybackSource = [&](ContentKey, const auto&) { ++notifications; };
    bindings.requestFullRender = [&](ContentKey) { ++notifications; };
    CaptureSession session(std::move(bindings));
    session.testInjectEditedSegment(0.0, 0.1, 5, makeAudio(4410), 44100.0);
    const auto owners = session.testSegments();
    const auto before = session.serialize();
    const auto views = session.testPublishedViewCount();

    const auto rejects = [&](int64_t hostSamples, int pcmSamples) {
        CaptureSession source({});
        source.testInjectEditedSegment(0.0, 0.1, 10, makeAudio(4410), 44100.0);
        source.testInjectEditedSegment(1.0, 0.1, 11,
                                       pcmSamples ? makeAudio(pcmSamples) : nullptr, 44100.0);
        source.testSegments().back()->hostSampleCount.store(hostSamples);
        return !session.deserialize(source.serialize())
            && session.testSegments() == owners && session.serialize() == before
            && session.getActiveDisplaySegmentId() == 5
            && session.testPublishedViewCount() == views && notifications == 0;
    };

    return rejects(4411, 4410) && rejects(0, 4410)
        && rejects(4410, 0) && rejects(-1, 0);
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

bool testRestoreSkipsOnlyFailedRenderRequests()
{
    using OpenTune::Capture::SegmentState;
    using OpenTune::OriginalF0State;
    CaptureSession source({});
    const ContentKey failed{DomainKind::RegularVST3Capture, 1, 0};
    source.testInjectProcessingSegment(0.0, 0.1, failed.objectId, makeAudio(4410), 44100.0);
    if (!source.commitSegmentF0Result(failed, makePitchCurve(), OriginalF0State::Ready))
        return false;
    source.onRenderFailed(failed, "test render failure");
    source.testInjectEditedSegment(1.0, 0.1, 2, makeAudio(4410), 44100.0);
    source.testInjectProcessingSegment(2.0, 0.1, 3, makeAudio(4410), 44100.0);

    auto archive = source.serialize();
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<ContentKey> requests;
        std::vector<ContentKey> published;
        ProcessorBindings bindings;
        bindings.publishPlaybackSource = [&](ContentKey key, const auto&) { published.push_back(key); };
        bindings.requestFullRender = [&](ContentKey key) { requests.push_back(key); };
        CaptureSession restored(std::move(bindings));
        if (!restored.deserialize(archive))
            return false;
        const auto* seg = restored.findSegmentByContentKey(failed);
        if (!seg || seg->getState() != SegmentState::Failed
            || seg->content->content().analysis.originalF0State != OriginalF0State::Ready
            || !containsObjectId(published, failed.objectId)
            || restored.getActiveDisplaySegmentId() != 2
            || requests.size() != 2 || !containsObjectId(requests, 2) || !containsObjectId(requests, 3))
            return false;
        if (pass == 0)
            archive = restored.serialize();
    }
    return true;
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

// ── v12–v18 档案兼容 ────────────────────────────────────────────────────
// 手写每个版本的真实字节布局（字段集合与次序按该版本），验证 deserialize 全部
// 可读，且 takeOrigin / pitch curve 的各版本差异字段按正确顺序落位。

constexpr uint64_t kCompatId = 900;
constexpr int64_t kCompatHostStart = 44100;
constexpr int64_t kCompatTakeOriginWritten = 22050;
constexpr int kCompatPcmSamples = 2048;
constexpr int kCompatPcmChannels = 1;
constexpr double kCompatOriginSeconds = 0.123;
constexpr float kCompatRetuneSpeed = 0.11f;
constexpr float kCompatVibratoDepth = 0.22f;
constexpr float kCompatVibratoRate = 0.33f;
constexpr float kCompatPitchDriftScale = 0.44f;

std::vector<float> compatOriginalF0() { return {110.0f, 220.0f}; }
std::vector<float> compatOriginalEnergy() { return {0.5f, 0.6f}; }
std::vector<float> compatF0Data() { return {120.0f, 240.0f}; }
std::vector<float> compatBaseF0Data() { return {130.0f, 260.0f}; }

void writeFloatVectorTo(juce::MemoryOutputStream& stream, const std::vector<float>& values)
{
    stream.writeInt(static_cast<int>(values.size()));
    if (!values.empty())
        stream.write(values.data(), sizeof(float) * values.size());
}

juce::MemoryBlock buildSyntheticArchive(int fileVersion)
{
    juce::MemoryBlock out;
    juce::MemoryOutputStream stream(out, false);

    const juce::String xml =
        "<CaptureSession><Segment id=\"" + juce::String(static_cast<juce::int64>(kCompatId))
        + "\" creationOrder=\"" + juce::String(static_cast<juce::int64>(kCompatId))
        + "\"/></CaptureSession>";
    const auto xmlUtf8 = xml.toRawUTF8();
    const int xmlLen = static_cast<int>(std::strlen(xmlUtf8));

    stream.writeInt(static_cast<int>(0x4341507A));  // 'CAPz'
    stream.writeInt(fileVersion);
    stream.writeInt(xmlLen);
    stream.write(xmlUtf8, static_cast<size_t>(xmlLen));

    // 段固定字节（v12–v18 共用，除 takeOrigin 仅 v15+ 写入）
    stream.writeInt64(static_cast<juce::int64>(kCompatId));
    stream.writeInt64(static_cast<juce::int64>(kCompatId));
    stream.writeDouble(0.0);    // T_start
    stream.writeDouble(0.1);    // durationSeconds
    stream.writeDouble(44100.0);
    stream.writeInt(kCompatPcmChannels);
    stream.writeInt(static_cast<int>(OpenTune::Capture::SegmentState::Edited));
    stream.writeInt64(kCompatHostStart);
    stream.writeInt64(kCompatPcmSamples);  // hostSampleCount == PCM 样本数
    if (fileVersion >= 15)
        stream.writeInt64(kCompatTakeOriginWritten);

    stream.writeInt(kCompatPcmSamples);
    stream.writeInt(kCompatPcmChannels);
    for (int s = 0; s < kCompatPcmSamples; ++s)
        stream.writeFloat(0.25f);

    stream.writeInt(static_cast<int>(OpenTune::OriginalF0State::Ready));
    stream.writeInt(0);  // detectedKey.root
    stream.writeInt(0);  // detectedKey.scale
    stream.writeFloat(0.0f);
    stream.writeInt(0);  // detectedKey.origin

    // pitch curve：v16+ 有 originSeconds；段字段按版本
    stream.writeInt(1);            // hasCurve
    stream.writeInt(512);          // hopSize
    stream.writeDouble(44100.0);   // sampleRate
    if (fileVersion >= 16)
        stream.writeDouble(kCompatOriginSeconds);
    writeFloatVectorTo(stream, compatOriginalF0());
    writeFloatVectorTo(stream, compatOriginalEnergy());

    stream.writeInt(1);            // 一个修正段
    stream.writeInt(0);            // startFrame
    stream.writeInt(2);            // endFrame
    writeFloatVectorTo(stream, compatF0Data());
    if (fileVersion >= 14 && fileVersion <= 16)   // v14–v16：baseF0Data 在 source 之前
        writeFloatVectorTo(stream, compatBaseF0Data());
    stream.writeInt(static_cast<int>(OpenTune::PitchCorrectionSegment::Source::HandDraw));
    if (fileVersion >= 18)                        // v18：baseF0Data 在 source 之后
        writeFloatVectorTo(stream, compatBaseF0Data());
    if (fileVersion != 17) {                      // v17 无段参数
        stream.writeFloat(kCompatRetuneSpeed);
        if (fileVersion >= 18) {                  // v18 新序
            stream.writeFloat(kCompatVibratoDepth);
            stream.writeFloat(kCompatVibratoRate);
            stream.writeFloat(kCompatPitchDriftScale);
        } else {                                  // v12–v16 旧序
            stream.writeFloat(kCompatPitchDriftScale);
            stream.writeFloat(kCompatVibratoDepth);
            stream.writeFloat(kCompatVibratoRate);
        }
    }

    if (fileVersion >= 13) {                      // v13+ 有 erasedRanges；v12 无
        stream.writeInt(1);
        stream.writeInt(0);
        stream.writeInt(1);
    }

    // 一个音符
    stream.writeInt(1);
    stream.writeDouble(0.0);
    stream.writeDouble(0.1);
    stream.writeFloat(220.0f);   // pitch
    stream.writeFloat(220.0f);   // originalPitch
    stream.writeFloat(0.0f);     // pitchOffset
    stream.writeFloat(0.5f);     // retuneSpeed
    stream.writeFloat(1.0f);     // pitchDriftScale
    stream.writeFloat(0.0f);     // vibratoDepth
    stream.writeFloat(5.0f);     // vibratoRate
    stream.writeFloat(0.0f);     // outputGainDb
    stream.writeInt(1);          // isVoiced
    stream.writeInt(0);          // hasEq

    stream.writeInt(0);          // envelope point count
    stream.writeInt(0);          // pitchShiftSemitone
    stream.writeInt(0);          // pitchShiftCents

    stream.writeInt(static_cast<int>(0x78434150));  // 'xCAP'
    stream.flush();
    return out;
}

bool checkCompatRestore(CaptureSession& restored, int fileVersion, int pcmSamples)
{
    auto* seg = restored.findSegmentByContentKey(
        ContentKey{DomainKind::RegularVST3Capture, kCompatId, 0});
    if (seg == nullptr || !seg->content)
        return false;

    const int64_t expectedTakeOrigin =
        fileVersion >= 15 ? kCompatTakeOriginWritten : kCompatHostStart;
    if (seg->takeOriginHostSample != expectedTakeOrigin)
        return false;

    const auto snap = seg->content->snapshotContent();
    if (!snap || snap->audioBuffer == nullptr
        || snap->audioBuffer->getNumSamples() != pcmSamples)
        return false;

    if (snap->notes.size() != 1)
        return false;
    const auto& note = snap->notes.front();
    if (!nearlyEqual(note.startTime, 0.0) || !nearlyEqual(note.endTime, 0.1)
        || !nearlyEqual(note.pitch, 220.0))
        return false;

    if (!snap->pitchCurve)
        return false;
    const auto& pc = *snap->pitchCurve;

    if (pc.getOriginalF0().size() != 2
        || !nearlyEqual(pc.getOriginalF0()[0], 110.0)
        || !nearlyEqual(pc.getOriginalF0()[1], 220.0))
        return false;

    const auto& segments = pc.getCorrectionSegments();
    if (segments.size() != 1)
        return false;
    const auto& cs = segments.front();
    if (cs.f0Data.size() != 2
        || !nearlyEqual(cs.f0Data[0], 120.0) || !nearlyEqual(cs.f0Data[1], 240.0))
        return false;
    // source 是 baseF0Data 位置的界标：v14–v16 写在 base 之后，v18 写在 base 之前。
    if (cs.source != OpenTune::PitchCorrectionSegment::Source::HandDraw)
        return false;

    const bool expectBase = (fileVersion >= 14 && fileVersion <= 16) || fileVersion >= 18;
    if (expectBase) {
        if (cs.baseF0Data.size() != 2
            || !nearlyEqual(cs.baseF0Data[0], 130.0)
            || !nearlyEqual(cs.baseF0Data[1], 260.0))
            return false;
    } else if (!cs.baseF0Data.empty()) {
        return false;
    }

    if (fileVersion == 17) {
        if (!nearlyEqual(cs.parameterSnapshot.retuneSpeed,
                         OpenTune::PitchControlConfig::kDefaultRetuneSpeedNormalized)
            || !nearlyEqual(cs.parameterSnapshot.vibratoDepth,
                            OpenTune::PitchControlConfig::kDefaultVibratoDepth)
            || !nearlyEqual(cs.parameterSnapshot.vibratoRate,
                            OpenTune::PitchControlConfig::kDefaultVibratoRateHz)
            || !nearlyEqual(cs.parameterSnapshot.pitchDriftScale, 1.0))
            return false;
    } else {
        if (!nearlyEqual(cs.parameterSnapshot.retuneSpeed, kCompatRetuneSpeed)
            || !nearlyEqual(cs.parameterSnapshot.vibratoDepth, kCompatVibratoDepth)
            || !nearlyEqual(cs.parameterSnapshot.vibratoRate, kCompatVibratoRate)
            || !nearlyEqual(cs.parameterSnapshot.pitchDriftScale, kCompatPitchDriftScale))
            return false;
    }

    // v12–v18 没有授权源字段：读回 false，段参数由音符派生。
    if (cs.parameterSnapshot.parametersAuthored)
        return false;

    const auto& erased = pc.getErasedRanges();
    if (fileVersion >= 13) {
        if (erased.size() != 1 || erased[0].startFrame != 0
            || erased[0].endFrameExclusive != 1)
            return false;
    } else if (!erased.empty()) {
        return false;
    }

    const double expectedOrigin = fileVersion >= 16 ? kCompatOriginSeconds : 0.0;
    if (!nearlyEqual(pc.getOriginSeconds(), expectedOrigin))
        return false;

    return true;
}

// 段参数授权源往返：显式覆写的段读回仍为 true，派生段保持 false
// （缺省 = 音符权威）。
bool testSegmentParametersAuthoredRoundTrips()
{
    OpenTune::PitchCorrectionSegment authored(
        0, 1, {120.0f}, OpenTune::PitchCorrectionSegment::Source::NoteBased);
    authored.parameterSnapshot.retuneSpeed = 0.7f;
    authored.parameterSnapshot.parametersAuthored = true;
    OpenTune::PitchCorrectionSegment derived(
        1, 2, {240.0f}, OpenTune::PitchCorrectionSegment::Source::NoteBased);
    derived.parameterSnapshot.retuneSpeed = 0.3f;

    const auto snapshot = std::make_shared<const OpenTune::PitchCurveSnapshot>(
        std::vector<float>{110.0f, 220.0f},
        std::vector<float>{0.5f, 0.6f},
        std::vector<OpenTune::PitchCorrectionSegment>{authored, derived}, 512, 44100.0);

    OpenTune::ContentState state;
    state.audioBuffer = makeAudio(kEqPcmSamples);
    state.sampleRate = 44100.0;
    state.analysis.pitchCurve = OpenTune::PitchCurve::fromSnapshot(snapshot);

    CaptureSession source({});
    source.testInjectSegment(std::move(state), OpenTune::Capture::SegmentState::Edited,
                             0.0, 0.1, kEqSegmentId, 44100.0);

    CaptureSession restored({});
    if (!restored.deserialize(source.serialize()))
        return false;
    auto* seg = restored.findSegmentByContentKey(
        ContentKey{DomainKind::RegularVST3Capture, kEqSegmentId, 0});
    if (seg == nullptr || !seg->content)
        return false;
    const auto restoredSnapshot = seg->content->snapshotContent();
    if (!restoredSnapshot->pitchCurve)
        return false;
    const auto& segments = restoredSnapshot->pitchCurve->getCorrectionSegments();
    return segments.size() == 2
        && segments[0].parameterSnapshot.parametersAuthored
        && !segments[1].parameterSnapshot.parametersAuthored;
}

bool testCrossVersionArchiveCompatibility()
{
    for (int version = 12; version <= 18; ++version) {
        CaptureSession restored({});
        if (!restored.deserialize(buildSyntheticArchive(version))
            || !checkCompatRestore(restored, version, kCompatPcmSamples))
            return false;
    }
    return true;
}

// 1.8.3 (979efb54): OTST v11 directly appends CAPz v14, without a size prefix.
// Keep the wire values independent of the current writer and enum definitions.
bool testOpenTune183Otst11Capz14()
{
    juce::MemoryOutputStream out;
    out.writeInt(0x4F545354);
    out.writeInt(11);
    out.writeInt(125);
    out.writeInt(144);
    out.writeInt(0x4341507A);
    out.writeInt(14);
    constexpr char xml[] =
        R"(<CaptureSession><Segment id="900" creationOrder="900" T_start="1.0" )"
        R"(durationSeconds="0.1" captureSampleRate="44100.0" captureChannels="1" )"
        R"(noteTopologyInitialized="1"/></CaptureSession>)";
    out.writeInt(sizeof(xml) - 1);
    out.write(xml, sizeof(xml) - 1);
    out.writeInt64(900);
    out.writeInt64(900);
    out.writeDouble(1.0);
    out.writeDouble(0.1);
    out.writeDouble(44100.0);
    out.writeInt(1);
    out.writeInt(3); // Edited
    out.writeInt64(44100);
    out.writeInt64(4410); // No take origin in v14.
    out.writeInt(4410);
    out.writeInt(1);
    for (int i = 0; i < 4410; ++i)
        out.writeFloat(0.25f);

    out.writeInt(2); // Ready
    out.writeInt(9); // A minor, manual
    out.writeInt(1);
    out.writeFloat(0.75f);
    out.writeInt(2);
    out.writeInt(1); // Pitch curve, no originSeconds in v14.
    out.writeInt(512);
    out.writeDouble(44100.0);
    writeFloatVectorTo(out, {110.0f, 220.0f});
    writeFloatVectorTo(out, {0.5f, 0.6f});
    out.writeInt(1); // One correction [0, 2).
    out.writeInt(0);
    out.writeInt(2);
    writeFloatVectorTo(out, {120.0f, 240.0f});
    writeFloatVectorTo(out, {130.0f, 260.0f}); // baseF0Data precedes source.
    out.writeInt(2); // HandDraw
    for (float value : {0.11f, 0.44f, 0.22f, 0.33f}) // retune, drift, depth, rate
        out.writeFloat(value);
    out.writeInt(1); // One erased range [0, 1).
    out.writeInt(0);
    out.writeInt(1);

    out.writeInt(1); // One voiced note with a bypassed peak filter.
    out.writeDouble(0.0);
    out.writeDouble(0.1);
    for (float value : {220.f, 210.f, 0.5f, 0.6f, 1.f, 0.2f, 5.f, -2.f})
        out.writeFloat(value);
    out.writeInt(1); // voiced
    out.writeInt(1); // has EQ
    out.writeInt(1); // active
    out.writeInt(1); // filter count
    out.writeInt(2); // Peak
    out.writeFloat(3000.f);
    out.writeFloat(-3.5f);
    out.writeFloat(1.5f);
    out.writeInt(1); // palette slot
    out.writeInt(1); // bypassed
    out.writeInt(1); // Volume envelope
    out.writeDouble(0.05);
    out.writeFloat(-4.f);
    out.writeInt(2); // semitones
    out.writeInt(-15); // cents
    out.writeInt(0x78434150);

    OpenTune::Vst3ProcessorOuterState outer;
    CaptureSession restored({});
    if (!OpenTune::Vst3ProcessorStateCodec::decode(out.getData(), static_cast<int>(out.getDataSize()), outer)
        || outer.sourceVersion != 11 || outer.uiZoomPercent != 125 || outer.trackHeight != 144
        || !restored.deserialize(outer.captureTail) || restored.testSegments().size() != 1
        || !checkCompatRestore(restored, 14, 4410))
        return false;

    const auto& seg = restored.testSegments().front();
    const auto snap = seg->content->snapshotContent();
    const auto& note = snap->notes.front();
    const auto& points = snap->volumeEnvelope.points();
    return restored.getActiveDisplaySegmentId() == 900 && seg->creationOrder == 900
        && seg->hostStartSample.load() == 44100 && seg->hostSampleCount.load() == 4410
        && seg->T_start.load() == 1.0 && seg->durationSeconds == 0.1
        && snap->audioBuffer->getSample(0, 4409) == 0.25f
        && snap->originalF0State == OpenTune::OriginalF0State::Ready
        && snap->detectedKey.root == OpenTune::Key::A && snap->detectedKey.scale == OpenTune::Scale::Minor
        && snap->detectedKey.origin == OpenTune::Origin::Manual && snap->detectedKey.confidence == 0.75f
        && snap->pitchCurve->getOriginalEnergy() == compatOriginalEnergy()
        && snap->noteTopologyInitialized && note.isVoiced && note.originalPitch == 210.f
        && note.pitchOffset == 0.5f && note.retuneSpeed == 0.6f && note.pitchDriftScale == 1.f
        && note.vibratoDepth == 0.2f && note.vibratoRate == 5.f && note.outputGainDb == -4.f
        && note.eq && note.eq->active && note.eq->filters.size() == 1
        && note.eq->filters.front() == makeNoteEq().filters[1]
        && points.size() == 1 && points[0].timeSeconds == 0.05 && points[0].gainDb == -4.f
        && snap->pitchShiftSettings.semitone == 2 && snap->pitchShiftSettings.cents == -15;
}

} // namespace

int main()
{
    if (!testEmptyArchive())
    {
        std::fputs("FAIL: empty capture archive\n", stderr);
        return 1;
    }

    if (!testInvalidSampleCountsPreserveSession())
    {
        std::fputs("FAIL: invalid sample count must reject the archive without changing the session\n", stderr);
        return 1;
    }

    if (!testOpenTune183Otst11Capz14())
    {
        std::fputs("FAIL: OpenTune 1.8.3 OTST v11 / CAPz v14 restore\n", stderr);
        return 1;
    }

    if (!testRestoreSkipsOnlyFailedRenderRequests())
    {
        std::fputs("FAIL: restore must request renders for Edited and Processing but not Failed\n", stderr);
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

    if (!testSegmentParametersAuthoredRoundTrips())
    {
        std::fputs("FAIL: capture segment parameters authored flag must round-trip\n", stderr);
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

    if (!testCrossVersionArchiveCompatibility())
    {
        std::fputs("FAIL: capture restore must accept v12-v18 archives with correct field layout\n", stderr);
        return 1;
    }

    std::puts("CapturePersistence tests passed.");
    return 0;
}
