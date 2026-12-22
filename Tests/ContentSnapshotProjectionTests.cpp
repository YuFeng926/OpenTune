// 测试 target 未注入 ARA SDK include 路径，而 juce_audio_processors 在
// JucePlugin_Enable_ARA=1 时会拉入 <ARA_Library/...>。本文件只使用
// OpenTunePlaybackRenderer.h 中 ARA 守卫之外的实时门控函数，
// 故在本 TU 内关闭该宏；生产 target 的配置不受影响。
#undef JucePlugin_Enable_ARA

#include "../Source/Content/ContentSnapshotProjection.h"
#include "../Source/Content/CaptureSegmentContent.h"
#include "../Source/Content/StandaloneClipContent.h"
#include "../Source/Inference/TimeStretchCache.h"
#include "../Source/Utils/PlaybackAudioReader.h"
#include "../Source/Render/PlaybackReadSource.h"
#include "../Source/Render/StretcherPool.h"
#include "../Source/Utils/TimeCoordinate.h"
#include "../Source/Utils/F0Timeline.h"
#include "../Source/Utils/SourceWindow.h"
#include "../Source/Utils/PlacementFade.h"
#include "../Source/Utils/PitchUtils.h"
#include "../Source/Content/ContentPatchGeometry.h"
#include "../Source/DSP/AutoTunePitchShifter.h"
#include "../Source/ARA/OpenTunePlaybackRenderer.h"
#include "ContentEditCommandsStub.h"

#include "TestAssert.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

namespace {

bool nearlyEqual(double lhs, double rhs)
{
    return OpenTune::TestSupport::nearlyEqual(lhs, rhs, 1.0e-9);
}

std::shared_ptr<OpenTune::PitchCurve> makeUsableOriginalF0Curve()
{
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(256);
    curve->setSampleRate(16000.0);
    curve->setOriginalF0({440.0f, 441.0f, 442.0f});
    return curve;
}

bool testSnapSentinelLocksOnlyAuthoredNoteFrames()
{
    using namespace OpenTune;
    PitchCurve curve;
    curve.setHopSize(256);
    curve.setSampleRate(16000.0);
    curve.setOriginalF0(std::vector<float>(10, 440.0f));
    EditableContentSnapshot before;
    before.pitchCurve = curve.getSnapshot();
    const auto timeline = F0Timeline::forCurve(*before.pitchCurve);
    Note earlier;
    earlier.startTime = 0.0;
    earlier.endTime = timeline.timeAtFrame(4);
    earlier.pitch = earlier.originalPitch = 440.0f;
    earlier.retuneSpeed = 0.5f;
    Note target = earlier;
    target.startTime = timeline.timeAtFrame(2);
    target.endTime = timeline.timeAtFrame(8);
    target.retuneSpeed = -1.0f;
    before.notes = {earlier, target};

    const std::vector<std::size_t> targets{1};
    const auto ranges = ContentEditCommands::noteFrameRanges(*before.pitchCurve, before.notes, targets);
    auto calculationNotes = before.notes;
    calculationNotes[1].retuneSpeed = 1.0f;
    const NoteIndex calculationNotesIndex = NoteIndex::build(calculationNotes);
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        before, calculationNotes, calculationNotesIndex, ranges, {}, 1.0f, targets);
    if (!plan || plan->segments.size() != 2)
        return false;
    const auto& overlap = plan->segments.front();
    const auto& snapped = plan->segments.back();
    if (overlap.parameterSnapshot.parametersAuthored || overlap.parameterSnapshot.retuneSpeed != 0.5f
        || snapped.source != PitchCorrectionSegment::Source::NoteBased
        || !snapped.parameterSnapshot.parametersAuthored || snapped.parameterSnapshot.retuneSpeed != 1.0f)
        return false;

    const auto track = buildSnapModeTrack(before.notes,
        {{snapped.startFrame, snapped.endFrame, snapped.parameterSnapshot.retuneSpeed}},
        timeline.secondsPerFrame(), 0, 10, before.pitchCurve->getOriginSeconds());
    for (int frame = 0; frame < 10; ++frame)
        if (track[frame] != (frame >= 4))
            return false;
    return true;
}

bool testMixedSelectionReadsOnlyTheEditTarget()
{
    using namespace OpenTune;
    using namespace AudioEditingScheme;
    auto curve = makeUsableOriginalF0Curve();
    PitchCorrectionSegment first(0, 1, {440.0f}, PitchCorrectionSegment::Source::NoteBased);
    PitchCorrectionSegment second(1, 2, {441.0f}, PitchCorrectionSegment::Source::NoteBased);
    first.parameterSnapshot.retuneSpeed = 0.25f;
    second.parameterSnapshot.retuneSpeed = 0.5f;
    curve->replaceCorrectionSegments({first, second});
    const auto snapshot = curve->getSnapshot();
    std::vector<Note> notes(2);
    notes[0].retuneSpeed = 0.75f;
    notes[1].retuneSpeed = 1.0f;

    for (const auto scheme : {Scheme::CorrectedF0Primary, Scheme::NotesPrimary}) {
        const auto target = resolveParameterTarget({true, true}, scheme);
        const auto value = selectedPitchParameters(scheme, {0}, {{0, 1}}, notes, snapshot.get());
        const auto expected = target == ParameterTarget::FrameSelection
            ? first.parameterSnapshot.retuneSpeed : notes[0].retuneSpeed;
        if (!value || value->retuneSpeed != expected)
            return false;
    }
    return !selectedPitchParameters(Scheme::CorrectedF0Primary, {0}, {{0, 2}}, notes, snapshot.get())
        && !selectedPitchParameters(Scheme::CorrectedF0Primary, {0}, {{2, 3}}, notes, snapshot.get())
        && !selectedPitchParameters(Scheme::NotesPrimary, {0, 1}, {{0, 1}}, notes, snapshot.get());
}

bool testErasedRangesSurviveContentSnapshotProjection()
{
    auto curve = makeUsableOriginalF0Curve();
    curve->replaceErasedRangesInRange(0, 3, {{1, 2}});
    OpenTune::StandaloneClipContent clip(12);
    clip.applyOriginalF0(curve);
    const auto snapshot = clip.snapshotContent();
    return snapshot->pitchCurve != nullptr
        && snapshot->pitchCurve->getErasedRanges().size() == 1
        && snapshot->pitchCurve->getErasedRanges().front().startFrame == 1
        && snapshot->pitchCurve->getErasedRanges().front().endFrameExclusive == 2;
}

bool testErasedRangesSurviveF0CurveRebuild()
{
    auto previous = makeUsableOriginalF0Curve();
    previous->replaceErasedRangesInRange(0, 3, {{1, 2}});

    auto rebuilt = std::make_shared<OpenTune::PitchCurve>();
    rebuilt->setOriginalF0({450.0f, 451.0f, 452.0f, 453.0f});
    rebuilt->replaceErasedRangesInRange(
        0, static_cast<int>(rebuilt->size()),
        previous->getSnapshot()->getErasedRanges());

    const auto ranges = rebuilt->getSnapshot()->getErasedRanges();
    return ranges.size() == 1
        && ranges.front().startFrame == 1
        && ranges.front().endFrameExclusive == 2;
}

bool testCommonFieldsRoundTrip()
{
    // 新 owner/content 的运行时 revision 从 1 开始。
    if (OpenTune::ContentState{}.contentRevision != 1
        || OpenTune::EditableContentSnapshot{}.contentRevision != 1
        || !OpenTune::EditableContentSnapshot{}.timeGrid
        || !OpenTune::EditableContentSnapshot{}.timeGrid->isIdentity())
        return false;

    OpenTune::ContentState source;
    source.sourceWindow = OpenTune::SourceWindow{17, {}, 0.25, 1.5};
    source.audioBuffer = std::make_shared<juce::AudioBuffer<float>>(1, 4);
    source.sampleRate = 48000.0;
    source.analysis.originalF0State = OpenTune::OriginalF0State::Ready;
    source.analysis.detectedKey.root = OpenTune::Key::A;
    source.analysis.detectedKey.scale = OpenTune::Scale::Minor;
    source.analysis.detectedKey.confidence = 0.75f;
    source.analysis.detectedKey.origin = OpenTune::Origin::Automatic;
    source.analysis.silentGaps.push_back({100, 200, -48.0f});
    source.notes.push_back({});
    source.pitchShiftSettings = OpenTune::PitchShiftSettings{3, 25};
    source.volumeEnvelope = OpenTune::AutomationLane::fromSnapshot(
        std::vector<OpenTune::AutomationPoint>{{0.0, -1.0f}, {1.0, -3.0f}});
    source.timeGrid = OpenTune::TimeGridSnapshot::makeIdentity(
        source.sourceWindow.durationSeconds());
    source.notesRevision = 2;
    source.noteTopologyInitialized = true;
    source.pitchRevision = 3;
    source.timeGridRevision = 4;
    source.contentRevision = 7;
    source.audioRevision = 8;

    source.analysis.analysisRevision = 5;
    source.keyRevision = 6;
    source.pitchShiftRevision = 9;

    // 默认/空 ContentState 必须携带非空 identity grid（identity 不用 nullptr 表达）。
    if (!source.timeGrid || !source.timeGrid->isIdentity())
        return false;

    const auto snapshot = OpenTune::makeContentSnapshot(source);
    const auto restored = OpenTune::contentStateFromSnapshot(snapshot);

    return snapshot.sourceWindow.sourceId == 17
        && snapshot.sourceWindow.sourceStartSeconds == 0.25
        && snapshot.sourceWindow.sourceEndSeconds == 1.5
        && snapshot.audioBuffer == source.audioBuffer
        && nearlyEqual(snapshot.audioSampleRate, 48000.0)
        && snapshot.originalF0State == OpenTune::OriginalF0State::Ready
        && snapshot.detectedKey.root == OpenTune::Key::A
        && snapshot.detectedKey.scale == OpenTune::Scale::Minor
        && nearlyEqual(snapshot.detectedKey.confidence, 0.75)
        && snapshot.detectedKey.origin == OpenTune::Origin::Automatic
        && snapshot.silentGaps.size() == 1
        && snapshot.notes.size() == 1
        && snapshot.pitchShiftSettings == source.pitchShiftSettings
        && snapshot.volumeEnvelope.points().size() == 2
        && snapshot.notesRevision == 2
        && snapshot.noteTopologyInitialized
        && snapshot.pitchRevision == 3
        && snapshot.timeGridRevision == 4
        && snapshot.contentRevision == 7
        && snapshot.audioRevision == 8
        && snapshot.analysisRevision == 5
        && snapshot.keyRevision == 6
        && snapshot.pitchShiftRevision == 9
        && restored.analysis.analysisRevision == 5
        && restored.keyRevision == 6
        && restored.pitchShiftRevision == 9
        && snapshot.timeGrid == source.timeGrid
        && restored.timeGrid == snapshot.timeGrid
        && restored.sourceWindow.sourceId == source.sourceWindow.sourceId
        && restored.audioBuffer == source.audioBuffer
        && nearlyEqual(restored.sampleRate, 48000.0)
        && restored.analysis.originalF0State == source.analysis.originalF0State
        && restored.analysis.detectedKey.root == source.analysis.detectedKey.root
        && restored.analysis.silentGaps.size() == source.analysis.silentGaps.size()
        && restored.notes.size() == source.notes.size()
        && restored.volumeEnvelope.points().size() == source.volumeEnvelope.points().size()
        // 反向投影构造新 ContentState（新内容身份），不继承 snapshot 的运行时 revision。
        && restored.contentRevision == 1;
}

// contentStateFromSnapshot 是"new ContentState projection"：即使 snapshot 是
// revision=7 的运行时身份，新 state 也从默认 1 开始，而可编辑字段照常投影。
bool testContentStateProjectionStartsNewRuntimeRevision()
{
    OpenTune::EditableContentSnapshot snapshot;
    snapshot.contentRevision = 7;
    snapshot.notesRevision = 3;
    snapshot.notes.push_back({});
    snapshot.timeGrid = OpenTune::TimeGridSnapshot::bootstrapIdentity();

    const auto state = OpenTune::contentStateFromSnapshot(snapshot);

    return state.contentRevision == 1
        && state.notesRevision == 3
        && state.notes.size() == 1
        && state.timeGrid == snapshot.timeGrid;
}

// owner 负责按权威 sourceWindow 建立精确 TimeGrid；投影与发布只传递完整快照，
// 不补造、不修剪、也不按派生 buffer 长度重写。
bool testTimeGridIsNotRepairedAtProjectionOrPublicationBoundaries()
{
    OpenTune::ContentState state;
    state.audioBuffer = std::make_shared<juce::AudioBuffer<float>>(1, 44100);
    state.sampleRate = 44100.0;
    state.timeGrid.reset();
    const auto projected = OpenTune::makeContentSnapshot(state);
    if (projected.timeGrid != nullptr)
        return false;
    if (OpenTune::contentStateFromSnapshot(projected).timeGrid != nullptr)
        return false;

    state.sourceWindow = OpenTune::SourceWindow{7, "persistent-7", 2.0, 3.25};
    const auto ownerGrid = OpenTune::TimeGridSnapshot::makeIdentity(0.75);
    state.timeGrid = ownerGrid;
    const auto snapshot = std::make_shared<const OpenTune::EditableContentSnapshot>(
        OpenTune::makeContentSnapshot(state));
    if (snapshot->timeGrid != ownerGrid
        || !nearlyEqual(snapshot->timeGrid->totalDurationSeconds(), 0.75)
        || snapshot->sourceWindow.sourceStartSeconds != 2.0
        || snapshot->sourceWindow.sourceEndSeconds != 3.25)
        return false;

    OpenTune::TimeStretchCache timeStretchCache;
    const auto native = OpenTune::NativePcmSource{snapshot->audioBuffer, 44100.0, 0, 0};
    const auto source = OpenTune::makePlaybackReadSource(
        OpenTune::ContentKey{OpenTune::DomainKind::StandaloneClip, 1, 0},
        snapshot,
        native,
        snapshot->audioBuffer,
        44100.0,
        snapshot->firstCanonicalSample,
        std::make_shared<OpenTune::RenderCache>(),
        timeStretchCache);

    return source.contentSnapshot != nullptr
        && source.contentSnapshot->timeGrid == ownerGrid
        && nearlyEqual(source.contentSnapshot->timeGrid->totalDurationSeconds(), 0.75)
        && source.contentSnapshot->sourceWindow.sourceStartSeconds == 2.0
        && source.contentSnapshot->sourceWindow.sourceEndSeconds == 3.25
        && source.contentSnapshot->audioBuffer == snapshot->audioBuffer
        && source.nativeSource == native;
}

bool testStretcherHandleSurvivesPoolRemoval()
{
    OpenTune::StretcherPool pool;
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 77, 0};
    auto oldHandle = pool.getOrCreate(key, 44100.0, 1);
    if (oldHandle == nullptr)
        return false;

    pool.remove(key);
    auto newHandle = pool.getOrCreate(key, 44100.0, 1);
    return newHandle != nullptr && newHandle != oldHandle;
}

// zero-sample（duration 非正）音频不得把 timeGrid 写成 nullptr；
// bootstrap identity 保留且 timeGridRevision 不推进，真实 audio/content bump 保留。
bool testZeroSampleAudioKeepsBootstrapTimeGrid()
{
    juce::AudioBuffer<float> empty(2, 0);

    OpenTune::CaptureSegmentContent capture(5);
    capture.applyAudioBuffer(empty, 48000.0);
    if (!capture.content().timeGrid || !capture.content().timeGrid->isIdentity())
        return false;
    if (capture.content().timeGridRevision != 0)
        return false;
    if (capture.content().audioRevision != 1 || capture.content().contentRevision != 2)
        return false;

    OpenTune::StandaloneClipContent clip(9);
    clip.applyAudioBuffer(std::make_shared<const juce::AudioBuffer<float>>(2, 0), 48000.0);
    return clip.content().timeGrid != nullptr
        && clip.content().timeGrid->isIdentity()
        && clip.content().timeGridRevision == 0
        && clip.content().audioRevision == 1
        && clip.content().contentRevision == 2;
}

// Owner F0 成功提交必须一次性收口：state=Ready、analysisRevision/contentRevision
// 各前进一次；提交后的 Ready 幂等 setter 不得二次推进 contentRevision。
bool testStandaloneOriginalF0CommitAdvancesRevisionsOnce()
{
    OpenTune::StandaloneClipContent clip(11);
    const auto& before = clip.content();
    const uint64_t analysisBefore = before.analysis.analysisRevision;
    const uint64_t pitchBefore = before.pitchRevision;
    const uint64_t contentBefore = before.contentRevision;

    clip.applyOriginalF0(makeUsableOriginalF0Curve());

    const auto snapshot = clip.snapshotContent();
    if (snapshot->originalF0State != OpenTune::OriginalF0State::Ready)
        return false;
    if (!snapshot->hasUsableOriginalF0())
        return false;
    if (clip.content().analysis.analysisRevision != analysisBefore + 1)
        return false;
    if (clip.content().pitchRevision != pitchBefore + 1)
        return false;
    if (clip.content().contentRevision != contentBefore + 1)
        return false;

    // ContentRefresh 调用方随后仍会 setContentOriginalF0State(Ready)：同状态不得再 bump。
    clip.applyOriginalF0State(OpenTune::OriginalF0State::Ready);
    return clip.content().contentRevision == contentBefore + 1
        && clip.content().analysis.analysisRevision == analysisBefore + 1;
}

bool testCaptureSegmentOriginalF0CommitAdvancesRevisionsOnce()
{
    OpenTune::CaptureSegmentContent segment(7);
    segment.content().sourceWindow = OpenTune::SourceWindow{23, {}, 1.0, 2.0};
    const uint64_t analysisBefore = segment.content().analysis.analysisRevision;
    const uint64_t pitchBefore = segment.content().pitchRevision;
    const uint64_t contentBefore = segment.content().contentRevision;

    segment.applyOriginalF0(makeUsableOriginalF0Curve());

    const auto snapshot = segment.snapshotContent();
    if (snapshot->sourceWindow.sourceId != 23
        || !nearlyEqual(snapshot->sourceWindow.sourceStartSeconds, 1.0)
        || !nearlyEqual(snapshot->sourceWindow.sourceEndSeconds, 2.0))
        return false;
    if (snapshot->originalF0State != OpenTune::OriginalF0State::Ready)
        return false;
    if (!snapshot->hasUsableOriginalF0())
        return false;
    if (segment.content().analysis.analysisRevision != analysisBefore + 1)
        return false;
    if (segment.content().pitchRevision != pitchBefore + 1)
        return false;
    if (segment.content().contentRevision != contentBefore + 1)
        return false;

    // 失败/无曲线路径的 setter 保持幂等，不改变失败语义。
    segment.applyOriginalF0State(OpenTune::OriginalF0State::Ready);
    return segment.content().contentRevision == contentBefore + 1;
}

bool testIdentityTimeGridIsAlwaysPublishedAndNonIdentityMissIsSilent()
{
    auto identity = OpenTune::TimeGridSnapshot::makeIdentity(1.0);
    if (!identity)
        return false;

    OpenTune::ContentState state;
    state.audioBuffer = std::make_shared<juce::AudioBuffer<float>>(1, 44100);
    state.sampleRate = 44100.0;
    state.timeGrid = identity;
    state.contentRevision = 1;

    auto snapshot = std::make_shared<const OpenTune::EditableContentSnapshot>(
        OpenTune::makeContentSnapshot(state));
    if (!snapshot->timeGrid || !snapshot->timeGrid->isIdentity())
        return false;

    OpenTune::PlaybackReadSource source;
    source.contentSnapshot = snapshot;
    const auto audio = snapshot->audioBuffer;
    const auto native = OpenTune::NativePcmSource{audio, 44100.0, 0, 1};
    source.nativeSource = native;
    source.canonicalBuffer = audio;
    source.canonicalSampleRate = 44100.0;
    source.firstCanonicalSample = snapshot->firstCanonicalSample;
    source.preparedDry.buffer = audio;
    source.preparedDry.sampleRate = 44100.0;
    source.preparedDry.firstPreparedSample = 0;

    juce::AudioBuffer<float> destination(1, 4);
    OpenTune::PlaybackReadRequest request(source, 0, 44100.0, 4, 0.0);
    if (OpenTune::readPlaybackAudio(request, destination, 0) != 4)
        return false;

    std::vector<OpenTune::TimeHandle> handles = snapshot->timeGrid->handles();
    handles.insert(handles.begin() + 1, OpenTune::TimeHandle{
        99, 0.5, 0.75, OpenTune::HandleKind::UserAdded, OpenTune::Confidence::Default});
    auto warped = OpenTune::TimeGridSnapshot::makeFromHandles(std::move(handles));
    if (!warped || warped->isIdentity())
        return false;

    state.timeGrid = warped;
    snapshot = std::make_shared<const OpenTune::EditableContentSnapshot>(
        OpenTune::makeContentSnapshot(state));
    source.contentSnapshot = snapshot;
    destination.clear();
    const OpenTune::PlaybackReadRequest warpedRequest(source, 0, 44100.0, 4, 0.0);
    return OpenTune::readPlaybackAudio(warpedRequest, destination, 0) == 0;
}

// TimeStretchCache 的双版本键：(contentRevision, timeGridRevision) 必须同时匹配；
// 任一为旧值都必须 miss（返回 0），不得用旧内容/旧时间网格的切片。
bool testTimeStretchCacheDualRevisionKey()
{
    OpenTune::TimeStretchCache cache;
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 42, 0};
    cache.prepareForPlaybackSampleRate(44100.0);

    const uint32_t buildGeneration = cache.beginBuild(key);
    cache.store(key, {0.25f, -0.5f, 0.75f, -1.0f}, 5, 7, 44100.0, buildGeneration);

    juce::AudioBuffer<float> destination(1, 4);
    destination.clear();

    // 同 key、同 contentRevision/timeGridRevision：命中并返回全部样本。
    if (cache.sliceForOutputRange(key, 5, 7, 0, destination, 0, 4, 44100) != 4)
        return false;
    if (!nearlyEqual(destination.getSample(0, 0), 0.25f)
        || !nearlyEqual(destination.getSample(0, 3), -1.0f))
        return false;

    // 旧 contentRevision（timeGridRevision 相同）：miss。
    destination.clear();
    if (cache.sliceForOutputRange(key, 4, 7, 0, destination, 0, 4, 44100) != 0)
        return false;

    // 旧 timeGridRevision（contentRevision 相同）：miss。
    destination.clear();
    if (cache.sliceForOutputRange(key, 5, 6, 0, destination, 0, 4, 44100) != 0)
        return false;

    return true;
}

// ---------------------------------------------------------------------------
// 纯逻辑时间坐标/时间轴/区块渲染跨度契约（不触碰生产公式）
// ---------------------------------------------------------------------------

// secondsToSamples 是截断（truncation）语义，不是四舍五入。
bool testTimeCoordinateSecondsToSamplesTruncation()
{
    const double sampleRate = 44100.0;

    // 0.001s 在 44.1kHz 下精确为 44.1 样本，必须截断到 44。
    if (OpenTune::TimeCoordinate::secondsToSamples(0.001, sampleRate) != 44)
        return false;
    if (OpenTune::TimeCoordinate::secondsToSamples(1.0, sampleRate) != 44100)
        return false;
    return true;
}

bool testTimeCoordinateNearestPointProjection()
{
    const double sampleRate = 44100.0;
    return OpenTune::TimeCoordinate::secondsToSamplesNearest(0.001, sampleRate) == 44
        && OpenTune::TimeCoordinate::secondsToSamplesNearest(0.0011, sampleRate) == 49;
}

// Floor/Ceil 是时间区间端点的向外取整：floor 起点 <= 精确样本 <= ceil 终点。
bool testTimeCoordinateFloorCeilIntervalEndpoints()
{
    const double sampleRate = 44100.0;
    const double startSeconds = 0.0005;   // 22.05 样本
    const double endSeconds = 0.0015;     // 66.15 样本
    const double exactStart = startSeconds * sampleRate;
    const double exactEnd = endSeconds * sampleRate;

    const int64_t floorStart = OpenTune::TimeCoordinate::secondsToSamplesFloor(startSeconds, sampleRate);
    const int64_t ceilStart = OpenTune::TimeCoordinate::secondsToSamplesCeil(startSeconds, sampleRate);
    const int64_t floorEnd = OpenTune::TimeCoordinate::secondsToSamplesFloor(endSeconds, sampleRate);
    const int64_t ceilEnd = OpenTune::TimeCoordinate::secondsToSamplesCeil(endSeconds, sampleRate);

    if (floorStart != 22 || ceilStart != 23 || floorEnd != 66 || ceilEnd != 67)
        return false;

    // 非整数端点必须 floor != ceil；区间 [floor(start), ceil(end)) 覆盖 [start, end]。
    return floorStart != ceilStart
        && floorEnd != ceilEnd
        && static_cast<double>(floorStart) <= exactStart
        && exactStart <= static_cast<double>(ceilStart)
        && static_cast<double>(floorEnd) <= exactEnd
        && exactEnd <= static_cast<double>(ceilEnd);
}

// 跨采样率投影按未取整的精确秒数计算：同一时间边界从不同源采样率投影到同一目标样本，
// 相邻 chunk 共享边界投影后首尾相接（无缝隙/无重叠）。
bool testTimeCoordinateSampleRateProjectBoundaries()
{
    namespace TC = OpenTune::TimeCoordinate;

    // 0.25s 边界：44100Hz -> 11025 号样本，48000Hz -> 12000 号样本；投影到 96kHz 均为 24000。
    if (TC::sampleRateProject(11025, 44100.0, 96000.0) != 24000)
        return false;
    if (TC::sampleRateProject(12000, 48000.0, 96000.0) != 24000)
        return false;

    // 相邻 chunk: [0, 22050) + [22050, 44100) 投影到 48kHz 后与整段 [0, 44100) 长度守恒。
    const int64_t projectedStart = TC::sampleRateProject(0, 44100.0, 48000.0);
    const int64_t projectedBoundary = TC::sampleRateProject(22050, 44100.0, 48000.0);
    const int64_t projectedEnd = TC::sampleRateProject(44100, 44100.0, 48000.0);
    if (projectedBoundary != 24000)
        return false;
    if (projectedBoundary - projectedStart + (projectedEnd - projectedBoundary) != projectedEnd - projectedStart)
        return false;

    // 非整数比率走 round 语义：44100 -> 48000 的 100 号样本 = 108.84 -> 109。
    if (TC::sampleRateProject(100, 44100.0, 48000.0) != 109)
        return false;

    // 通用长度/诊断投影保持 1.8.3 的先除后乘，不允许被渲染边界修复带偏。
    if (TC::sampleRateProject(8001, 32000.0, 16000.0) != 4000) return false;
    if (TC::sampleRateProject(15, 44100.0, 22050.0) != 7) return false;

    return true;
}

// F0Timeline: 负/超范围 clamp、rangeForTimes 的 floor 起点 + ceil 排他终点、半开区间。
bool testF0TimelineClampAndHalfOpenRange()
{
    // hopSize=256 @ 16kHz => 0.016s/frame，共 10 帧（帧 0..9，排他终点 10）。
    OpenTune::F0Timeline timeline(256, 16000.0, 10);
    if (timeline.isEmpty() || timeline.endFrameExclusive() != 10)
        return false;

    // 负/超范围 clamp 到合法帧区间。
    if (timeline.frameAtOrBefore(-1.0) != 0 || timeline.frameAtOrBefore(1000.0) != 9)
        return false;
    if (timeline.exclusiveFrameAt(-1.0) != 0 || timeline.exclusiveFrameAt(1000.0) != 10)
        return false;

    // 起点 floor、终点 ceil：0.0201s -> 1.256 帧 -> 1；0.0495s -> 3.094 帧 -> 4。
    const auto midRange = timeline.rangeForTimes(0.0201, 0.0495);
    if (midRange.startFrame != 1 || midRange.endFrameExclusive != 4 || midRange.isEmpty())
        return false;

    // 半开区间: [2*spf, 4*spf) 恰好覆盖帧 2、3，不含帧 4。
    const auto exactRange = timeline.rangeForTimes(timeline.timeAtFrame(2), timeline.timeAtFrame(4));
    if (exactRange.startFrame != 2 || exactRange.endFrameExclusive != 4)
        return false;

    // 空半开区间（start == end）映射为空帧范围。
    const auto emptyRange = timeline.rangeForTimes(timeline.timeAtFrame(2), timeline.timeAtFrame(2));
    if (!emptyRange.isEmpty() || emptyRange.startFrame != 2 || emptyRange.endFrameExclusive != 2)
        return false;

    // 整体越界区间 clamp 到整条时间轴。
    const auto clamped = timeline.rangeForTimes(-1.0, 1000.0);
    return clamped.startFrame == 0 && clamped.endFrameExclusive == 10;
}

bool testContentRangeFrameConversionAndExactOverlap()
{
    constexpr int hopSize = 256;
    constexpr double sampleRate = 16000.0;
    constexpr int frameCount = 10;

    if (OpenTune::f0FrameRangeForSeconds(hopSize, sampleRate, frameCount, 0.023, 0.023)
        || OpenTune::f0FrameRangeForSeconds(hopSize, sampleRate, frameCount, 0.064, 0.032)
        || OpenTune::f0FrameRangeForSeconds(hopSize, sampleRate, frameCount, 0.16, 0.18))
        return false;

    const auto partial = OpenTune::f0FrameRangeForSeconds(hopSize, sampleRate, frameCount, 0.15, 0.18);
    const auto largeEnd = OpenTune::f0FrameRangeForSeconds(hopSize, sampleRate, frameCount, 0.15, 1.0e100);
    const auto boundary = OpenTune::f0FrameRangeForSeconds(hopSize, sampleRate, frameCount, 0.032, 0.064);
    const auto selection = OpenTune::f0FrameRangeForSeconds(hopSize, sampleRate, frameCount, 0.0201, 0.0495);
    const auto noteEndingAtStart = OpenTune::f0FrameRangeForSeconds(hopSize, sampleRate, frameCount, 0.019, 0.0201);
    const auto noteStartingAtEnd = OpenTune::f0FrameRangeForSeconds(hopSize, sampleRate, frameCount, 0.0495, 0.052);
    return partial && partial->startFrame == 9 && partial->endFrameExclusive == 10
           && largeEnd && largeEnd->startFrame == 9 && largeEnd->endFrameExclusive == 10
           && boundary && boundary->startFrame == 2 && boundary->endFrameExclusive == 4
           && selection && noteEndingAtStart && noteStartingAtEnd
           && OpenTune::halfOpenRangesOverlap(0.0201, 0.023, 0.0201, 0.0495)
           && !OpenTune::halfOpenRangesOverlap(0.019, 0.0201, 0.0201, 0.0495)
           && !OpenTune::halfOpenRangesOverlap(0.0495, 0.052, 0.0201, 0.0495)
           && OpenTune::halfOpenRangesOverlap(noteEndingAtStart->startFrame,
                                               noteEndingAtStart->endFrameExclusive,
                                               selection->startFrame,
                                               selection->endFrameExclusive)
           && OpenTune::halfOpenRangesOverlap(noteStartingAtEnd->startFrame,
                                               noteStartingAtEnd->endFrameExclusive,
                                               selection->startFrame,
                                               selection->endFrameExclusive);
}

// 帧号归属由乘法谓词决定：0.07s / 0.01s 在除法下会落到 6.999999999999999，
// 断言 0.07s 归属第 7 帧，不依赖任何容差。
bool testF0TimelineFramePredicateAtCentisecond()
{
    OpenTune::F0Timeline centisecond(160, 16000.0, 100);
    return centisecond.exclusiveFrameAt(0.07) == 7
        && centisecond.frameAtOrBefore(0.07) == 7
        && centisecond.exclusiveFrameAt(0.0) == 0
        && centisecond.frameAtOrBefore(0.0) == 0
        && centisecond.exclusiveFrameAt(1.0e100) == centisecond.endFrameExclusive()
        && centisecond.frameAtOrBefore(-1.0e100) == 0;
}

bool testF0TimelineNearestSplitBoundary()
{
    OpenTune::F0Timeline timeline(160, 16000.0, 100);
    if (timeline.nearestFrameBoundary(-1.0) != 0
        || timeline.nearestFrameBoundary(100.0) != 100)
        return false;

    if (timeline.nearestFrameBoundary(timeline.timeAtFrame(17)) != 17
        || timeline.nearestFrameBoundary(0.005) != 1     // 半帧 tie 归后一帧
        || timeline.nearestFrameBoundary(0.015) != 2
        || timeline.nearestFrameBoundary(0.024999) != 2
        || timeline.nearestFrameBoundary(0.025) != 3     // tie 归后一帧
        || timeline.nearestFrameBoundary(0.025001) != 3)
        return false;

    // frame time 由 double 乘法得到，与 sample 网格的 round-trip 只断言数值等价。
    for (int boundary = 1; boundary < timeline.endFrameExclusive(); ++boundary) {
        const double seconds = timeline.timeAtFrame(boundary);
        const int64_t sample = OpenTune::TimeCoordinate::secondsToSamplesNearest(
            seconds, OpenTune::TimeCoordinate::kRenderSampleRate);
        if (!nearlyEqual(OpenTune::TimeCoordinate::samplesToSeconds(
                sample, OpenTune::TimeCoordinate::kRenderSampleRate), seconds))
            return false;
    }

    // split 的 F0 分区按 frame index 半开：[0, boundary) + [boundary, N)；
    // nearest 在真实 hop/rate 的 frame time 上稳定，两个区间无缝无重叠。
    OpenTune::F0Timeline realistic(160, 16000.0, 1000);
    for (int frame = 1; frame < realistic.endFrameExclusive(); ++frame) {
        const int boundary = realistic.nearestFrameBoundary(realistic.timeAtFrame(frame));
        if (boundary != frame)
            return false;

        const auto leading = realistic.rangeForFrames(0, boundary);
        const auto trailing = realistic.rangeForFrames(boundary, realistic.endFrameExclusive());
        if (leading.startFrame != 0
            || leading.endFrameExclusive != boundary
            || trailing.startFrame != boundary
            || trailing.endFrameExclusive != realistic.endFrameExclusive())
            return false;

        if ((leading.endFrameExclusive - leading.startFrame)
                + (trailing.endFrameExclusive - trailing.startFrame)
            != realistic.endFrameExclusive())
            return false;
    }

    OpenTune::F0Timeline singleFrame(160, 16000.0, 1);
    return singleFrame.nearestFrameBoundary(0.004) == 0
        && singleFrame.nearestFrameBoundary(0.006) == 1;
}

bool testARAPlaybackRendererRealtimeStopGate()
{
    using Realtime = juce::AudioProcessor::Realtime;
    return !OpenTune::shouldRenderPlaybackBlock(Realtime::yes, false)
        && OpenTune::shouldRenderPlaybackBlock(Realtime::yes, true)
        && OpenTune::shouldRenderPlaybackBlock(Realtime::no, false);
}

// TimeGrid makeFromHandles: 总时长守恒、tauForward/tauInverse 锚点位精确、越界 clamp。
bool testTimeGridMakeFromHandlesDurationAndAnchors()
{
    std::vector<OpenTune::TimeHandle> handles{
        {1, 0.0, 0.0, OpenTune::HandleKind::ClipStart, OpenTune::Confidence::Default},
        {2, 0.5, 0.25, OpenTune::HandleKind::UserAdded, OpenTune::Confidence::Default},
        {3, 1.0, 1.0, OpenTune::HandleKind::ClipEnd, OpenTune::Confidence::Default}};

    const auto grid = OpenTune::TimeGridSnapshot::makeFromHandles(std::move(handles));
    if (!grid)
        return false;

    // 总时长守恒：output 总长 == source 总长（端点不变量）。
    if (!nearlyEqual(grid->totalDurationSeconds(), 1.0))
        return false;
    if (!nearlyEqual(grid->handles().back().output_seconds, grid->handles().back().source_seconds))
        return false;

    // 锚点位精确（非 epsilon 比较）：每个 handle 上正向/逆向映射都命中其 output/source。
    if (grid->tauForward(0.0) != 0.0 || grid->tauForward(0.5) != 0.25 || grid->tauForward(1.0) != 1.0)
        return false;
    if (grid->tauInverse(0.0) != 0.0 || grid->tauInverse(0.25) != 0.5 || grid->tauInverse(1.0) != 1.0)
        return false;

    // 越界 clamp 到两端锚点。
    if (grid->tauForward(-0.5) != 0.0 || grid->tauForward(2.0) != 1.0)
        return false;
    if (grid->tauInverse(-0.5) != 0.0 || grid->tauInverse(2.0) != 1.0)
        return false;

    // 段内插值往返一致（第二段中点 0.75s <-> 0.625s）。
    return nearlyEqual(grid->tauInverse(grid->tauForward(0.75)), 0.75);
}

// makeFromHandles 拒绝破坏总时长守恒的 handles（不做兜底/修正）。
bool testTimeGridMakeFromHandlesRejectsDurationViolation()
{
    std::vector<OpenTune::TimeHandle> handles{
        {1, 0.0, 0.0, OpenTune::HandleKind::ClipStart, OpenTune::Confidence::Default},
        {2, 1.0, 1.5, OpenTune::HandleKind::ClipEnd, OpenTune::Confidence::Default}};

    return OpenTune::TimeGridSnapshot::makeFromHandles(std::move(handles)) == nullptr;
}

bool testTimeGridSourceSpacingUsesAbsoluteSeconds()
{
    using OpenTune::TimeGridSnapshot;
    return !TimeGridSnapshot::hasMinimumSourceSpacing(0.0, 0.149999)
        && TimeGridSnapshot::hasMinimumSourceSpacing(0.0, 0.150000)
        && !TimeGridSnapshot::hasMinimumSourceSpacing(1.0, 1.149999)
        && TimeGridSnapshot::hasMinimumSourceSpacing(1.0, 1.150000);
}

bool testPlacementFadeUsesAbsoluteSeconds()
{
    const double duration = 1.0;
    const double fadeIn = 0.25;
    const double fadeOut = 0.25;

    return nearlyEqual(OpenTune::placementFadeGain(0.0, duration, fadeIn, fadeOut), 0.0)
        && nearlyEqual(OpenTune::placementFadeGain(0.125, duration, fadeIn, fadeOut), 0.5)
        && nearlyEqual(OpenTune::placementFadeGain(0.5, duration, fadeIn, fadeOut), 1.0)
        && nearlyEqual(OpenTune::placementFadeGain(0.875, duration, fadeIn, fadeOut), 0.5)
        && nearlyEqual(OpenTune::placementFadeGain(1.0, duration, fadeIn, fadeOut), 0.0);
}

// B7：旧 placementFadeGain 实现原样保留作参考实现，验证 placementHasFade 与早退
// 不改变任何输入（含 NaN/inf）的返回值。
float legacyPlacementFadeGain(double timeInPlacement, double placementDurationSeconds,
                              double fadeInSeconds, double fadeOutSeconds)
{
    timeInPlacement = std::clamp(timeInPlacement, 0.0, placementDurationSeconds);
    double gain = 1.0;
    if (fadeInSeconds > 0.0 && timeInPlacement < fadeInSeconds)
        gain *= timeInPlacement / fadeInSeconds;
    if (fadeOutSeconds > 0.0
        && timeInPlacement >= placementDurationSeconds - fadeOutSeconds)
        gain *= (placementDurationSeconds - timeInPlacement) / fadeOutSeconds;
    return static_cast<float>(gain);
}

bool testPlacementFadeInactiveReturnsUnity()
{
    const double fadeIns[] = {0.0, -1.0e-12, -1.0, 0.25,
                              std::numeric_limits<double>::quiet_NaN(),
                              std::numeric_limits<double>::infinity(),
                              -std::numeric_limits<double>::infinity()};
    const double fadeOuts[] = {0.0, -0.5, 0.25,
                               std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity(),
                               -std::numeric_limits<double>::infinity()};
    const double durations[] = {0.0, 1.0};
    const double times[] = {-1.0, -1.0e-12, 0.0, 1.0e-9, 0.5, 1.0, 1.0000001, 1.0e9};
    const double specialTimes[] = {
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity()};

    for (double fadeIn : fadeIns) {
        for (double fadeOut : fadeOuts) {
            const bool hasFade = fadeIn > 0.0 || fadeOut > 0.0;
            if (OpenTune::placementHasFade(fadeIn, fadeOut) != hasFade)
                return false;
            for (double duration : durations) {
                for (double t : times) {
                    if (OpenTune::placementFadeGain(t, duration, fadeIn, fadeOut)
                        != legacyPlacementFadeGain(t, duration, fadeIn, fadeOut))
                        return false;
                    if (!hasFade
                        && OpenTune::placementFadeGain(t, duration, fadeIn, fadeOut) != 1.0f)
                        return false;
                }
                for (double t : specialTimes) {
                    if (OpenTune::placementFadeGain(t, duration, fadeIn, fadeOut)
                        != legacyPlacementFadeGain(t, duration, fadeIn, fadeOut))
                        return false;
                    if (!hasFade
                        && OpenTune::placementFadeGain(t, duration, fadeIn, fadeOut) != 1.0f)
                        return false;
                }
            }
        }
    }
    return true;
}

// AutomationLane slice/merge 纯逻辑契约。容差 1e-3：fromSnapshot 归一化含 1e-4 简化阈值，
// 逐点 evalAt 对比不要求位精确。
bool laneEvalNear(const OpenTune::AutomationLane& lane, double t, float expected)
{
    return std::abs(lane.evalAt(t) - expected) <= 1.0e-3;
}

// slice：取父 lane [start, end] 并平移为 child local 秒，两端以父插值值锚定；
// 逐点 evalAt 与父一致；空 lane 与 end<=start 返回空。
bool testAutomationLaneSliceToLocalRange()
{
    const auto parent = OpenTune::AutomationLane::fromSnapshot(
        std::vector<OpenTune::AutomationPoint>{{0.0, 0.0f}, {1.0, 4.0f}, {2.0, 0.0f}});

    const auto sliced = OpenTune::AutomationLane::sliceToLocalRange(parent, 0.5, 1.5);

    // 端点锚定：{0, evalAt(0.5)=2}、内部点平移 {0.5, 4}、{1, evalAt(1.5)=2}。
    if (sliced.points().size() != 3)
        return false;
    if (!nearlyEqual(sliced.points().front().timeSeconds, 0.0)
        || !nearlyEqual(sliced.points().front().gainDb, 2.0f)
        || !nearlyEqual(sliced.points()[1].timeSeconds, 0.5)
        || !nearlyEqual(sliced.points()[1].gainDb, 4.0f)
        || !nearlyEqual(sliced.points().back().timeSeconds, 1.0)
        || !nearlyEqual(sliced.points().back().gainDb, 2.0f))
        return false;

    // 子区间 evalAt 与父区间一致（local t ↔ 父 t+0.5）。
    for (const double t : {0.0, 0.25, 0.5, 0.75, 1.0}) {
        if (!laneEvalNear(sliced, t, parent.evalAt(t + 0.5)))
            return false;
    }

    // 空 lane 与 end<=start 返回空（单位增益）。
    const OpenTune::AutomationLane emptyLane;
    if (!OpenTune::AutomationLane::sliceToLocalRange(emptyLane, 0.0, 1.0).empty())
        return false;
    return OpenTune::AutomationLane::sliceToLocalRange(parent, 1.0, 1.0).empty();
}

// merge：split→merge 往返逐点无损。
bool testAutomationLaneMergeContiguousRoundTrip()
{
    const auto parent = OpenTune::AutomationLane::fromSnapshot(
        std::vector<OpenTune::AutomationPoint>{
            {0.0, 0.0f}, {1.0, 3.0f}, {2.0, 1.0f}, {3.0, 0.0f}});
    const double b = 1.7;

    const auto merged = OpenTune::AutomationLane::mergeContiguous(
        OpenTune::AutomationLane::sliceToLocalRange(parent, 0.0, b),
        OpenTune::AutomationLane::sliceToLocalRange(parent, b, 3.0),
        b);

    for (const double t : {0.0, 0.4, 1.0, 1.7, 2.2, 2.9, 3.0}) {
        if (!laneEvalNear(merged, t, parent.evalAt(t)))
            return false;
    }
    return true;
}

// merge 接缝语义与空侧：空 trailing = 0 dB 单位增益；空 leading 时接缝锚定 trailing.evalAt(0)。
bool testAutomationLaneMergeSeamAndEmptySides()
{
    const auto parent = OpenTune::AutomationLane::fromSnapshot(
        std::vector<OpenTune::AutomationPoint>{
            {0.0, 0.0f}, {1.0, 3.0f}, {2.0, 1.0f}, {3.0, 0.0f}});
    const OpenTune::AutomationLane emptyLane;

    // 双空：单点 0 dB 被归一化为空 lane。
    if (!OpenTune::AutomationLane::mergeContiguous(emptyLane, emptyLane, 2.0).empty())
        return false;

    // 空 trailing：接缝之后为 0 dB（单位增益）。
    const auto leadingOnly = OpenTune::AutomationLane::mergeContiguous(parent, emptyLane, 2.0);
    if (!laneEvalNear(leadingOnly, 2.5, 0.0f))
        return false;

    // 空 leading：接缝处与之后均为 trailing.evalAt(0) = -6 dB。
    const auto trailing = OpenTune::AutomationLane::fromSnapshot(
        std::vector<OpenTune::AutomationPoint>{{0.5, -6.0f}});
    const auto trailingOnly = OpenTune::AutomationLane::mergeContiguous(emptyLane, trailing, 2.0);
    return laneEvalNear(trailingOnly, 2.0, -6.0f)
        && laneEvalNear(trailingOnly, 2.5, -6.0f)
        && laneEvalNear(trailingOnly, 3.0, -6.0f);
}

// ── StandaloneClipContent 快照复用（snapshotToken）──────────────────────
// 同一内容状态重复 snapshotContent 返回同一不可变对象；每个变更入口推进令牌
// 使缓存失效并反映新内容；幂等入口（状态未变）不失效。

bool snapshotReuseStablePointer(OpenTune::StandaloneClipContent& clip)
{
    const auto first = clip.snapshotContent();
    const auto second = clip.snapshotContent();
    return first.get() == second.get();
}

OpenTune::ContentState makePopulatedState()
{
    OpenTune::ContentState state;
    state.sourceWindow = OpenTune::SourceWindow{91, {}, 0.5, 2.25};
    state.audioBuffer = std::make_shared<juce::AudioBuffer<float>>(2, 48000);
    state.sampleRate = 48000.0;
    state.notes.push_back({});
    state.notes.front().startTime = 0.5;
    state.notes.front().endTime = 1.5;
    state.volumeEnvelope = OpenTune::AutomationLane::fromSnapshot(
        std::vector<OpenTune::AutomationPoint>{{0.0, -2.0f}, {2.0, -6.0f}});
    state.pitchShiftSettings = OpenTune::PitchShiftSettings{2, -30};
    state.analysis.detectedKey.root = OpenTune::Key::C;
    state.analysis.detectedKey.scale = OpenTune::Scale::Major;
    state.analysis.detectedKey.confidence = 0.8f;
    state.analysis.detectedKey.origin = OpenTune::Origin::Automatic;
    state.analysis.silentGaps.push_back({1000, 2000, -51.0f});
    state.analysis.pitchCurve = makeUsableOriginalF0Curve();
    state.analysis.originalF0State = OpenTune::OriginalF0State::Ready;
    state.timeGrid = OpenTune::TimeGridSnapshot::makeIdentity(2.25);
    return state;
}

bool testStandaloneSnapshotReuseSameState()
{
    OpenTune::StandaloneClipContent clip(42);
    clip.initializeContent(makePopulatedState());
    return snapshotReuseStablePointer(clip);
}

bool testStandaloneSnapshotInvalidatedPerMutationEntry()
{
    OpenTune::StandaloneClipContent clip(43);
    clip.initializeContent(makePopulatedState());
    if (!snapshotReuseStablePointer(clip))
        return false;

    bool ok = true;
    auto expectInvalidated = [&](auto&& mutate) {
        const auto before = clip.snapshotContent();
        mutate();
        const auto after = clip.snapshotContent();
        if (before.get() == after.get())
            ok = false;
        return after;
    };

    auto snap = expectInvalidated([&] {
        clip.applyTimeGrid(OpenTune::TimeGridSnapshot::makeIdentity(3.0));
    });
    if (!snap->timeGrid || !nearlyEqual(snap->timeGrid->totalDurationSeconds(), 3.0))
        ok = false;

    snap = expectInvalidated([&] {
        clip.applyVolumeEnvelope(OpenTune::AutomationLane::fromSnapshot(
            std::vector<OpenTune::AutomationPoint>{{0.0, -1.0f}, {3.0, -4.0f}}));
    });
    if (!nearlyEqual(snap->volumeEnvelope.evalAt(0.0), -1.0))
        ok = false;

    snap = expectInvalidated([&] {
        clip.applyPitchCurve(makeUsableOriginalF0Curve());
    });
    if (snap->pitchCurve == nullptr || snap->pitchCurve->getOriginalF0().empty())
        ok = false;

    snap = expectInvalidated([&] {
        clip.applyOriginalF0(makeUsableOriginalF0Curve());
    });
    if (snap->originalF0State != OpenTune::OriginalF0State::Ready)
        ok = false;

    snap = expectInvalidated([&] {
        OpenTune::DetectedKey key;
        key.root = OpenTune::Key::G;
        key.scale = OpenTune::Scale::Minor;
        key.confidence = 0.6f;
        key.origin = OpenTune::Origin::Automatic;
        clip.applyDetectedKey(key);
    });
    if (snap->detectedKey.root != OpenTune::Key::G)
        ok = false;

    expectInvalidated([&] {
        clip.applyReferenceFeatures(OpenTune::ReferenceFeatureSet{});
    });

    snap = expectInvalidated([&] {
        clip.applyOriginalF0FailureReason("inference failed");
    });
    if (snap->originalF0FailureReason != "inference failed")
        ok = false;

    snap = expectInvalidated([&] {
        clip.applyAudioBuffer(std::make_shared<juce::AudioBuffer<float>>(2, 960), 48000.0);
    });
    if (snap->audioBuffer == nullptr || snap->audioBuffer->getNumSamples() != 960)
        ok = false;

    snap = expectInvalidated([&] {
        clip.applyPitchShiftSettings(OpenTune::PitchShiftSettings{5, 40});
    });
    if (snap->pitchShiftSettings.semitone != 5 || snap->pitchShiftSettings.cents != 40)
        ok = false;

    snap = expectInvalidated([&] {
        clip.applySilentGaps({{10, 20, -60.0f}}, true);
    });
    if (snap->silentGaps.size() != 1 || snap->silentGaps.front().startSample != 10)
        ok = false;

    snap = expectInvalidated([&] {
        clip.applyImportedSource(OpenTune::SourceWindow{77, {}, 1.0, 2.0},
                                 OpenTune::NativePcmSource{}, 480);
    });
    if (snap->sourceWindow.sourceId != 77 || snap->firstCanonicalSample != 480)
        ok = false;

    snap = expectInvalidated([&] {
        clip.applyNotes(std::vector<OpenTune::Note>{{}}, false);
    });
    if (snap->noteTopologyInitialized)
        ok = false;

    snap = expectInvalidated([&] {
        clip.retireContent(clip.contentKey());
    });
    if (snap->notesRevision != 0)
        ok = false;
    snap = expectInvalidated([&] {
        clip.reviveContent(clip.contentKey());
    });
    if (snap->notes.size() != 1 || snap->sourceWindow.sourceId != 77)
        ok = false;

    return ok;
}

bool testStandaloneSnapshotIdempotentOriginalF0State()
{
    OpenTune::StandaloneClipContent clip(44);
    clip.initializeContent(makePopulatedState());
    if (!snapshotReuseStablePointer(clip))
        return false;

    // 状态未变（Ready → Ready，无失败原因需清理）：不失效，同一对象。
    const auto before = clip.snapshotContent();
    clip.applyOriginalF0State(OpenTune::OriginalF0State::Ready);
    const auto afterSame = clip.snapshotContent();
    if (before.get() != afterSame.get())
        return false;

    // 状态变更：失效。
    clip.applyOriginalF0State(OpenTune::OriginalF0State::NotRequested);
    const auto afterChanged = clip.snapshotContent();
    if (afterChanged.get() == before.get()
        || afterChanged->originalF0State != OpenTune::OriginalF0State::NotRequested)
        return false;

    // 同状态但失败原因被清理：失效并反映清理结果；此前快照保留旧原因。
    clip.applyOriginalF0FailureReason("stale");
    const auto withStaleReason = clip.snapshotContent();
    clip.applyOriginalF0State(OpenTune::OriginalF0State::NotRequested);
    const auto afterReasonCleared = clip.snapshotContent();
    return withStaleReason->originalF0FailureReason == "stale"
        && afterReasonCleared.get() != withStaleReason.get()
        && afterReasonCleared->originalF0FailureReason.empty();
}

bool testStandaloneSnapshotMatchesDirectProjection()
{
    OpenTune::StandaloneClipContent clip(45);
    clip.initializeContent(makePopulatedState());
    clip.applyNotes(std::vector<OpenTune::Note>{{}}, false);
    clip.applyOriginalF0State(OpenTune::OriginalF0State::Ready);
    clip.applyOriginalF0FailureReason("earlier");
    clip.applyAudioBuffer(std::make_shared<juce::AudioBuffer<float>>(1, 512), 44100.0);

    const auto cached = clip.snapshotContent();
    const auto direct = OpenTune::makeContentSnapshot(clip.content());

    return cached->sourceWindow.sourceId == direct.sourceWindow.sourceId
        && cached->audioBuffer == direct.audioBuffer
        && nearlyEqual(cached->audioSampleRate, direct.audioSampleRate)
        && cached->audioRevision == direct.audioRevision
        && cached->notesRevision == direct.notesRevision
        && cached->noteTopologyInitialized == direct.noteTopologyInitialized
        && cached->pitchRevision == direct.pitchRevision
        && cached->timeGridRevision == direct.timeGridRevision
        && cached->contentRevision == direct.contentRevision
        && cached->firstCanonicalSample == direct.firstCanonicalSample
        && cached->notes.size() == direct.notes.size()
        && nearlyEqual(cached->notes.front().startTime, direct.notes.front().startTime)
        && cached->pitchCurve == direct.pitchCurve
        && cached->timeGrid == direct.timeGrid
        && nearlyEqual(cached->volumeEnvelope.evalAt(1.0), direct.volumeEnvelope.evalAt(1.0))
        && cached->pitchShiftSettings.semitone == direct.pitchShiftSettings.semitone
        && cached->pitchShiftSettings.cents == direct.pitchShiftSettings.cents
        && cached->originalF0State == direct.originalF0State
        && cached->originalF0FailureReason == direct.originalF0FailureReason
        && cached->detectedKey.root == direct.detectedKey.root
        && cached->silentGaps.size() == direct.silentGaps.size();
}

bool testStandaloneCommitDoesNotRetainCallerHandle()
{
    // 发布边界转交独立对象：直接比较指针验证 owner 内容与调用方句柄分属
    // 两个 PitchCurve 对象；提交后再写保留句柄，调用方对象发布新快照而
    // owner 快照不变（不依赖外层缓存失效行为）。
    OpenTune::StandaloneClipContent clip(50);
    clip.initializeContent(makePopulatedState());
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(128);
    curve->setSampleRate(16000.0);
    curve->setOriginalF0(std::vector<float>(96, 220.0f));
    clip.applyOriginalF0(curve);

    const auto* ownerCurve = clip.content().analysis.pitchCurve.get();
    if (ownerCurve == nullptr || ownerCurve == curve.get())
        return false;

    const auto committed = clip.snapshotContent();
    if (clip.content().analysis.pitchCurve->getSnapshot() != committed->pitchCurve)
        return false;

    curve->replaceOriginalAnalysis(std::vector<float>(96, 880.0f), {},
                                   curve->getHopSize(), curve->getSampleRate());
    return clip.content().analysis.pitchCurve->getSnapshot() == committed->pitchCurve
        && curve->getSnapshot()->getOriginalF0().size() == 96
        && curve->getSnapshot()->getOriginalF0().front() == 880.0f
        && committed->pitchCurve->getOriginalF0().front() == 220.0f;
}

bool testStandaloneColdSnapshotConcurrentReaders()
{
    // 冷快照发布在同一 clip 的互斥边界内串行化：两个并发冷读者
    // 取得同一份已发布快照对象。
    OpenTune::StandaloneClipContent clip(51);
    clip.initializeContent(makePopulatedState());
    std::shared_ptr<const OpenTune::EditableContentSnapshot> readerA;
    std::shared_ptr<const OpenTune::EditableContentSnapshot> readerB;
    std::thread threadA([&] { readerA = clip.snapshotContent(); });
    std::thread threadB([&] { readerB = clip.snapshotContent(); });
    threadA.join();
    threadB.join();
    return readerA != nullptr && readerA.get() == readerB.get();
}

// 帧参数烘焙是纯曲线提交：提交入口不得收到音符，音符秒区 N 为空，
// 音符域由提交核心原样保留。
class RecordingBakeCommands final : public OpenTune::TestSupport::ContentEditCommandsStub
{
public:
    OpenTune::ContentCommitSnapshot published;
    int commitCount = 0;
    std::vector<OpenTune::Note> notesSeen;
    std::vector<OpenTune::NoteRangeSeconds> noteRangesSeen;
    std::vector<OpenTune::F0FrameRange> writesSeen;
    std::vector<OpenTune::PitchCorrectionSegment> segmentsSeen;

    OpenTune::ContentEditCommitResult commitNotesAndSegmentsUndoableInRanges(
        OpenTune::ContentKey, std::vector<OpenTune::Note> notes,
        std::vector<OpenTune::PitchCorrectionSegment> segments,
        const std::vector<OpenTune::F0FrameRange>& writes,
        std::vector<OpenTune::NoteRangeSeconds> noteRanges,
        const juce::String&) override
    {
        ++commitCount;
        notesSeen = std::move(notes);
        noteRangesSeen = std::move(noteRanges);
        writesSeen = writes;
        segmentsSeen = std::move(segments);
        return {published, nullptr};
    }
};

bool testSegmentParameterEditKeepsNoteDomain()
{
    auto curve = makeUsableOriginalF0Curve();
    OpenTune::PitchCorrectionSegment segment(
        0, 3, {300.0f, 301.0f, 302.0f}, OpenTune::PitchCorrectionSegment::Source::HandDraw);
    curve->replaceCorrectionSegments({segment});

    OpenTune::Note early;
    early.startTime = 0.010;
    early.endTime = 0.020;
    OpenTune::Note late;
    late.startTime = 0.030;
    late.endTime = 0.040;
    // 故意逆序存储：纯曲线提交不得重排音符表。
    OpenTune::EditableContentSnapshot presented;
    presented.pitchCurve = curve->getSnapshot();
    presented.notes = {late, early};

    auto published = std::make_shared<const OpenTune::EditableContentSnapshot>(presented);
    RecordingBakeCommands commands;
    commands.published = published;
    const OpenTune::NoteIndex presentedNotesIndex =
        OpenTune::NoteIndex::build(presented.notes);
    const auto result = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
        &commands, OpenTune::ContentKey{OpenTune::DomainKind::StandaloneClip, 91, 0},
        presented.pitchCurve, presented.notes, presentedNotesIndex, {{0, 3}},
        OpenTune::AudioEditingScheme::ParameterId::VibratoDepth, 25.0f, 1.0f, "Edit segment");

    return result.status == OpenTune::ContentFrameParameterBakeResult::Status::Committed
        && commands.commitCount == 1
        && commands.notesSeen.empty()
        && commands.noteRangesSeen.empty()
        && commands.writesSeen.size() == 1
        && commands.writesSeen[0].startFrame == 0
        && commands.writesSeen[0].endFrameExclusive == 3
        && commands.segmentsSeen.size() == 1
        && !commands.segmentsSeen[0].parameterSnapshot.parametersAuthored
        && commands.segmentsSeen[0].parameterSnapshot.vibratoDepth == 25.0f
        && published->notes.size() == 2
        && published->notesRevision == presented.notesRevision
        && published->noteTopologyInitialized == presented.noteTopologyInitialized;
}

// 没有修正段载体就没有参数目标：不得凭空生成 F0 段。
bool testSegmentParameterEditWithoutCarrierDoesNotWrite()
{
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(256);
    curve->setSampleRate(16000.0);
    curve->setOriginalF0(std::vector<float>(100, 440.0f));

    OpenTune::EditableContentSnapshot presented;
    presented.pitchCurve = curve->getSnapshot();
    presented.notes.clear();

    auto published = std::make_shared<const OpenTune::EditableContentSnapshot>(presented);
    RecordingBakeCommands commands;
    commands.published = published;
    const OpenTune::NoteIndex presentedNotesIndex =
        OpenTune::NoteIndex::build(presented.notes);
    const auto result = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
        &commands, OpenTune::ContentKey{OpenTune::DomainKind::StandaloneClip, 91, 0},
        presented.pitchCurve, presented.notes, presentedNotesIndex, {{0, 100}},
        OpenTune::AudioEditingScheme::ParameterId::VibratoDepth, 50.0f, 1.0f, "Edit segment");

    return result.status == OpenTune::ContentFrameParameterBakeResult::Status::NoCorrection
        && commands.commitCount == 0;
}

bool testAutoTuneWithoutNotesDoesNotWriteCurve()
{
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(256);
    curve->setSampleRate(16000.0);
    curve->setOriginalF0(std::vector<float>(100, 440.0f));

    OpenTune::EditableContentSnapshot snapshot;
    snapshot.pitchCurve = curve->getSnapshot();
    OpenTune::NoteGeneratorParams params;
    params.policy.minDurationMs = 1000.0f;
    const auto plan = OpenTune::ContentEditCommands::planAutoTuneRanges(
        snapshot, {{0, 10}}, params, std::nullopt);
    return !plan.has_value();
}

bool testAutoTunePreservesManualSegment()
{
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setSampleRate(16000.0);
    curve->setHopSize(256);
    curve->setOriginalF0(std::vector<float>(100, 200.0f));
    OpenTune::PitchCorrectionSegment manual(
        0, 100, std::vector<float>(100, 300.0f), OpenTune::PitchCorrectionSegment::Source::HandDraw);
    curve->replaceCorrectionSegments({manual});

    OpenTune::EditableContentSnapshot snapshot;
    snapshot.pitchCurve = curve->getSnapshot();
    const auto plan = OpenTune::ContentEditCommands::planAutoTuneRanges(
        snapshot, {{40, 60}}, OpenTune::NoteGeneratorParams{}, std::nullopt);
    if (!plan)
        return false;
    const auto manualIt = std::find_if(
        plan->segments.begin(), plan->segments.end(),
        [](const OpenTune::PitchCorrectionSegment& segment) {
            return segment.source == OpenTune::PitchCorrectionSegment::Source::HandDraw;
        });
    return manualIt != plan->segments.end()
        && manualIt->startFrame == 0
        && manualIt->endFrame == 100
        && std::any_of(plan->writes.begin(), plan->writes.end(),
                       [](const OpenTune::F0FrameRange& write) {
                           return write.startFrame == 0 && write.endFrameExclusive == 100;
                       });
}

bool testSegmentParameterEditWritesWholeSegment()
{
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setSampleRate(16000.0);
    curve->setHopSize(256);
    curve->setOriginalF0(std::vector<float>(30, 200.0f));
    OpenTune::PitchCorrectionSegment manual(
        0, 10, std::vector<float>(10, 300.0f), OpenTune::PitchCorrectionSegment::Source::HandDraw);
    manual.parameterSnapshot.retuneSpeed = 0.15f;
    curve->replaceCorrectionSegments({manual});

    OpenTune::EditableContentSnapshot presented;
    presented.pitchCurve = curve->getSnapshot();
    const OpenTune::NoteIndex presentedNotesIndex = OpenTune::NoteIndex::build(presented.notes);
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 91, 0};
    using Parameter = OpenTune::AudioEditingScheme::ParameterId;
    using Status = OpenTune::ContentFrameParameterBakeResult::Status;
    const std::pair<Parameter, float> noChanges[] = {
        {Parameter::RetuneSpeed, 1.0f},
        {Parameter::VibratoDepth, manual.parameterSnapshot.vibratoDepth},
        {Parameter::VibratoRate, manual.parameterSnapshot.vibratoRate},
    };
    for (const auto& [parameter, value] : noChanges) {
        RecordingBakeCommands ignored;
        const auto edit = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
            &ignored, key, presented.pitchCurve, presented.notes, presentedNotesIndex, {{2, 3}},
            parameter, value, 1.0f, "Edit manual segment");
        if (edit.status != Status::NoChange || !ignored.writesSeen.empty() || !ignored.segmentsSeen.empty()
            || presented.pitchCurve->getCorrectionSegments().front().parameterSnapshot.parametersAuthored)
            return false;
    }

    RecordingBakeCommands commands;
    commands.published = std::make_shared<const OpenTune::EditableContentSnapshot>(presented);
    const auto result = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
        &commands, key, presented.pitchCurve, presented.notes, presentedNotesIndex, {{2, 3}},
        Parameter::VibratoDepth, 25.0f, 1.0f, "Edit segment");

    if (!(result.status == Status::Committed
          && commands.writesSeen.size() == 1
          && commands.writesSeen[0].startFrame == 0
          && commands.writesSeen[0].endFrameExclusive == 10
          && commands.segmentsSeen.size() == 1
          && commands.segmentsSeen[0].startFrame == 0
          && commands.segmentsSeen[0].endFrame == 10
          && !commands.segmentsSeen[0].parameterSnapshot.parametersAuthored
          && commands.segmentsSeen[0].parameterSnapshot.vibratoDepth == 25.0f))
        return false;

    OpenTune::PitchCorrectionSegment legacyManual = manual;
    legacyManual.parameterSnapshot.parametersAuthored = true;
    curve->replaceCorrectionSegments({legacyManual});
    presented.pitchCurve = curve->getSnapshot();
    for (const auto& [parameter, value] : noChanges) {
        RecordingBakeCommands ignored;
        const auto edit = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
            &ignored, key, presented.pitchCurve, presented.notes, presentedNotesIndex, {{2, 3}},
            parameter, value, 1.0f, "Edit legacy manual segment");
        if (edit.status != Status::NoChange || !ignored.writesSeen.empty() || !ignored.segmentsSeen.empty())
            return false;
    }

    RecordingBakeCommands legacyCommands;
    legacyCommands.published = std::make_shared<const OpenTune::EditableContentSnapshot>(presented);
    const auto legacyEdit = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
        &legacyCommands, key, presented.pitchCurve, presented.notes, presentedNotesIndex, {{2, 3}},
        Parameter::VibratoDepth, 25.0f, 1.0f, "Edit legacy manual segment");
    if (legacyEdit.status != Status::Committed
        || legacyCommands.segmentsSeen.size() != 1
        || legacyCommands.segmentsSeen[0].parameterSnapshot.parametersAuthored
        || legacyCommands.segmentsSeen[0].parameterSnapshot.vibratoDepth != 25.0f)
        return false;

    OpenTune::PitchCorrectionSegment noneSegment(
        0, 10, std::vector<float>(10, 300.0f), OpenTune::PitchCorrectionSegment::Source::None);
    curve->replaceCorrectionSegments({noneSegment});
    presented.pitchCurve = curve->getSnapshot();
    RecordingBakeCommands noneCommands;
    const auto noneEdit = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
        &noneCommands, key, presented.pitchCurve, presented.notes, presentedNotesIndex, {{2, 3}},
        Parameter::VibratoDepth, 25.0f, 1.0f, "Edit none segment");
    return noneEdit.status == Status::NoChange
        && noneCommands.writesSeen.empty()
        && noneCommands.segmentsSeen.empty();
}

// NoteBased 段连续参数编辑：该段 parameterSnapshot 是本段权威参数集，
// 第二次编辑不得用音符存储值抹掉第一次的结果。
bool testNoteBasedSegmentParameterEditsCompose()
{
    const OpenTune::F0Timeline timeline(10, 1000.0, 200);
    OpenTune::Note note;
    note.startTime = timeline.timeAtFrame(20);
    note.endTime = timeline.timeAtFrame(100);
    note.pitch = 220.0f;
    note.originalPitch = 220.0f;
    note.vibratoDepth = 0.0f;
    note.vibratoRate = 5.0f;
    const std::vector<OpenTune::Note> notes{note};
    const OpenTune::NoteIndex notesIndex = OpenTune::NoteIndex::build(notes);

    auto makeCurve = []() {
        auto curve = std::make_shared<OpenTune::PitchCurve>();
        curve->setHopSize(10);
        curve->setSampleRate(1000.0);
        curve->setOriginalF0(std::vector<float>(200, 220.0f));
        return curve;
    };

    auto displayedCurve = makeCurve();
    OpenTune::PitchCorrectionSegment initial(
        20, 100, std::vector<float>(80, 220.0f),
        OpenTune::PitchCorrectionSegment::Source::NoteBased);
    initial.parameterSnapshot.retuneSpeed = 0.15f;
    initial.parameterSnapshot.vibratoDepth = 0.0f;
    initial.parameterSnapshot.vibratoRate = 5.0f;
    displayedCurve->replaceCorrectionSegments({initial});

    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 91, 2};

    RecordingBakeCommands commands1;
    commands1.published = std::make_shared<const OpenTune::EditableContentSnapshot>();
    const auto first = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
        &commands1, key, displayedCurve->getSnapshot(), notes, notesIndex, {{20, 100}},
        OpenTune::AudioEditingScheme::ParameterId::VibratoDepth, 50.0f, 1.0f, "Edit depth");
    if (!(first.status == OpenTune::ContentFrameParameterBakeResult::Status::Committed
          && commands1.segmentsSeen.size() == 1
          && commands1.segmentsSeen[0].parameterSnapshot.parametersAuthored
          && commands1.segmentsSeen[0].parameterSnapshot.vibratoDepth == 50.0f))
        return false;

    using Parameter = OpenTune::AudioEditingScheme::ParameterId;
    using Status = OpenTune::ContentFrameParameterBakeResult::Status;
    auto unchangedValueCurve = makeCurve();
    auto fullRetune = initial;
    fullRetune.parameterSnapshot.retuneSpeed = 1.0f;
    unchangedValueCurve->replaceCorrectionSegments({fullRetune});
    const auto unauthored = unchangedValueCurve->getSnapshot();

    RecordingBakeCommands split;
    const auto ignored = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
        &split, key, unauthored, notes, notesIndex, {{20, 100}}, Parameter::NoteSplit, 50.0f, 1.0f, "Set note split");
    if (ignored.status != Status::NoCorrection || !split.writesSeen.empty() || !split.segmentsSeen.empty()
        || unauthored->getCorrectionSegments().front().parameterSnapshot.parametersAuthored)
        return false;

    // Each knob grants the entire parameter set once, even at its current value.
    const auto& expected = fullRetune.parameterSnapshot;
    const std::pair<Parameter, float> cases[] = {
        {Parameter::RetuneSpeed, expected.retuneSpeed},
        {Parameter::VibratoDepth, expected.vibratoDepth},
        {Parameter::VibratoRate, expected.vibratoRate},
    };
    for (const auto& [parameter, value] : cases) {
        RecordingBakeCommands sameValue;
        sameValue.published = commands1.published;
        const auto grant = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
            &sameValue, key, unauthored, notes, notesIndex, {{20, 100}}, parameter, value, 1.0f, "Set parameter");
        if (grant.status != Status::Committed || sameValue.segmentsSeen.size() != 1)
            return false;
        const auto& granted = sameValue.segmentsSeen.front().parameterSnapshot;
        if (!granted.parametersAuthored || granted.retuneSpeed != expected.retuneSpeed
            || granted.vibratoDepth != expected.vibratoDepth || granted.vibratoRate != expected.vibratoRate)
            return false;

        unchangedValueCurve->replaceCorrectionSegments(sameValue.segmentsSeen);
        RecordingBakeCommands repeated;
        const auto repeat = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
            &repeated, key, unchangedValueCurve->getSnapshot(), notes, notesIndex, {{20, 100}},
            parameter, value, 1.0f, "Set parameter");
        if (repeat.status != Status::NoChange || !repeated.writesSeen.empty())
            return false;
    }

    // 第二次编辑的展示曲线 = 第一次提交后的曲线（段快照 depth=50 生效）。
    auto curveAfterFirst = makeCurve();
    curveAfterFirst->replaceCorrectionSegments({commands1.segmentsSeen[0]});

    RecordingBakeCommands commands2;
    commands2.published = std::make_shared<const OpenTune::EditableContentSnapshot>();
    const auto second = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
        &commands2, key, curveAfterFirst->getSnapshot(), notes, notesIndex, {{20, 100}},
        OpenTune::AudioEditingScheme::ParameterId::VibratoRate, 6.0f, 1.0f, "Edit rate");
    if (!(second.status == OpenTune::ContentFrameParameterBakeResult::Status::Committed
          && commands2.segmentsSeen.size() == 1
          && commands2.segmentsSeen[0].parameterSnapshot.vibratoDepth == 50.0f
          && commands2.segmentsSeen[0].parameterSnapshot.vibratoRate == 6.0f))
        return false;

    float max = -1.0e30f;
    float min = 1.0e30f;
    for (const float value : commands2.segmentsSeen[0].f0Data) {
        if (value <= 0.0f)
            continue;
        max = std::max(max, value);
        min = std::min(min, value);
    }
    return max - min > 0.0f;
}

// 跨音区间 rate 编辑：按音符切分后每个提交片只属于一个音符，rate 统一变 6，
// 各音符自己的 depth 不得被别的音符的快照回灌抹平（B 的 70 必须保留）。
bool testCrossNoteSegmentRateEditPreservesPerNoteDepth()
{
    const OpenTune::F0Timeline timeline(10, 1000.0, 200);
    OpenTune::Note noteA;
    noteA.startTime = timeline.timeAtFrame(20);
    noteA.endTime = timeline.timeAtFrame(60);
    noteA.pitch = 220.0f;
    noteA.originalPitch = 220.0f;
    noteA.vibratoDepth = 0.0f;
    noteA.vibratoRate = 5.0f;
    OpenTune::Note noteB;
    noteB.startTime = timeline.timeAtFrame(60);
    noteB.endTime = timeline.timeAtFrame(100);
    noteB.pitch = 220.0f;
    noteB.originalPitch = 220.0f;
    noteB.vibratoDepth = 70.0f;
    noteB.vibratoRate = 5.0f;
    const std::vector<OpenTune::Note> notes{noteA, noteB};
    const OpenTune::NoteIndex notesIndex = OpenTune::NoteIndex::build(notes);

    // 展示曲线 = 一次 NoteBased 重算的产物：按归属切出的每片单音符段。
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(10);
    curve->setSampleRate(1000.0);
    curve->setOriginalF0(std::vector<float>(200, 220.0f));
    OpenTune::NoteCorrectionParams planParams;
    planParams.followGlobalRetuneSpeed = 0.15f;
    curve->applyCorrectionToRange(notes, {0, 1}, 20, 100, planParams);
    const auto displayed = curve->getSnapshot();
    const auto displayedA = std::find_if(
        displayed->getCorrectionSegments().begin(), displayed->getCorrectionSegments().end(),
        [](const OpenTune::PitchCorrectionSegment& segment) {
            return segment.startFrame == 20 && segment.endFrame == 60;
        });
    const auto displayedB = std::find_if(
        displayed->getCorrectionSegments().begin(), displayed->getCorrectionSegments().end(),
        [](const OpenTune::PitchCorrectionSegment& segment) {
            return segment.startFrame == 60 && segment.endFrame == 100;
        });
    if (displayedA == displayed->getCorrectionSegments().end()
        || displayedB == displayed->getCorrectionSegments().end())
        return false;

    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 91, 3};
    RecordingBakeCommands commands;
    commands.published = std::make_shared<const OpenTune::EditableContentSnapshot>();
    const auto result = OpenTune::ContentEditCommands::commitSegmentParameterEdit(
        &commands, key, displayed, notes, notesIndex, {{20, 100}},
        OpenTune::AudioEditingScheme::ParameterId::VibratoRate, 6.0f, 1.0f, "Edit rate");
    if (result.status != OpenTune::ContentFrameParameterBakeResult::Status::Committed
        || commands.segmentsSeen.size() != 2)
        return false;

    const OpenTune::PitchCorrectionSegment* pieceA = nullptr;
    const OpenTune::PitchCorrectionSegment* pieceB = nullptr;
    for (const auto& segment : commands.segmentsSeen) {
        if (segment.startFrame == 20 && segment.endFrame == 60)
            pieceA = &segment;
        if (segment.startFrame == 60 && segment.endFrame == 100)
            pieceB = &segment;
    }
    if (pieceA == nullptr || pieceB == nullptr)
        return false;
    if (pieceA->parameterSnapshot.vibratoRate != 6.0f
        || pieceA->parameterSnapshot.vibratoDepth != 0.0f)
        return false;
    if (pieceB->parameterSnapshot.vibratoRate != 6.0f
        || pieceB->parameterSnapshot.vibratoDepth != 70.0f)
        return false;

    auto spread = [](const OpenTune::PitchCorrectionSegment& segment) {
        float max = -1.0e30f;
        float min = 1.0e30f;
        for (const float value : segment.f0Data) {
            if (value <= 0.0f)
                continue;
            max = std::max(max, value);
            min = std::min(min, value);
        }
        return max > 0.0f && min > 0.0f ? max - min : 0.0f;
    };
    return spread(*pieceA) == 0.0f && spread(*pieceB) > 0.0f;
}

OpenTune::EditableContentSnapshot makeMixedSegmentSelection(const OpenTune::PitchCorrectionSegment& second)
{
    using namespace OpenTune;
    PitchCurve curve;
    curve.setHopSize(10);
    curve.setSampleRate(1000.0);
    curve.setOriginalF0(std::vector<float>(100, 220.0f));
    PitchCorrectionSegment first(
        20, 40, std::vector<float>(20, 220.0f), PitchCorrectionSegment::Source::NoteBased);
    first.parameterSnapshot.parametersAuthored = true;
    first.parameterSnapshot.retuneSpeed = 0.15f;
    first.parameterSnapshot.vibratoDepth = 0.0f;
    curve.replaceCorrectionSegments({first, second});

    Note note;
    note.startTime = 0.20;
    note.endTime = 0.60;
    note.pitch = note.originalPitch = 220.0f;
    EditableContentSnapshot presented;
    presented.pitchCurve = curve.getSnapshot();
    presented.notes = {note};
    return presented;
}

bool testSegmentParameterEditExcludesUnchangedNoteBasedSegment()
{
    using namespace OpenTune;
    PitchCorrectionSegment unchanged(
        40, 60, std::vector<float>(20, 220.0f), PitchCorrectionSegment::Source::NoteBased);
    unchanged.parameterSnapshot.parametersAuthored = true;
    unchanged.parameterSnapshot.vibratoDepth = 70.0f;
    const auto presented = makeMixedSegmentSelection(unchanged);
    const OpenTune::NoteIndex presentedNotesIndex = OpenTune::NoteIndex::build(presented.notes);
    RecordingBakeCommands commands;
    commands.published = std::make_shared<const EditableContentSnapshot>(presented);
    const auto result = ContentEditCommands::commitSegmentParameterEdit(
        &commands, ContentKey{DomainKind::StandaloneClip, 91, 0},
        presented.pitchCurve, presented.notes, presentedNotesIndex, {{20, 60}},
        AudioEditingScheme::ParameterId::VibratoDepth, 70.0f, 1.0f, "Edit depth");

    return result.status == ContentFrameParameterBakeResult::Status::Committed
        && commands.commitCount == 1
        && commands.writesSeen.size() == 1
        && commands.writesSeen[0].startFrame == 20
        && commands.writesSeen[0].endFrameExclusive == 40
        && commands.segmentsSeen.size() == 1
        && commands.segmentsSeen[0].source == PitchCorrectionSegment::Source::NoteBased
        && commands.segmentsSeen[0].startFrame == 20
        && commands.segmentsSeen[0].endFrame == 40
        && commands.segmentsSeen[0].parameterSnapshot.vibratoDepth == 70.0f;
}

bool testRetuneSpeedEditExcludesManualSegment()
{
    using namespace OpenTune;
    PitchCorrectionSegment manual(
        80, 90, std::vector<float>(10, 300.0f), PitchCorrectionSegment::Source::HandDraw);
    const auto presented = makeMixedSegmentSelection(manual);
    const NoteIndex presentedNotesIndex = NoteIndex::build(presented.notes);
    RecordingBakeCommands commands;
    commands.published = std::make_shared<const EditableContentSnapshot>(presented);
    const auto result = ContentEditCommands::commitSegmentParameterEdit(
        &commands, ContentKey{DomainKind::StandaloneClip, 91, 0},
        presented.pitchCurve, presented.notes, presentedNotesIndex, {{25, 90}},
        AudioEditingScheme::ParameterId::RetuneSpeed, 0.75f, 1.0f, "Edit retune speed");

    return result.status == ContentFrameParameterBakeResult::Status::Committed
        && commands.commitCount == 1
        && commands.writesSeen.size() == 1
        && commands.writesSeen[0].startFrame == 20
        && commands.writesSeen[0].endFrameExclusive == 40
        && commands.segmentsSeen.size() == 1
        && commands.segmentsSeen[0].source == PitchCorrectionSegment::Source::NoteBased
        && commands.segmentsSeen[0].startFrame == 20
        && commands.segmentsSeen[0].endFrame == 40
        && commands.segmentsSeen[0].parameterSnapshot.retuneSpeed == 0.75f;
}

OpenTune::ContentFrameParameterBakeResult editVibratoDepth(
    RecordingBakeCommands& commands, const OpenTune::EditableContentSnapshot& presented,
    OpenTune::F0FrameRange selection)
{
    using namespace OpenTune;
    commands.published = std::make_shared<const EditableContentSnapshot>(presented);
    const NoteIndex notesIndex = NoteIndex::build(presented.notes);
    return ContentEditCommands::commitSegmentParameterEdit(
        &commands, ContentKey{DomainKind::StandaloneClip, 91, 0},
        presented.pitchCurve, presented.notes, notesIndex, {selection},
        AudioEditingScheme::ParameterId::VibratoDepth, 70.0f, 1.0f, "Edit depth");
}

bool testNoteBasedDepthEditWithoutNotesDoesNotWrite()
{
    using namespace OpenTune;
    PitchCurve curve;
    curve.setHopSize(10);
    curve.setSampleRate(1000.0);
    curve.setOriginalF0(std::vector<float>(100, 220.0f));
    PitchCorrectionSegment segment(
        20, 40, std::vector<float>(20, 220.0f), PitchCorrectionSegment::Source::NoteBased);
    curve.replaceCorrectionSegments({segment});
    EditableContentSnapshot presented;
    presented.pitchCurve = curve.getSnapshot();

    RecordingBakeCommands commands;
    const auto result = editVibratoDepth(commands, presented, {20, 40});
    return result.status == ContentFrameParameterBakeResult::Status::NoChange
        && commands.commitCount == 0
        && commands.writesSeen.empty()
        && commands.segmentsSeen.empty();
}

OpenTune::EditableContentSnapshot makeNoteWithCorrectionContext()
{
    using namespace OpenTune;
    PitchCurve curve;
    curve.setHopSize(10);
    curve.setSampleRate(1000.0);
    curve.setOriginalF0(std::vector<float>(100, 220.0f));
    Note note;
    note.startTime = 0.20;
    note.endTime = 0.60;
    note.pitch = note.originalPitch = 220.0f;
    EditableContentSnapshot presented;
    presented.notes = {note};
    curve.applyCorrectionToRange(presented.notes, {0}, 20, 60, NoteCorrectionParams{});
    presented.pitchCurve = curve.getSnapshot();
    return presented;
}

bool testNoteBasedDepthEditWithoutOwnerDoesNotWrite()
{
    using namespace OpenTune;
    const auto presented = makeNoteWithCorrectionContext();
    const auto& segments = presented.pitchCurve->getCorrectionSegments();
    if (std::none_of(segments.begin(), segments.end(), [](const PitchCorrectionSegment& segment) {
            return segment.source == PitchCorrectionSegment::Source::NoteBased
                && segment.startFrame == 4 && segment.endFrame == 20;
        }))
        return false;

    RecordingBakeCommands commands;
    const auto result = editVibratoDepth(commands, presented, {10, 11});
    return result.status == ContentFrameParameterBakeResult::Status::NoChange
        && commands.commitCount == 0;
}

bool testNoteBasedDepthEditWritesOnlyOwnedSegment()
{
    using namespace OpenTune;
    const auto presented = makeNoteWithCorrectionContext();
    RecordingBakeCommands commands;
    const auto result = editVibratoDepth(commands, presented, {10, 60});
    return result.status == ContentFrameParameterBakeResult::Status::Committed
        && commands.commitCount == 1
        && commands.writesSeen.size() == 1
        && commands.writesSeen[0].startFrame == 20
        && commands.writesSeen[0].endFrameExclusive == 60
        && commands.segmentsSeen.size() == 1
        && commands.segmentsSeen[0].source == PitchCorrectionSegment::Source::NoteBased
        && commands.segmentsSeen[0].startFrame == 20
        && commands.segmentsSeen[0].endFrame == 60
        && commands.segmentsSeen[0].parameterSnapshot.parametersAuthored
        && commands.segmentsSeen[0].parameterSnapshot.vibratoDepth == 70.0f;
}

bool testInitialNotesKeepContinuousDetectedPitchWithoutF0Correction()
{
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(256);
    curve->setSampleRate(16000.0);
    curve->setOriginalF0(std::vector<float>(200, 442.0f));

    OpenTune::EditableContentSnapshot snapshot;
    snapshot.originalF0State = OpenTune::OriginalF0State::Ready;
    snapshot.pitchCurve = curve->getSnapshot();
    const auto patch = OpenTune::ContentEditCommands::planInitialNotesOnly(
        snapshot, OpenTune::NoteGeneratorParams{});
    if (!patch || patch->afterNotesInRange.size() != 1)
        return false;

    const auto& note = patch->afterNotesInRange.front();
    const float expectedSemitoneHz = OpenTune::PitchUtils::midiToFreq(
        69.0f, OpenTune::TuningConfig::currentTuningHz());
    return std::abs(note.originalPitch - 442.0f) <= 1.0e-4f
        && std::abs(note.pitch - 442.0f) <= 1.0e-4f
        && note.originalPitch == note.pitch
        && std::abs(note.pitch - expectedSemitoneHz) > 1.0f
        && snapshot.pitchCurve->getCorrectionSegments().empty();
}

bool testAutoTuneWithoutScaleQuantizesToNearestSemitoneAndKeepsOriginalPitch()
{
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(256);
    curve->setSampleRate(16000.0);
    curve->setOriginalF0(std::vector<float>(200, 442.0f));

    OpenTune::EditableContentSnapshot snapshot;
    snapshot.originalF0State = OpenTune::OriginalF0State::Ready;
    snapshot.pitchCurve = curve->getSnapshot();
    const auto plan = OpenTune::ContentEditCommands::planAutoTuneRanges(
        snapshot, {{0, 200}}, OpenTune::NoteGeneratorParams{}, std::nullopt);
    if (!plan || plan->notes.size() != 1)
        return false;

    const auto& note = plan->notes.front();
    const float expectedA4Hz = OpenTune::PitchUtils::midiToFreq(
        69.0f, OpenTune::TuningConfig::currentTuningHz());
    return std::abs(note.originalPitch - 442.0f) <= 1.0e-4f
        && std::abs(note.pitch - expectedA4Hz) <= 1.0e-3f
        && !plan->segments.empty();
}

bool testAutoTuneWithScaleQuantizesIntoScalePitchClasses()
{
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(256);
    curve->setSampleRate(16000.0);
    // 415.30 Hz (G#4 / Ab4, MIDI 68) is not in C Major {C, D, E, F, G, A, B}.
    curve->setOriginalF0(std::vector<float>(200, 415.30f));

    OpenTune::EditableContentSnapshot snapshot;
    snapshot.originalF0State = OpenTune::OriginalF0State::Ready;
    snapshot.pitchCurve = curve->getSnapshot();

    OpenTune::ScaleSnapConfig cMajor;
    cMajor.root = 0;
    cMajor.mode = OpenTune::ScaleMode::Major;

    const auto plan = OpenTune::ContentEditCommands::planAutoTuneRanges(
        snapshot, {{0, 200}}, OpenTune::NoteGeneratorParams{}, cMajor);
    if (!plan || plan->notes.size() != 1)
        return false;

    const auto& note = plan->notes.front();
    const float tuningHz = OpenTune::TuningConfig::currentTuningHz();
    const float snappedMidi = OpenTune::PitchUtils::freqToMidi(note.pitch, tuningHz);
    const int roundedMidi = static_cast<int>(std::lround(snappedMidi));
    const int pitchClass = ((roundedMidi % 12) + 12) % 12;
    const auto mask = OpenTune::buildPitchClassMask(cMajor.mode, cMajor.root);

    return std::abs(note.originalPitch - 415.30f) <= 1.0e-4f
        && std::abs(snappedMidi - static_cast<float>(roundedMidi)) <= 1.0e-3f
        && roundedMidi != 68
        && mask[static_cast<std::size_t>(pitchClass)]
        && !plan->segments.empty();
}

OpenTune::PitchCorrectionSegment makeGeometrySegment(
    int startFrame, int endFrame, float value)
{
    std::vector<float> data(static_cast<std::size_t>(endFrame - startFrame));
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = value + static_cast<float>(i);
    OpenTune::PitchCorrectionSegment segment(
        startFrame, endFrame, data, OpenTune::PitchCorrectionSegment::Source::NoteBased);
    segment.baseF0Data = data;
    segment.parameterSnapshot.vibratoDepth = 25.0f;
    return segment;
}

bool sameGeometrySegment(const OpenTune::PitchCorrectionSegment& left,
                         const OpenTune::PitchCorrectionSegment& right)
{
    return left.startFrame == right.startFrame
        && left.endFrame == right.endFrame
        && left.source == right.source
        && left.f0Data == right.f0Data
        && left.baseF0Data == right.baseF0Data
        && left.parameterSnapshot.retuneSpeed == right.parameterSnapshot.retuneSpeed
        && left.parameterSnapshot.vibratoDepth == right.parameterSnapshot.vibratoDepth
        && left.parameterSnapshot.vibratoRate == right.parameterSnapshot.vibratoRate
        && left.parameterSnapshot.pitchDriftScale == right.parameterSnapshot.pitchDriftScale
        && left.parameterSnapshot.parametersAuthored == right.parameterSnapshot.parametersAuthored;
}

// 旧逐写区算法的参照实现（测试 oracle）：对每个写区独立裁剪新段、替换并排序整层。
std::vector<OpenTune::PitchCorrectionSegment> legacyReplaceSegmentsInFrameRange(
    const std::vector<OpenTune::PitchCorrectionSegment>& existing,
    const std::vector<OpenTune::PitchCorrectionSegment>& newSegments,
    const OpenTune::F0FrameRange& write)
{
    using namespace OpenTune;
    std::vector<PitchCorrectionSegment> merged;
    for (const auto& segment : existing) {
        if (segment.endFrame <= write.startFrame
            || segment.startFrame >= write.endFrameExclusive) {
            merged.push_back(segment);
            continue;
        }
        if (segment.startFrame < write.startFrame)
            merged.push_back(sliceCorrectionSegment(segment, segment.startFrame, write.startFrame));
        if (segment.endFrame > write.endFrameExclusive)
            merged.push_back(sliceCorrectionSegment(segment, write.endFrameExclusive, segment.endFrame));
    }
    merged.insert(merged.end(), newSegments.begin(), newSegments.end());
    std::sort(merged.begin(), merged.end(),
              [](const PitchCorrectionSegment& a, const PitchCorrectionSegment& b) {
                  return a.startFrame < b.startFrame;
              });
    return merged;
}

std::vector<OpenTune::PitchCorrectionSegment> legacyReplaceAcrossWrites(
    const std::vector<OpenTune::PitchCorrectionSegment>& existing,
    const std::vector<OpenTune::PitchCorrectionSegment>& incoming,
    const std::vector<OpenTune::F0FrameRange>& writes)
{
    using namespace OpenTune;
    auto merged = existing;
    for (const auto& write : writes) {
        merged = legacyReplaceSegmentsInFrameRange(
            merged,
            clipSegmentsToFrameRange(incoming, write.startFrame, write.endFrameExclusive),
            write);
    }
    return merged;
}

bool testReplaceSegmentsInFrameRangesMatchesPerWriteSequence()
{
    using namespace OpenTune;
    const std::vector<PitchCorrectionSegment> existing{
        makeGeometrySegment(0, 20, 100.0f),
        makeGeometrySegment(25, 45, 200.0f),
        makeGeometrySegment(60, 90, 300.0f),
    };
    const std::vector<PitchCorrectionSegment> incoming{
        makeGeometrySegment(5, 15, 400.0f),
        makeGeometrySegment(27, 40, 500.0f),
        makeGeometrySegment(65, 85, 600.0f),
        makeGeometrySegment(95, 100, 700.0f),
    };
    const std::vector<F0FrameRange> writes{{10, 30}, {35, 70}};

    const auto expected = legacyReplaceAcrossWrites(existing, incoming, writes);
    const auto actual = replaceSegmentsInFrameRanges(existing, incoming, writes);
    if (actual.size() != expected.size())
        return false;
    for (std::size_t i = 0; i < actual.size(); ++i)
        if (!sameGeometrySegment(actual[i], expected[i]))
            return false;

    // 每个写区只落新段一次，写区内不残留旧段。
    for (const auto& write : writes) {
        const auto clipped = clipSegmentsToFrameRange(
            actual, write.startFrame, write.endFrameExclusive);
        const auto expectedCount = clipSegmentsToFrameRange(
            incoming, write.startFrame, write.endFrameExclusive).size();
        if (clipped.size() != expectedCount)
            return false;
    }
    return true;
}

bool testPlanNoteCorrectionMergesWritesOnce()
{
    using namespace OpenTune;
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(10);
    curve->setSampleRate(1000.0);
    curve->setOriginalF0(std::vector<float>(120, 220.0f));
    curve->replaceCorrectionSegments({
        makeGeometrySegment(0, 50, 220.0f),
        makeGeometrySegment(55, 100, 230.0f),
    });

    const auto baseSnapshot = curve->getSnapshot();
    const F0Timeline timeline = F0Timeline::forCurve(*baseSnapshot);
    Note noteA;
    noteA.startTime = timeline.timeAtFrame(20);
    noteA.endTime = timeline.timeAtFrame(30);
    noteA.pitch = noteA.originalPitch = 220.0f;
    noteA.retuneSpeed = 0.15f;
    noteA.vibratoDepth = 0.0f;
    Note noteB = noteA;
    noteB.startTime = timeline.timeAtFrame(60);
    noteB.endTime = timeline.timeAtFrame(70);

    EditableContentSnapshot before;
    before.pitchCurve = baseSnapshot;
    const std::vector<Note> notes{noteA, noteB};
    const NoteIndex notesIndex = NoteIndex::build(notes);
    const std::vector<F0FrameRange> ranges{{20, 30}, {60, 70}};
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        before, notes, notesIndex, ranges,
        {{noteA.startTime, noteA.endTime}, {noteB.startTime, noteB.endTime}},
        0.15f);
    if (!plan || plan->writes.size() != 2)
        return false;

    // 规划发布曲线 = 对同一份 plan.segments / plan.writes 的一次归并，
    // 与旧逐写区顺序替换结果逐值相等。
    const auto expected = legacyReplaceAcrossWrites(
        baseSnapshot->getCorrectionSegments(), plan->segments, plan->writes);
    const auto& actual = plan->curve->getCorrectionSegments();
    if (actual.size() != expected.size())
        return false;
    for (std::size_t i = 0; i < actual.size(); ++i)
        if (!sameGeometrySegment(actual[i], expected[i]))
            return false;
    return true;
}

// 候选 helper 与旧逐音符帧界判据（含 frameAtOrBefore/exclusiveFrameAt 的尾端 clamp）一致。
bool testCandidateNoteStorageIndicesMatchFramePredicate()
{
    using namespace OpenTune;
    constexpr int frameCount = 100;
    const F0Timeline timeline(10, 1000.0, frameCount);
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(10);
    curve->setSampleRate(1000.0);
    curve->setOriginalF0(std::vector<float>(frameCount, 220.0f));
    const auto curveSnapshot = curve->getSnapshot();

    auto makeNote = [](double startTime, double endTime) {
        Note value;
        value.startTime = startTime;
        value.endTime = endTime;
        value.pitch = value.originalPitch = 220.0f;
        value.retuneSpeed = 0.25f;
        return value;
    };
    const double at20 = timeline.timeAtFrame(20);
    const double at30 = timeline.timeAtFrame(30);
    const double at50 = timeline.timeAtFrame(50);
    const double at60 = timeline.timeAtFrame(60);
    const double at100 = timeline.timeAtFrame(100);
    // 故意无序存储，混合相等起点重叠、长范围重叠、零时长、边界 ±1ULP 与帧轴末端之外。
    const std::vector<Note> notes{
        makeNote(at30, timeline.timeAtFrame(50)),                                  // 0
        makeNote(timeline.timeAtFrame(5), timeline.timeAtFrame(95)),               // 1
        makeNote(at30, timeline.timeAtFrame(35)),                                  // 2
        makeNote(timeline.timeAtFrame(40), timeline.timeAtFrame(40)),              // 3
        makeNote(at20, at60),                                                      // 4
        makeNote(at50, std::nextafter(at60, -1.0)),                                // 5
        makeNote(std::nextafter(at50, 1.0e300), std::nextafter(at60, 1.0e300)),    // 6
        makeNote(std::nextafter(at20, -1.0), timeline.timeAtFrame(25)),            // 7
        makeNote(at100 + 0.5, at100 + 0.5),                                        // 8
        makeNote(at100 + 0.25, at100 + 0.5),                                       // 9
        makeNote(at100, at100 + 0.25),                                             // 10
        makeNote(timeline.timeAtFrame(0), timeline.timeAtFrame(1)),                // 11
    };
    const NoteIndex notesIndex = NoteIndex::build(notes);

    const std::vector<F0FrameRange> ranges{
        {0, frameCount}, {0, 44}, {20, 30}, {43, 44}, {76, 77}, {95, frameCount},
    };
    for (const auto& range : ranges) {
        const auto calc = PitchCurve::correctionCalculationRange(
            range.startFrame, range.endFrameExclusive, frameCount);
        std::vector<std::size_t> expected;
        if (!calc.isEmpty()) {
            for (std::size_t i = 0; i < notes.size(); ++i) {
                const int noteStartFrame = timeline.frameAtOrBefore(notes[i].startTime);
                const int noteEndFrame = timeline.exclusiveFrameAt(notes[i].endTime);
                if (noteEndFrame > calc.startFrame && noteStartFrame < calc.endFrameExclusive)
                    expected.push_back(i);
            }
        }
        std::vector<std::size_t> actual =
            ContentEditCommands::candidateNoteStorageIndicesForCorrection(
                notesIndex, *curveSnapshot, range.startFrame, range.endFrameExclusive);
        std::sort(actual.begin(), actual.end());
        if (actual != expected)
            return false;
    }

    // 写区 end == frameCount 时，帧轴末端之外的零/有帧体音符仍被候选包含（旧 clamp 语义）。
    std::vector<std::size_t> tailCandidates =
        ContentEditCommands::candidateNoteStorageIndicesForCorrection(
            notesIndex, *curveSnapshot, 95, frameCount);
    std::sort(tailCandidates.begin(), tailCandidates.end());
    for (const std::size_t tailIndex : {std::size_t{8}, std::size_t{9}, std::size_t{10}})
        if (!std::binary_search(tailCandidates.begin(), tailCandidates.end(), tailIndex))
            return false;
    return true;
}

// 候选路径与全量存储索引路径在同一曲线/参数/写区上逐值与逐段一致；
// 覆盖 drift scale 混排与已有手工段保留。
bool testCandidateCorrectionMatchesFullStorage()
{
    using namespace OpenTune;
    constexpr int frameCount = 200;
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(10);
    curve->setSampleRate(1000.0);
    std::vector<float> originalF0(frameCount);
    for (int f = 0; f < frameCount; ++f)
        originalF0[static_cast<std::size_t>(f)] =
            PitchUtils::midiToFreq(69.0f + 0.6f * std::sin(static_cast<float>(f) * 0.11f));
    curve->setOriginalF0(originalF0);
    const F0Timeline timeline = F0Timeline::forCurve(*curve->getSnapshot());

    auto makeNote = [&](int startFrame, int endFrame, float pitch,
                        float pitchDriftScale, float retuneSpeed) {
        Note note;
        note.startTime = timeline.timeAtFrame(startFrame);
        note.endTime = timeline.timeAtFrame(endFrame);
        note.pitch = note.originalPitch = pitch;
        note.retuneSpeed = retuneSpeed;
        note.vibratoDepth = 35.0f;
        note.vibratoRate = 5.5f;
        note.pitchDriftScale = pitchDriftScale;
        return note;
    };
    // 无序存储：drift scale != 1 与 == 1 混排，-1 retune 走 followGlobalRetuneSpeed 哨兵。
    const std::vector<Note> notes{
        makeNote(120, 140, 233.0f, 1.0f, 0.35f),
        makeNote(20, 150, 220.0f, 1.75f, -1.0f),
        makeNote(50, 60, 246.0f, 1.0f, 0.2f),
    };
    const NoteIndex notesIndex = NoteIndex::build(notes);

    curve->setManualCorrectionRange(
        40, 80, std::vector<float>(40, 330.0f), PitchCorrectionSegment::Source::HandDraw);
    const auto baseSnapshot = curve->getSnapshot();
    if (std::none_of(baseSnapshot->getCorrectionSegments().begin(),
                     baseSnapshot->getCorrectionSegments().end(),
                     [](const PitchCorrectionSegment& segment) {
                         return segment.source == PitchCorrectionSegment::Source::HandDraw
                             && segment.startFrame == 40 && segment.endFrame == 80;
                     }))
        return false;

    NoteCorrectionParams params;
    params.followGlobalRetuneSpeed = 0.15f;
    std::vector<std::size_t> allIndices;
    for (std::size_t i = 0; i < notes.size(); ++i)
        allIndices.push_back(i);
    const std::vector<F0FrameRange> ranges{
        {0, frameCount}, {20, 50}, {45, 75}, {55, 65}, {120, 130}, {140, frameCount},
    };
    for (const auto& range : ranges) {
        auto full = PitchCurve::fromSnapshot(baseSnapshot);
        const auto fullSnapshot = full->applyCorrectionToRange(
            notes, allIndices, range.startFrame, range.endFrameExclusive, params);
        const auto candidates = ContentEditCommands::candidateNoteStorageIndicesForCorrection(
            notesIndex, *baseSnapshot, range.startFrame, range.endFrameExclusive);
        auto candidate = PitchCurve::fromSnapshot(baseSnapshot);
        const auto candidateSnapshot = candidate->applyCorrectionToRange(
            notes, candidates, range.startFrame, range.endFrameExclusive, params);

        const auto& expected = fullSnapshot->getCorrectionSegments();
        const auto& actual = candidateSnapshot->getCorrectionSegments();
        if (actual.size() != expected.size())
            return false;
        for (std::size_t i = 0; i < expected.size(); ++i)
            if (!sameGeometrySegment(actual[i], expected[i]))
                return false;
    }

    // drift scale != 1 的路径确实参与：与全部 scale == 1 的输出逐值不同，
    // 且候选路径在该全范围写区与全量路径逐值一致（上面循环已覆盖）。
    std::vector<Note> flatNotes = notes;
    for (auto& note : flatNotes)
        note.pitchDriftScale = 1.0f;
    auto mixed = PitchCurve::fromSnapshot(baseSnapshot);
    const auto mixedSnapshot =
        mixed->applyCorrectionToRange(notes, allIndices, 0, frameCount, params);
    auto flat = PitchCurve::fromSnapshot(baseSnapshot);
    const auto flatSnapshot =
        flat->applyCorrectionToRange(flatNotes, allIndices, 0, frameCount, params);
    const auto& mixedSegments = mixedSnapshot->getCorrectionSegments();
    const auto& flatSegments = flatSnapshot->getCorrectionSegments();
    if (mixedSegments.size() != flatSegments.size())
        return false;
    bool driftChangedOutput = false;
    for (std::size_t i = 0; i < mixedSegments.size(); ++i)
        if (!sameGeometrySegment(mixedSegments[i], flatSegments[i]))
            driftChangedOutput = true;
    if (!driftChangedOutput)
        return false;

    const auto mixedCandidates = ContentEditCommands::candidateNoteStorageIndicesForCorrection(
        notesIndex, *baseSnapshot, 0, frameCount);
    auto mixedViaCandidates = PitchCurve::fromSnapshot(baseSnapshot);
    const auto mixedCandidateSnapshot = mixedViaCandidates->applyCorrectionToRange(
        notes, mixedCandidates, 0, frameCount, params);
    const auto& mixedCandidateSegments = mixedCandidateSnapshot->getCorrectionSegments();
    if (mixedCandidateSegments.size() != mixedSegments.size())
        return false;
    for (std::size_t i = 0; i < mixedSegments.size(); ++i)
        if (!sameGeometrySegment(mixedCandidateSegments[i], mixedSegments[i]))
            return false;
    return true;
}

} // namespace

bool testRevisionProjectionRoundTrip()
{
    OpenTune::ContentState source;
    source.analysis.analysisRevision = 11;
    source.keyRevision = 12;
    source.pitchShiftRevision = 13;
    source.analysis.originalF0State = OpenTune::OriginalF0State::Failed;
    source.analysis.originalF0FailureReason = "failed";

    const auto snapshot = OpenTune::makeContentSnapshot(source);
    if (snapshot.analysisRevision != 11 || snapshot.keyRevision != 12 || snapshot.pitchShiftRevision != 13
        || snapshot.originalF0State != OpenTune::OriginalF0State::Failed
        || snapshot.originalF0FailureReason != "failed")
        return false;

    const auto restored = OpenTune::contentStateFromSnapshot(snapshot);
    return restored.analysis.analysisRevision == 11
        && restored.keyRevision == 12
        && restored.pitchShiftRevision == 13
        && restored.analysis.originalF0State == OpenTune::OriginalF0State::Failed
        && restored.analysis.originalF0FailureReason == "failed";
}

bool testStandaloneClipContentRevisionOwnership()
{
    OpenTune::StandaloneClipContent clip(61);
    clip.initializeContent(makePopulatedState());
    auto expectBumps = [&](auto&& mutate, uint64_t analysis, uint64_t key, uint64_t pitchShift)
    {
        const auto before = clip.content();
        mutate();
        const auto& after = clip.content();
        return after.analysis.analysisRevision == before.analysis.analysisRevision + analysis
            && after.keyRevision == before.keyRevision + key
            && after.pitchShiftRevision == before.pitchShiftRevision + pitchShift;
    };

    // Key: changed value bumps once, equal value (incl. confidence within tolerance) does not.
    OpenTune::DetectedKey key;
    key.root = OpenTune::Key::A;
    key.scale = OpenTune::Scale::Minor;
    key.confidence = 0.5f;
    key.origin = OpenTune::Origin::Automatic;
    if (!expectBumps([&] { clip.applyDetectedKey(key); }, 0, 1, 0))
        return false;
    if (!expectBumps([&] { clip.applyDetectedKey(key); }, 0, 0, 0))
        return false;

    // Original F0 state/failure reason: only actual changes bump analysisRevision.
    if (!expectBumps([&] { clip.applyOriginalF0State(OpenTune::OriginalF0State::Extracting); }, 1, 0, 0))
        return false;
    if (!expectBumps([&] { clip.applyOriginalF0State(OpenTune::OriginalF0State::Extracting); }, 0, 0, 0))
        return false;
    if (!expectBumps([&] { clip.applyOriginalF0FailureReason("reason"); }, 1, 0, 0))
        return false;
    if (!expectBumps([&] { clip.applyOriginalF0FailureReason("reason"); }, 0, 0, 0))
        return false;

    // Silent gaps: equal vector and analyzed flag do not bump.
    if (!expectBumps([&] { clip.applySilentGaps({{1, 2, -30.0f}}, true); }, 1, 0, 0))
        return false;
    if (!expectBumps([&] { clip.applySilentGaps({{1, 2, -30.0f}}, true); }, 0, 0, 0))
        return false;

    // Pitch shift settings: equal value does not bump.
    if (!expectBumps([&] { clip.applyPitchShiftSettings(OpenTune::PitchShiftSettings{3, 10}); }, 0, 0, 1))
        return false;
    if (!expectBumps([&] { clip.applyPitchShiftSettings(OpenTune::PitchShiftSettings{3, 10}); }, 0, 0, 0))
        return false;

    // Pitch shift state: settings change bumps pitchShiftRevision; same settings does not.
    OpenTune::PitchShiftEditState edit;
    edit.settings = OpenTune::PitchShiftSettings{4, -20};
    edit.notes = clip.content().notes;
    if (!clip.applyPitchShiftState(edit))
        return false;
    if (!expectBumps([&] { clip.applyPitchShiftState(edit); }, 0, 0, 0))
        return false;

    // Retire/revive retain the content's revisions; initializeContent resets the identity to payload revisions.
    const auto beforeRetire = clip.content();
    clip.retireContent(clip.contentKey());
    clip.reviveContent(clip.contentKey());
    const auto& afterRevive = clip.content();
    if (afterRevive.analysis.analysisRevision != beforeRetire.analysis.analysisRevision
        || afterRevive.keyRevision != beforeRetire.keyRevision
        || afterRevive.pitchShiftRevision != beforeRetire.pitchShiftRevision)
        return false;

    OpenTune::ContentState payload;
    payload.notesRevision = 2;
    payload.keyRevision = 7;
    payload.pitchShiftRevision = 8;
    payload.analysis.analysisRevision = 9;
    clip.initializeContent(payload);
    return clip.content().keyRevision == 7
        && clip.content().pitchShiftRevision == 8
        && clip.content().analysis.analysisRevision == 9;
}

bool testStandaloneNoteIndexAndSegmentCache()
{
    OpenTune::StandaloneClipContent clip(62);
    clip.initializeContent(makePopulatedState());

    // Published index is shared across identical snapshots and rebuilt after a notes change.
    const auto snapA = clip.snapshotContent();
    const auto snapB = clip.snapshotContent();
    if (snapA->noteIndex == nullptr || snapA->noteIndex.get() != snapB->noteIndex.get())
        return false;
    if (snapA->noteIndex->size() != 1 || snapA->noteIndex->storageAt(0) != 0)
        return false;

    // Segment cache: same pitch revision + threshold returns the same object.
    const auto first = clip.segmentNotes(100.0f);
    const auto second = clip.segmentNotes(100.0f);
    if (first == nullptr || first.get() != second.get())
        return false;
    // Changing the threshold changes the key.
    const auto other = clip.segmentNotes(200.0f);
    if (other == nullptr || other.get() == first.get())
        return false;
    // Pitch revision change invalidates the segment cache and the snapshotted note index.
    clip.applyPitchCurve(makeUsableOriginalF0Curve());
    const auto snapC = clip.snapshotContent();
    if (snapC->noteIndex == nullptr)
        return false;
    const auto third = clip.segmentNotes(100.0f);
    if (third == nullptr || third.get() == first.get())
        return false;

    // No usable F0: empty segment result is still cached, and lifecycle reset clears caches.
    OpenTune::StandaloneClipContent bare(63);
    OpenTune::ContentState emptyState;
    bare.initializeContent(emptyState);
    const auto emptyA = bare.segmentNotes(50.0f);
    const auto emptyB = bare.segmentNotes(50.0f);
    if (emptyA == nullptr || !emptyA->empty() || emptyA.get() != emptyB.get())
        return false;

    const auto indexBeforeRetire = bare.snapshotContent()->noteIndex;
    bare.retireContent(bare.contentKey());
    bare.reviveContent(bare.contentKey());
    const auto indexAfterRevive = bare.snapshotContent()->noteIndex;
    if (indexBeforeRetire == nullptr || indexAfterRevive == nullptr || indexAfterRevive->size() != 0)
        return false;
    // Revive keeps the content's notesRevision, so the cleared cache rebuilds a fresh index object.
    return indexAfterRevive.get() != indexBeforeRetire.get();
}

bool testEffectiveF0SampleMatchesArrayTraversal()
{
    using namespace OpenTune;
    EditableContentSnapshot snapshot;
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(160);
    curve->setSampleRate(16000.0);
    curve->setOriginalF0({440.0f, 441.0f, 0.0f, 442.0f, 443.0f, 444.0f, 445.0f, 446.0f, 447.0f, 448.0f});
    // Short segment (one frame of data) plus a longer one; loaded curves are normalized on construction.
    PitchCorrectionSegment shortSegment(5, 8, {600.0f});
    PitchCorrectionSegment full(1, 4, {500.0f, 501.0f, 502.0f});
    curve->replaceCorrectionSegments({full, shortSegment});
    snapshot.pitchCurve = curve->getSnapshot();
    if (!snapshot.hasUsableOriginalF0())
        return false;
    snapshot.pitchShiftSettings = PitchShiftSettings{2, -50};  // gap gain != 1

    const auto& original = snapshot.pitchCurve->getOriginalF0();
    const int frameCount = static_cast<int>(original.size());

    // Reference: the old full-span array algorithm (zero-initialized frames overwritten by spans).
    auto checkCase = [&](int startFrame, int step, int count)
    {
        const int spanEnd = startFrame + (count - 1) * step + 1;
        std::vector<float> effective(static_cast<std::size_t>(spanEnd - startFrame), 0.0f);
        snapshot.forEachEffectiveF0Span(startFrame, spanEnd,
                                       [&](int spanStart, const float* values, int length, float gain)
                                       {
                                           for (int i = 0; i < length; ++i) {
                                               const auto at = static_cast<std::size_t>(spanStart - startFrame + i);
                                               if (at < effective.size())
                                                   effective[at] = values[i] * gain;
                                           }
                                       });
        std::vector<float> got(static_cast<std::size_t>(count), -123.0f);
        int emitted = 0;
        bool ordered = true;
        snapshot.forEachEffectiveF0Sample(startFrame, step, count,
                                          [&](int sample, int frame, float value)
                                          {
                                              if (sample != emitted || frame != startFrame + sample * step)
                                                  ordered = false;
                                              if (sample >= 0 && sample < count)
                                                  got[static_cast<std::size_t>(sample)] = value;
                                              ++emitted;
                                          });
        if (!ordered || emitted != count)
            return false;
        for (int i = 0; i < count; ++i) {
            const float expected =
                effective[static_cast<std::size_t>(i * step)];
            if (!nearlyEqual(got[static_cast<std::size_t>(i)], expected))
                return false;
        }
        return true;
    };

    if (!checkCase(0, 1, frameCount))                    // full curve, step 1
        return false;
    if (!checkCase(2, 1, 4))                             // sub-page inside correction/gap
        return false;
    if (!checkCase(0, 2, 5))                             // step 2 across spans
        return false;
    if (!checkCase(1, 3, 3))                             // step 3 crossing short segment
        return false;
    if (!checkCase(5, 1, 1))                             // single point inside short segment
        return false;
    if (!checkCase(frameCount - 1, 2, 3))                // page runs past curve end
        return false;

    // No curve: every sample point is emitted as 0 in ascending order.
    EditableContentSnapshot noCurve;
    int emitted = 0;
    bool allZero = true;
    noCurve.forEachEffectiveF0Sample(0, 2, 3,
                                     [&](int sample, int frame, float value)
                                     {
                                         if (sample != emitted || frame != sample * 2 || value != 0.0f)
                                             allZero = false;
                                         ++emitted;
                                     });
    return allZero && emitted == 3;
}

bool testCaptureSegmentRevisionAndIndexPublication()
{
    OpenTune::CaptureSegmentContent segment(71);
    segment.applyContentState(makePopulatedState());
    const auto initial = segment.content();
    if (initial.keyRevision != 0 || initial.pitchShiftRevision != 0 || initial.analysis.analysisRevision != 1)
        return false;

    const auto snapshotA = segment.snapshotContent();
    const auto snapshotB = segment.snapshotContent();
    if (snapshotA->noteIndex == nullptr || snapshotA->noteIndex.get() != snapshotB->noteIndex.get())
        return false;
    if (snapshotA->noteIndex->size() != 1)
        return false;

    OpenTune::DetectedKey key;
    key.root = OpenTune::Key::D;
    key.scale = OpenTune::Scale::Major;
    key.confidence = 0.4f;
    key.origin = OpenTune::Origin::Automatic;
    segment.applyDetectedKey(key);
    if (segment.content().keyRevision != 1 || segment.content().analysis.analysisRevision != 1)
        return false;
    segment.applyDetectedKey(key);
    if (segment.content().keyRevision != 1)
        return false;

    segment.applySilentGaps({{5, 6, -40.0f}});
    if (segment.content().analysis.analysisRevision != 2)
        return false;
    segment.applySilentGaps({{5, 6, -40.0f}});
    if (segment.content().analysis.analysisRevision != 2)
        return false;

    OpenTune::PitchShiftEditState edit;
    edit.settings = OpenTune::PitchShiftSettings{1, 5};
    edit.notes = segment.content().notes;
    if (!segment.applyPitchShiftState(edit) || segment.content().pitchShiftRevision != 1)
        return false;
    if (!segment.applyPitchShiftState(edit) || segment.content().pitchShiftRevision != 1)
        return false;

    segment.applyOriginalF0State(OpenTune::OriginalF0State::Extracting);
    if (segment.content().analysis.analysisRevision != 3)
        return false;
    segment.applyOriginalF0State(OpenTune::OriginalF0State::Extracting);
    if (segment.content().analysis.analysisRevision != 3)
        return false;

    // Replacing the content state resets the cache and identity revisions.
    segment.applyContentState(makePopulatedState());
    if (segment.content().keyRevision != 0 || segment.content().pitchShiftRevision != 0
        || segment.content().analysis.analysisRevision != 1)
        return false;
    const auto snapshotC = segment.snapshotContent();
    if (snapshotC->noteIndex == nullptr || snapshotC->noteIndex->size() != 1)
        return false;
    return true;
}

int main()
{
    if (!testRevisionProjectionRoundTrip())
    {
        std::fputs("FAIL: revision fields projection round-trip\n", stderr);
        return 1;
    }

    if (!testStandaloneClipContentRevisionOwnership())
    {
        std::fputs("FAIL: StandaloneClipContent revision ownership\n", stderr);
        return 1;
    }

    if (!testStandaloneNoteIndexAndSegmentCache())
    {
        std::fputs("FAIL: StandaloneClipContent NoteIndex/segment cache publication\n", stderr);
        return 1;
    }

    if (!testEffectiveF0SampleMatchesArrayTraversal())
    {
        std::fputs("FAIL: forEachEffectiveF0Sample matches full-span array traversal\n", stderr);
        return 1;
    }

    if (!testCaptureSegmentRevisionAndIndexPublication())
    {
        std::fputs("FAIL: CaptureSegmentContent revision/index publication\n", stderr);
        return 1;
    }
    if (!testStandaloneCommitDoesNotRetainCallerHandle())
    {
        std::fputs("FAIL: caller-retained curve handle does not fork owner snapshot\n", stderr);
        return 1;
    }

    if (!testStandaloneColdSnapshotConcurrentReaders())
    {
        std::fputs("FAIL: cold snapshot concurrent readers share one published snapshot\n", stderr);
        return 1;
    }

    if (!testErasedRangesSurviveContentSnapshotProjection())
    {
        std::fputs("FAIL: erased ranges content snapshot projection\n", stderr);
        return 1;
    }

    if (!testErasedRangesSurviveF0CurveRebuild())
    {
        std::fputs("FAIL: erased ranges F0 curve rebuild\n", stderr);
        return 1;
    }

    if (!testCommonFieldsRoundTrip())
    {
        std::fputs("FAIL: ContentState snapshot round-trip\n", stderr);
        return 1;
    }

    if (!testContentStateProjectionStartsNewRuntimeRevision())
    {
        std::fputs("FAIL: contentStateFromSnapshot new-ContentState projection revision\n", stderr);
        return 1;
    }

    if (!testTimeGridIsNotRepairedAtProjectionOrPublicationBoundaries())
    {
        std::fputs("FAIL: owner TimeGrid and window preserved at projection/publication\n", stderr);
        return 1;
    }

    if (!testStretcherHandleSurvivesPoolRemoval())
    {
        std::fputs("FAIL: stretcher handle lifetime across pool removal\n", stderr);
        return 1;
    }

    if (!testZeroSampleAudioKeepsBootstrapTimeGrid())
    {
        std::fputs("FAIL: zero-sample audio bootstrap TimeGrid contract\n", stderr);
        return 1;
    }

    if (!testStandaloneOriginalF0CommitAdvancesRevisionsOnce())
    {
        std::fputs("FAIL: StandaloneClipContent OriginalF0 commit revisions\n", stderr);
        return 1;
    }

    if (!testCaptureSegmentOriginalF0CommitAdvancesRevisionsOnce())
    {
        std::fputs("FAIL: CaptureSegmentContent OriginalF0 commit revisions\n", stderr);
        return 1;
    }

    if (!testIdentityTimeGridIsAlwaysPublishedAndNonIdentityMissIsSilent())
    {
        std::fputs("FAIL: Playback TimeGrid identity/cache miss contract\n", stderr);
        return 1;
    }

    if (!testTimeStretchCacheDualRevisionKey())
    {
        std::fputs("FAIL: TimeStretchCache dual-revision key contract\n", stderr);
        return 1;
    }

    if (!testTimeCoordinateSecondsToSamplesTruncation())
    {
        std::fputs("FAIL: TimeCoordinate secondsToSamples truncation\n", stderr);
        return 1;
    }

    if (!testTimeCoordinateFloorCeilIntervalEndpoints())
    {
        std::fputs("FAIL: TimeCoordinate floor/ceil interval endpoints\n", stderr);
        return 1;
    }

    if (!testTimeCoordinateNearestPointProjection())
    {
        std::fputs("FAIL: TimeCoordinate nearest point projection\n", stderr);
        return 1;
    }

    if (!testTimeCoordinateSampleRateProjectBoundaries())
    {
        std::fputs("FAIL: TimeCoordinate sampleRateProject cross-rate boundaries\n", stderr);
        return 1;
    }

    if (!testF0TimelineClampAndHalfOpenRange())
    {
        std::fputs("FAIL: F0Timeline clamp and half-open range\n", stderr);
        return 1;
    }

    if (!testContentRangeFrameConversionAndExactOverlap())
    {
        std::fputs("FAIL: content range frame conversion and exact overlap\n", stderr);
        return 1;
    }

    if (!testF0TimelineFramePredicateAtCentisecond())
    {
        std::fputs("FAIL: F0Timeline frame predicate at centisecond", stderr);
        return false;
    }

    if (!testF0TimelineNearestSplitBoundary())
    {
        std::fputs("FAIL: F0Timeline nearest split boundary\n", stderr);
        return 1;
    }

    if (!testARAPlaybackRendererRealtimeStopGate())
    {
        std::fputs("FAIL: ARA playback renderer realtime stop gate\n", stderr);
        return 1;
    }

    if (!testTimeGridMakeFromHandlesDurationAndAnchors())
    {
        std::fputs("FAIL: TimeGrid makeFromHandles duration/anchor contract\n", stderr);
        return 1;
    }

    if (!testTimeGridMakeFromHandlesRejectsDurationViolation())
    {
        std::fputs("FAIL: TimeGrid makeFromHandles duration preservation rejection\n", stderr);
        return 1;
    }

    if (!testTimeGridSourceSpacingUsesAbsoluteSeconds())
    {
        std::fputs("FAIL: TimeGrid source spacing absolute-seconds contract\n", stderr);
        return 1;
    }

    if (!testPlacementFadeUsesAbsoluteSeconds())
    {
        std::fputs("FAIL: placement fade absolute-seconds contract\n", stderr);
        return 1;
    }

    if (!testPlacementFadeInactiveReturnsUnity())
    {
        std::fputs("FAIL: placement fade inactive-unity contract\n", stderr);
        return 1;
    }

    if (!testAutomationLaneSliceToLocalRange())
    {
        std::fputs("FAIL: AutomationLane sliceToLocalRange contract\n", stderr);
        return 1;
    }

    if (!testAutomationLaneMergeContiguousRoundTrip())
    {
        std::fputs("FAIL: AutomationLane mergeContiguous split->merge round-trip\n", stderr);
        return 1;
    }

    if (!testAutomationLaneMergeSeamAndEmptySides())
    {
        std::fputs("FAIL: AutomationLane mergeContiguous seam and empty sides\n", stderr);
        return 1;
    }

    if (!testStandaloneSnapshotReuseSameState())
    {
        std::fputs("FAIL: StandaloneClipContent snapshot reuse same-state pointer identity\n", stderr);
        return 1;
    }

    if (!testStandaloneSnapshotInvalidatedPerMutationEntry())
    {
        std::fputs("FAIL: StandaloneClipContent snapshot invalidated per mutation entry\n", stderr);
        return 1;
    }

    if (!testStandaloneSnapshotIdempotentOriginalF0State())
    {
        std::fputs("FAIL: StandaloneClipContent idempotent applyOriginalF0State keeps cache\n", stderr);
        return 1;
    }

    if (!testStandaloneSnapshotMatchesDirectProjection())
    {
        std::fputs("FAIL: StandaloneClipContent cached snapshot matches direct makeContentSnapshot\n", stderr);
        return 1;
    }

    if (!testSnapSentinelLocksOnlyAuthoredNoteFrames())
    {
        std::fputs("FAIL: SNAP sentinel must lock only authored note frames\n", stderr);
        return 1;
    }

    if (!testMixedSelectionReadsOnlyTheEditTarget())
    {
        std::fputs("FAIL: mixed selection read must match the edit target\n", stderr);
        return 1;
    }

    if (!testSegmentParameterEditKeepsNoteDomain())
    {
        std::fputs("FAIL: segment parameter edit keeps the note domain\n", stderr);
        return 1;
    }

    if (!testSegmentParameterEditWithoutCarrierDoesNotWrite())
    {
        std::fputs("FAIL: segment parameter edit creates a carrierless segment\n", stderr);
        return 1;
    }

    if (!testAutoTuneWithoutNotesDoesNotWriteCurve())
    {
        std::fputs("FAIL: AUTO writes F0 without generated notes\n", stderr);
        return 1;
    }

    if (!testAutoTunePreservesManualSegment())
    {
        std::fputs("FAIL: AUTO does not preserve the manual segment carrier\n", stderr);
        return 1;
    }

    if (!testSegmentParameterEditWritesWholeSegment())
    {
        std::fputs("FAIL: segment parameter edit does not cover the whole segment\n", stderr);
        return 1;
    }

    if (!testNoteBasedSegmentParameterEditsCompose())
    {
        std::fputs("FAIL: consecutive NoteBased segment parameter edits must compose\n", stderr);
        return 1;
    }

    if (!testCrossNoteSegmentRateEditPreservesPerNoteDepth())
    {
        std::fputs("FAIL: cross-note rate edit must preserve per-note depth\n", stderr);
        return 1;
    }

    if (!testSegmentParameterEditExcludesUnchangedNoteBasedSegment())
    {
        std::fputs("FAIL: depth edit must exclude unchanged NoteBased segments from writes\n", stderr);
        return 1;
    }

    if (!testRetuneSpeedEditExcludesManualSegment())
    {
        std::fputs("FAIL: retune speed edit must exclude manual segments from writes\n", stderr);
        return 1;
    }

    const bool emptyNotes = testNoteBasedDepthEditWithoutNotesDoesNotWrite();
    const bool unowned = testNoteBasedDepthEditWithoutOwnerDoesNotWrite();
    const bool mixed = testNoteBasedDepthEditWritesOnlyOwnedSegment();
    if (!emptyNotes)
        std::fputs("FAIL: depth edit without notes must not commit\n", stderr);
    if (!unowned)
        std::fputs("FAIL: depth edit of unowned context must not commit\n", stderr);
    if (!mixed)
        std::fputs("FAIL: mixed depth edit must write only the owned segment\n", stderr);
    if (!emptyNotes || !unowned || !mixed)
        return 1;

    if (!testInitialNotesKeepContinuousDetectedPitchWithoutF0Correction())
    {
        std::fputs("FAIL: initial notes quantize pitch or write F0 correction\n", stderr);
        return 1;
    }

    if (!testAutoTuneWithoutScaleQuantizesToNearestSemitoneAndKeepsOriginalPitch())
    {
        std::fputs("FAIL: AUTO without scale does not snap to nearest semitone or preserve originalPitch\n", stderr);
        return 1;
    }

    if (!testAutoTuneWithScaleQuantizesIntoScalePitchClasses())
    {
        std::fputs("FAIL: AUTO with scale does not snap pitch into the active scale pitch classes\n", stderr);
        return 1;
    }

    if (!testReplaceSegmentsInFrameRangesMatchesPerWriteSequence())
    {
        std::fputs("FAIL: multi-write segment merge differs from per-write sequence\n", stderr);
        return 1;
    }

    if (!testPlanNoteCorrectionMergesWritesOnce())
    {
        std::fputs("FAIL: plan correction curve differs from per-write replacement\n", stderr);
        return 1;
    }

    if (!testCandidateNoteStorageIndicesMatchFramePredicate())
    {
        std::fputs("FAIL: candidate note storage indices differ from frame predicate\n", stderr);
        return 1;
    }

    if (!testCandidateCorrectionMatchesFullStorage())
    {
        std::fputs("FAIL: candidate-path correction differs from full-storage correction\n", stderr);
        return 1;
    }

    std::puts("ContentSnapshotProjection tests passed.");
    return 0;
}
