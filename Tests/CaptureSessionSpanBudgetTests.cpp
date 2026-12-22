// CaptureSession explicit-recording tests. Drives the real CaptureSession through
// arm -> processBlock -> tick and inspects the finalized segments' content.

#include "../Source/Plugin/Capture/CaptureSession.h"
#include "../Source/Utils/PlaybackSampleGeometry.h"
#include "../Source/Utils/TimeCoordinate.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using OpenTune::ContentKey;
using OpenTune::DomainKind;
using OpenTune::Capture::CaptureSession;
using OpenTune::Capture::CaptureSegment;
using OpenTune::Capture::ProcessorBindings;
using OpenTune::Capture::SegmentState;

struct Counters
{
    int publishCount = 0;
    int refresh = 0;
    int fullRender = 0;
    std::map<uint64_t, int> publishPerId;
};

// 统一 bindings 工厂：同时统计发布总数、按 id 发布数、刷新与整渲染次数。
ProcessorBindings countingBindings(Counters& c)
{
    ProcessorBindings b;
    b.publishPlaybackSource =
        [&c](const ContentKey& key, const std::shared_ptr<const OpenTune::EditableContentSnapshot>&) {
            ++c.publishCount;
            ++c.publishPerId[key.objectId];
        };
    b.refreshSegment = [&c](ContentKey) { ++c.refresh; };
    b.requestFullRender = [&c](ContentKey) { ++c.fullRender; };
    b.retireSegment = [](ContentKey) {};
    return b;
}

// Feed one block whose two channels hold distinguishable values.
void feedBlock(CaptureSession& session,
               int numSamples,
               int64_t hostSample,
               bool playing,
               float leftValue = 0.25f,
               float rightValue = -0.5f,
               double sampleRate = 48000.0)
{
    juce::AudioBuffer<float> buffer(2, numSamples);
    for (int s = 0; s < numSamples; ++s) {
        buffer.setSample(0, s, leftValue);
        buffer.setSample(1, s, rightValue);
    }
    session.processBlock(buffer, hostSample, sampleRate, playing);
}

CaptureSegment* findCapturing(const CaptureSession& session)
{
    for (const auto& seg : session.testSegments()) {
        if (seg->getState() == SegmentState::Capturing)
            return seg.get();
    }
    return nullptr;
}

CaptureSegment* findById(const CaptureSession& session, uint64_t id)
{
    for (const auto& seg : session.testSegments()) {
        if (seg->contentKey.objectId == id)
            return seg.get();
    }
    return nullptr;
}

const juce::AudioBuffer<float>* publishedAudio(const CaptureSegment& segment)
{
    if (!segment.content)
        return nullptr;
    return segment.content->content().audioBuffer.get();
}

bool testSpanBudgetExhaustionDropsWholeTake()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 2);

    // Tiny span capacity: 2 spans per take. Discontinuities come from gaps in
    // host sample positions (simulated by jumping the host position between blocks).
    session.testSetSpanCapacityOverride(2);

    if (!session.armNewCapture())
        return false;

    feedBlock(session, 512, 0, true);        // span 0
    feedBlock(session, 512, 100000, true);   // span 1
    feedBlock(session, 512, 200000, true);   // budget spent -> latch

    CaptureSegment* capturing = findCapturing(session);
    if (capturing == nullptr)
        return false;
    if (!capturing->spanBudgetExhausted.load(std::memory_order_acquire))
        return false;
    const int spansAtExhaustion = capturing->numSpans.load(std::memory_order_acquire);
    const int64_t maxAtExhaustion = capturing->maxHostSampleExclusive;
    feedBlock(session, 512, 200512, true);
    if (capturing->numSpans.load(std::memory_order_acquire) != spansAtExhaustion
        || capturing->maxHostSampleExclusive != maxAtExhaustion) {
        return false;
    }

    // User stops: an exhausted take must not publish partial data.
    session.stopCapture();

    bool sawPending = false;
    for (auto& seg : session.testSegments()) {
        if (seg->getState() == SegmentState::Pending)
            sawPending = true;
    }
    if (sawPending)
        return false;

    // Model the race where stopCapture changed the state to Pending just before
    // the audio thread published its exhaustion latch.
    capturing->setState(SegmentState::Pending);

    for (int i = 0; i < 8; ++i)
        session.tick();

    for (auto& seg : session.testSegments()) {
        const auto state = seg->getState();
        if (state == SegmentState::Capturing || state == SegmentState::Pending)
            return false;
    }
    if (counters.publishCount != 0)
        return false;  // no partial success result was published

    // Session is idle again; a new arm is possible.
    return session.armNewCapture();
}

bool testLoopRewindKeepsLastWritePerHostSample()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 256, 2);
    if (!session.armNewCapture())
        return false;

    // Two passes over the same 256-sample host range: the later pass must win.
    feedBlock(session, 256, 0, true, 0.25f, -0.5f);
    feedBlock(session, 256, 0, true, 0.75f, 0.125f);

    session.stopCapture();
    session.tick();

    for (auto& seg : session.testSegments()) {
        if (seg->getState() != SegmentState::Processing)
            continue;
        const auto* audio = publishedAudio(*seg);
        if (audio == nullptr || audio->getNumSamples() != 256)
            return false;
        for (int s = 0; s < audio->getNumSamples(); ++s) {
            if (audio->getSample(0, s) != 0.75f || audio->getSample(1, s) != 0.125f)
                return false;
        }
        if (seg->hostStartSample.load(std::memory_order_acquire) != 0
            || seg->hostSampleCount.load(std::memory_order_acquire) != 256)
            return false;
        return counters.publishCount == 1;
    }
    return false;
}

bool testWindowWrapAroundReadWrite()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 256, 2);
    if (!session.armNewCapture())
        return false;

    CaptureSegment* capturing = findCapturing(session);
    if (capturing == nullptr)
        return false;
    const int64_t capacity = static_cast<int64_t>(capturing->capacitySamples);

    // Anchor at host 100, then rewind to host 0 with a 256-sample block. The window
    // offset of host 0 is capacity - 100, so the write wraps 100 tail + 156 head,
    // and the later pass overwrites host 100..199.
    feedBlock(session, 100, 100, true, 0.25f, -0.5f);
    feedBlock(session, 256, 0, true, 0.5f, -0.25f);
    if (capturing->windowOffset(0) != static_cast<int>(capacity - 100))
        return false;

    session.stopCapture();
    session.tick();

    for (auto& seg : session.testSegments()) {
        if (seg->getState() != SegmentState::Processing)
            continue;
        const auto* audio = publishedAudio(*seg);
        if (audio == nullptr || audio->getNumSamples() != 256)
            return false;
        for (int s = 0; s < audio->getNumSamples(); ++s) {
            if (audio->getSample(0, s) != 0.5f || audio->getSample(1, s) != -0.25f)
                return false;
        }
        return seg->hostStartSample.load(std::memory_order_acquire) == 0
            && seg->hostSampleCount.load(std::memory_order_acquire) == 256;
    }
    return false;
}

bool testWindowOverflowEndsTakeAndKeepsWrittenContent()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(1000.0, 1000, 2);
    if (!session.armNewCapture())
        return false;

    CaptureSegment* capturing = findCapturing(session);
    if (capturing == nullptr)
        return false;
    const int64_t capacity = static_cast<int64_t>(capturing->capacitySamples);

    // First block fills part of the window; the second jumps beyond the capacity.
    feedBlock(session, 1000, 0, true, 0.5f, 0.5f, 1000.0);
    feedBlock(session, 1000, capacity + 1, true, 0.9f, 0.9f, 1000.0);
    if (!capturing->windowExhausted.load(std::memory_order_acquire))
        return false;
    if (capturing->numSpans.load(std::memory_order_acquire) != 1)
        return false;

    session.tick();  // ends the take
    session.tick();  // finalizes it

    for (auto& seg : session.testSegments()) {
        if (seg->getState() != SegmentState::Processing)
            continue;
        const auto* audio = publishedAudio(*seg);
        if (audio == nullptr || audio->getNumSamples() != 1000)
            return false;
        if (audio->getSample(0, 0) != 0.5f || audio->getSample(0, 999) != 0.5f)
            return false;
        return seg->hostStartSample.load(std::memory_order_acquire) == 0
            && seg->hostSampleCount.load(std::memory_order_acquire) == 1000;
    }
    return false;
}

bool testDiscontinuityAppendsSpanAndContiguousExtends()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(1000.0, 100, 2);
    session.testSetSpanCapacityOverride(4);
    if (!session.armNewCapture())
        return false;

    feedBlock(session, 100, 0, true, 0.1f, 0.1f, 1000.0);
    feedBlock(session, 100, 100, true, 0.2f, 0.2f, 1000.0);      // contiguous -> extend
    feedBlock(session, 100, 500, true, 0.3f, 0.3f, 1000.0);      // jump -> new span

    CaptureSegment* capturing = findCapturing(session);
    if (capturing == nullptr)
        return false;
    if (capturing->numSpans.load(std::memory_order_acquire) != 2)
        return false;
    if (capturing->spans[0].hostStartSample != 0 || capturing->spans[0].sampleCount != 200)
        return false;
    if (capturing->spans[1].hostStartSample != 500 || capturing->spans[1].sampleCount != 100)
        return false;

    session.stopCapture();
    session.tick();

    int published = 0;
    for (auto& seg : session.testSegments()) {
        if (seg->getState() != SegmentState::Processing)
            continue;
        ++published;
        const auto* audio = publishedAudio(*seg);
        if (audio == nullptr)
            return false;
        const int64_t start = seg->hostStartSample.load(std::memory_order_acquire);
        if (start == 0 && (audio->getNumSamples() != 200 || audio->getSample(0, 199) != 0.2f))
            return false;
        if (start == 500 && (audio->getNumSamples() != 100 || audio->getSample(0, 0) != 0.3f))
            return false;
    }
    return published == 2;
}

// Install one frozen Edited source covering [0, 125) at 1000 Hz.
void installEditedSource(CaptureSession& session, OpenTune::PlaybackReadSource& source)
{
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 125);
    std::fill_n(pcm->getWritePointer(0), 125, 0.75f);
    session.testInjectEditedSegment(0.0, 0.125, 1, pcm, 1000.0);
    const auto& edited = session.testSegments().front();
    source.contentKey = edited->contentKey;
    source.contentSnapshot = edited->content->snapshotContent();
    source.nativeSource = source.contentSnapshot->nativeSource;
    source.canonicalBuffer = source.contentSnapshot->audioBuffer;
    source.canonicalSampleRate = source.contentSnapshot->audioSampleRate;
    source.firstCanonicalSample = source.contentSnapshot->firstCanonicalSample;
    session.refreshPublishedReplacementGeometry();
}

ProcessorBindings replacementBindings(Counters& counters, OpenTune::PlaybackReadSource& source,
                                      int& replacements)
{
    auto bindings = countingBindings(counters);
    bindings.getPlaybackReadSource = [&source](ContentKey key, double,
                                               OpenTune::PlaybackReadSource& out) {
        if (key != source.contentKey)
            return false;
        out = source;
        return true;
    };
    bindings.replaceWithRendered = [&replacements](juce::AudioBuffer<float>& buffer, int start, int count,
                                                   const OpenTune::PlaybackReadSource& frozen,
                                                   int64_t readStart, double, double) {
        ++replacements;
        for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
            buffer.copyFrom(ch, start, *frozen.canonicalBuffer, 0, static_cast<int>(readStart), count);
    };
    return bindings;
}

bool testDryCaptureBeforeReplacement(int declared, int channels, int recorded)
{
    Counters counters;
    int replacements = 0;
    OpenTune::PlaybackReadSource source;
    CaptureSession session(replacementBindings(counters, source, replacements));
    session.prepareToPlay(1000.0, 128, declared);
    installEditedSource(session, source);
    if (!session.armNewCapture())
        return false;

    juce::AudioBuffer<float> buffer(channels, 128);
    const auto dryValue = [](int ch) { return ch == 0 ? 0.25f : ch == 1 ? -0.5f : 0.9f; };
    for (int ch = 0; ch < channels; ++ch) {
        std::fill_n(buffer.getWritePointer(ch), 128, dryValue(ch));
        buffer.setSample(ch, 0, std::numeric_limits<float>::quiet_NaN());
        buffer.setSample(ch, 1, std::numeric_limits<float>::infinity());
        buffer.setSample(ch, 2, -std::numeric_limits<float>::infinity());
    }
    session.processBlock(buffer, 0, 1000.0, true);
    const auto* capturing = findCapturing(session);
    if (!capturing || replacements != 1 || capturing->numSpans.load() != 1
        || capturing->spans[0].hostStartSample != 0 || capturing->spans[0].sampleCount != 128
        || capturing->observedPeak.load() != (recorded == 2 && channels >= 2 ? 0.5f : 0.25f))
        return false;
    const auto key = capturing->contentKey;
    for (int ch = 0; ch < channels; ++ch)
        for (int s = 0; s < 128; ++s)
            if (buffer.getSample(ch, s) != (s < 125 ? 0.75f : dryValue(ch)))
                return false;

    // Pure recording at the right edge must leave host samples untouched.
    buffer.setSample(0, 0, std::numeric_limits<float>::quiet_NaN());
    session.processBlock(buffer, 128, 1000.0, true);
    if (replacements != 1 || !std::isnan(buffer.getSample(0, 0)))
        return false;
    session.processBlock(buffer, 0, 1000.0, false);
    session.tick();
    const auto* finalized = session.findSegmentByContentKey(key);
    if (!finalized || replacements != 1 || finalized->getState() != SegmentState::Processing)
        return false;
    const auto* audio = publishedAudio(*finalized);
    if (!audio || audio->getNumChannels() != recorded || audio->getNumSamples() != 256
        || audio->getSample(0, 128) != 0.0f)
        return false;
    for (int ch = 0; ch < recorded; ++ch)
        for (int s = 0; s < 128; ++s)
            if (audio->getSample(ch, s) != (s < 3 || ch >= channels ? 0.0f : dryValue(ch)))
                return false;
    return true;
}

bool testRejectedCaptureStillPlays()
{
    Counters counters;
    int replacements = 0;
    OpenTune::PlaybackReadSource source;
    CaptureSession session(replacementBindings(counters, source, replacements));
    session.prepareToPlay(1000.0, 64, 1);
    installEditedSource(session, source);
    session.testSetSpanCapacityOverride(1);
    if (!session.armNewCapture())
        return false;
    auto* take = findCapturing(session);
    juce::AudioBuffer<float> empty;
    session.processBlock(empty, 0, 1000.0, true);
    feedBlock(session, 0, 0, true, 0.25f, 0.5f, 1000.0);
    feedBlock(session, 64, -1, true, 0.25f, 0.5f, 1000.0);
    feedBlock(session, 513, 0, true, 0.25f, 0.5f, 1000.0);
    feedBlock(session, 64, 0, false, 0.25f, 0.5f, 1000.0);
    if (!take || take->numSpans.load() != 0 || replacements != 0 || !take->tryAcquireWriter())
        return false;
    feedBlock(session, 64, 0, true, 0.25f, 0.5f, 1000.0);
    take->releaseWriter();
    if (replacements != 1 || take->numSpans.load() != 0)
        return false;

    // No overlap at 125. Rewinding then exhausts the one-span budget.
    feedBlock(session, 64, 125, true, 0.25f, 0.5f, 1000.0);
    feedBlock(session, 64, 0, true, 0.25f, 0.5f, 1000.0);
    feedBlock(session, 64, 0, true, 0.25f, 0.5f, 1000.0);
    if (replacements != 3 || !take->spanBudgetExhausted.load() || take->numSpans.load() != 1)
        return false;
    session.tick();
    if (!session.armNewCapture())
        return false;
    take = findCapturing(session);
    session.prepareToPlay(2000.0, 64, 1);
    feedBlock(session, 64, 0, true, 0.25f, 0.5f, 2000.0);
    if (!take || !take->captureRateMismatch.load() || take->numSpans.load() != 0 || replacements != 4)
        return false;
    session.tick();
    if (!session.armNewCapture())
        return false;
    session.stopCapture();
    feedBlock(session, 64, 0, true, 0.25f, 0.5f, 2000.0);
    session.tick();
    return replacements == 5 && counters.publishCount == 0 && session.testSegments().size() == 1;
}

bool testReclaimWaitsForPublishedViewReaders()
{
    std::mutex gateMutex;
    std::condition_variable gate;
    bool callbackEntered = false;
    bool releaseCallback = false;
    std::atomic<int> retiredCount { 0 };

    OpenTune::PlaybackReadSource source;
    ProcessorBindings bindings;
    bindings.getPlaybackReadSource = [&source](ContentKey key, double,
                                               OpenTune::PlaybackReadSource& out) {
        if (key != source.contentKey || source.contentSnapshot == nullptr)
            return false;
        out = source;
        return true;
    };
    bindings.replaceWithRendered = [&](juce::AudioBuffer<float>&, int, int,
                                       const OpenTune::PlaybackReadSource&,
                                       int64_t, double, double) {
        std::unique_lock<std::mutex> lock(gateMutex);
        if (callbackEntered)
            return;
        callbackEntered = true;
        gate.notify_all();
        gate.wait(lock, [&] { return releaseCallback; });
    };
    bindings.retireSegment = [&](ContentKey) {
        retiredCount.fetch_add(1, std::memory_order_relaxed);
    };

    CaptureSession session(std::move(bindings));
    session.prepareToPlay(48000.0, 512, 2);
    auto audio = std::make_shared<juce::AudioBuffer<float>>(2, 512);
    audio->clear();
    session.testInjectEditedSegment(0.0, 1.0, 1, audio, 48000.0);
    auto* edited = findById(session, 1);
    if (edited == nullptr || !edited->content)
        return false;
    source.contentKey = edited->contentKey;
    source.contentSnapshot = edited->content->snapshotContent();
    source.nativeSource = source.contentSnapshot->nativeSource;
    source.canonicalBuffer = source.contentSnapshot->audioBuffer;
    source.canonicalSampleRate = source.contentSnapshot->audioSampleRate;
    source.firstCanonicalSample = source.contentSnapshot->firstCanonicalSample;
    session.refreshPublishedReplacementGeometry();

    // An empty take is dropped at finalize and parked for reclaim.
    session.armNewCapture();
    session.stopCapture();

    std::thread audioThread([&] {
        juce::AudioBuffer<float> buffer(2, 512);
        buffer.clear();
        session.processBlock(buffer, 0, 48000.0, true);
    });

    bool entered = false;
    {
        std::unique_lock<std::mutex> lock(gateMutex);
        entered = gate.wait_for(lock, std::chrono::seconds(2), [&] { return callbackEntered; });
    }
    if (!entered) {
        {
            std::lock_guard<std::mutex> lock(gateMutex);
            releaseCallback = true;
        }
        gate.notify_all();
        audioThread.join();
        return false;
    }

    for (int i = 0; i < 8; ++i)
        session.tick();
    const bool heldWhileReaderActive = retiredCount.load(std::memory_order_relaxed) == 0;

    {
        std::lock_guard<std::mutex> lock(gateMutex);
        releaseCallback = true;
    }
    gate.notify_all();
    audioThread.join();

    for (int i = 0; i < 8; ++i)
        session.tick();
    return heldWhileReaderActive && retiredCount.load(std::memory_order_relaxed) == 1;
}

bool testEditedStillReplacesPlaybackWhileProcessingDoesNot()
{
    int replaceCalls = 0;
    OpenTune::PlaybackReadSource source;
    ProcessorBindings b;
    b.getPlaybackReadSource = [&source](ContentKey key, double,
                                        OpenTune::PlaybackReadSource& out) {
        if (key != source.contentKey || source.contentSnapshot == nullptr)
            return false;
        out = source;
        return true;
    };
    b.replaceWithRendered = [&](juce::AudioBuffer<float>&, int, int,
                                const OpenTune::PlaybackReadSource&,
                                int64_t, double, double) {
        ++replaceCalls;
    };
    CaptureSession session(std::move(b));
    session.prepareToPlay(48000.0, 512, 2);

    // Edited segment → replacement playback still happens.
    auto audio = std::make_shared<juce::AudioBuffer<float>>(2, 512);
    audio->clear();
    session.testInjectEditedSegment(0.0, 1.0, 1, audio, 48000.0);
    auto* edited = findById(session, 1);
    if (edited == nullptr || !edited->content)
        return false;
    source.contentKey = edited->contentKey;
    source.contentSnapshot = edited->content->snapshotContent();
    source.nativeSource = source.contentSnapshot->nativeSource;
    source.canonicalBuffer = source.contentSnapshot->audioBuffer;
    source.canonicalSampleRate = source.contentSnapshot->audioSampleRate;
    source.firstCanonicalSample = source.contentSnapshot->firstCanonicalSample;
    session.refreshPublishedReplacementGeometry();
    juce::AudioBuffer<float> buffer(2, 512);
    buffer.clear();
    session.processBlock(buffer, 0, 48000.0, true);
    if (replaceCalls == 0)
        return false;

    // Processing segment → no replacement.
    session.testInjectProcessingSegment(2.0, 1.0, 2, nullptr, 48000.0);
    const int before = replaceCalls;
    session.processBlock(buffer, 48000 * 2, 48000.0, true);
    return replaceCalls == before;
}

// replacement 条目按 segment 索引绑定到发布视图：中间的非 Edited 段不会让后续段
// 错位；多个 Edited 段按创建顺序覆盖，结果与旧线性查找逐值相等。
bool testReplacementBoundToSegmentIndex()
{
    OpenTune::PlaybackReadSource sourceFirst;
    OpenTune::PlaybackReadSource sourceProcessing;
    OpenTune::PlaybackReadSource sourceSecond;
    ProcessorBindings b;
    b.getPlaybackReadSource = [&](ContentKey key, double,
                                  OpenTune::PlaybackReadSource& out) {
        if (key.objectId == 1) { out = sourceFirst; return sourceFirst.contentSnapshot != nullptr; }
        if (key.objectId == 2) { out = sourceProcessing; return sourceProcessing.contentSnapshot != nullptr; }
        if (key.objectId == 3) { out = sourceSecond; return sourceSecond.contentSnapshot != nullptr; }
        return false;
    };
    b.replaceWithRendered = [](juce::AudioBuffer<float>& buffer, int start, int count,
                               const OpenTune::PlaybackReadSource& frozen,
                               int64_t readStart, double, double) {
        buffer.copyFrom(0, start, *frozen.canonicalBuffer, 0,
                        static_cast<int>(readStart), count);
    };
    CaptureSession session(std::move(b));
    session.prepareToPlay(1000.0, 128, 1);

    const auto makePcm = [](int samples, float value) {
        auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, samples);
        std::fill_n(pcm->getWritePointer(0), samples, value);
        return pcm;
    };
    session.testInjectEditedSegment(0.0, 0.125, 1, makePcm(125, 0.25f), 1000.0);
    session.testInjectProcessingSegment(0.032, 0.032, 2, makePcm(32, 0.9f), 1000.0);
    session.testInjectEditedSegment(0.032, 0.064, 3, makePcm(64, 0.75f), 1000.0);

    const auto bindSource = [&session](uint64_t id, OpenTune::PlaybackReadSource& source) {
        const auto* seg = findById(session, id);
        if (seg == nullptr || !seg->content)
            return false;
        source.contentKey = seg->contentKey;
        source.contentSnapshot = seg->content->snapshotContent();
        source.nativeSource = source.contentSnapshot->nativeSource;
        source.canonicalBuffer = source.contentSnapshot->audioBuffer;
        source.canonicalSampleRate = source.contentSnapshot->audioSampleRate;
        source.firstCanonicalSample = source.contentSnapshot->firstCanonicalSample;
        return true;
    };
    if (!bindSource(1, sourceFirst) || !bindSource(2, sourceProcessing)
        || !bindSource(3, sourceSecond))
        return false;
    session.refreshPublishedReplacementGeometry();

    juce::AudioBuffer<float> buffer(1, 128);
    for (int s = 0; s < 128; ++s)
        buffer.setSample(0, s, 0.5f);
    session.processBlock(buffer, 0, 1000.0, true);
    for (int s = 0; s < 128; ++s) {
        const float expected = s < 32 ? 0.25f : (s < 96 ? 0.75f : (s < 125 ? 0.25f : 0.5f));
        if (buffer.getSample(0, s) != expected)
            return false;
    }
    return true;
}

bool testStopRequestSurvivesActiveWriter()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(1000.0, 256, 1);

    // A: stop latched while the writer bit is held, retried by tick().
    if (!session.armNewCapture())
        return false;
    feedBlock(session, 256, 0, true, 0.5f, 0.5f, 1000.0);
    CaptureSegment* capturing = findCapturing(session);
    if (capturing == nullptr)
        return false;
    if (!capturing->tryAcquireWriter())
        return false;
    session.stopCapture();
    if (capturing->getState() != SegmentState::Capturing
        || !capturing->stopRequested.load(std::memory_order_acquire))
        return false;
    capturing->releaseWriter();
    session.tick();
    if (capturing->getState() != SegmentState::Processing)
        return false;
    if (capturing->stopRequested.load(std::memory_order_acquire))
        return false;
    const auto* audio = publishedAudio(*capturing);
    if (audio == nullptr || audio->getNumSamples() != 256)
        return false;

    // B: the latch is cleared when a second stop succeeds directly after the
    // writer released, before tick() retries.
    if (!session.armNewCapture())
        return false;
    feedBlock(session, 256, 1000, true, 0.25f, 0.25f, 1000.0);
    capturing = findCapturing(session);
    if (capturing == nullptr)
        return false;
    if (!capturing->tryAcquireWriter())
        return false;
    session.stopCapture();
    if (!capturing->stopRequested.load(std::memory_order_acquire))
        return false;
    capturing->releaseWriter();
    session.stopCapture();
    if (capturing->getState() != SegmentState::Pending
        || capturing->stopRequested.load(std::memory_order_acquire))
        return false;
    session.tick();
    return capturing->getState() == SegmentState::Processing;
}

bool testConcurrentArmStopProcessStress()
{
    CaptureSession session({});
    session.prepareToPlay(48000.0, 256, 2);

    std::atomic<bool> running { true };
    std::atomic<bool> violation { false };

    std::thread audioThread([&] {
        juce::AudioBuffer<float> buffer(2, 256);
        buffer.clear();
        int64_t hostSample = 0;
        while (running.load(std::memory_order_relaxed)) {
            session.processBlock(buffer, hostSample, 48000.0, true);
            hostSample += 256;
        }
    });

    auto checkSnapshot = [&] {
        for (const auto& [state, writer] : session.testStateSnapshot()) {
            if (state == SegmentState::Pending && writer)
                violation.store(true, std::memory_order_relaxed);
        }
    };

    for (int i = 0; i < 200; ++i) {
        session.armNewCapture();
        session.stopCapture();
        session.tick();
        checkSnapshot();
    }

    running.store(false, std::memory_order_relaxed);
    audioThread.join();

    for (int i = 0; i < 8; ++i)
        session.tick();

    if (violation.load(std::memory_order_relaxed))
        return false;
    // After all activity stopped, no Pending segment may hold the writer bit.
    for (const auto& [state, writer] : session.testStateSnapshot()) {
        if (state == SegmentState::Pending && writer)
            return false;
    }
    return true;
}

bool testRetireHappensAfterAudioReadersExitOnce()
{
    std::atomic<int> retiredCount { 0 };

    ProcessorBindings bindings;
    bindings.retireSegment = [&](ContentKey) {
        retiredCount.fetch_add(1, std::memory_order_relaxed);
    };

    CaptureSession session(std::move(bindings));
    session.prepareToPlay(48000.0, 512, 2);
    session.testInjectEditedSegment(0.0, 1.0, 1, nullptr, 48000.0);

    // Empty take → dropped at finalize → its key becomes a retire candidate.
    session.armNewCapture();
    session.stopCapture();

    std::thread audioThread([&] {
        juce::AudioBuffer<float> buffer(2, 512);
        buffer.clear();
        for (int i = 0; i < 20; ++i)
            session.processBlock(buffer, i * 512, 48000.0, true);
    });
    audioThread.join();

    for (int i = 0; i < 8; ++i)
        session.tick();

    if (retiredCount.load(std::memory_order_relaxed) != 1)
        return false;

    // Repeated ticks must not retire again; further processBlock must not crash.
    for (int i = 0; i < 8; ++i)
        session.tick();
    if (retiredCount.load(std::memory_order_relaxed) != 1)
        return false;

    juce::AudioBuffer<float> buffer(2, 512);
    buffer.clear();
    session.processBlock(buffer, 0, 48000.0, true);
    return true;
}

bool testRetirePublishedSegmentAfterReaderExit()
{
    CaptureSession archiveSource({});
    auto audio = std::make_shared<juce::AudioBuffer<float>>(2, 48000);
    audio->clear();
    archiveSource.testInjectEditedSegment(0.0, 1.0, 17, audio, 48000.0);
    const auto segmentArchive = archiveSource.serialize();
    CaptureSession emptySource({});
    const auto emptyArchive = emptySource.serialize();

    std::vector<ContentKey> published;
    std::vector<ContentKey> retired;
    ProcessorBindings bindings;
    bindings.publishPlaybackSource =
        [&](const ContentKey& key, const std::shared_ptr<const OpenTune::EditableContentSnapshot>&) {
            published.push_back(key);
        };
    bindings.retireSegment = [&](ContentKey key) { retired.push_back(key); };

    CaptureSession session(std::move(bindings));
    session.prepareToPlay(48000.0, 512, 2);
    auto reader = session.testHoldPublishedView();
    if (!reader)
        return false;

    for (int i = 0; i < 4; ++i)
        session.refreshPublishedReplacementGeometry();
    const uint64_t countAfterRetiredViews = session.testPublishedViewCount();

    if (!session.deserialize(segmentArchive)
        || session.testPublishedViewCount() != countAfterRetiredViews + 1
        || published.size() != 1
        || published.front().objectId != 17) {
        return false;
    }
    auto segmentReader = session.testHoldPublishedView();
    if (!segmentReader || segmentReader->snapshot.size() != 1
        || segmentReader->snapshot.front()->contentKey.objectId != 17)
        return false;

    if (!session.deserialize(emptyArchive)
        || session.testPublishedViewCount() != countAfterRetiredViews + 2)
        return false;
    const auto emptyReader = session.testHoldPublishedView();
    if (!emptyReader || !emptyReader->snapshot.empty())
        return false;

    session.tick();
    if (!retired.empty())
        return false;

    reader = {};
    segmentReader = {};
    session.tick();
    if (retired.size() != 1 || retired.front().objectId != 17)
        return false;
    for (int i = 0; i < 4; ++i)
        session.tick();
    return retired.size() == 1;
}

bool testPublishCountTracksStructuralChanges()
{
    CaptureSession session({});
    session.prepareToPlay(48000.0, 256, 2);

    const uint64_t base = session.testPublishedViewCount();

    // No structural change: stopCapture / onRenderComplete must not publish.
    session.stopCapture();
    session.onRenderComplete(ContentKey{DomainKind::RegularVST3Capture, 999, 0});
    session.onRenderFailed(ContentKey{DomainKind::RegularVST3Capture, 999, 0}, "no such segment");
    if (session.testPublishedViewCount() != base)
        return false;

    // armNewCapture adds a segment → exactly one publication.
    if (!session.armNewCapture())
        return false;
    if (session.testPublishedViewCount() != base + 1)
        return false;

    // Finalize of the pending take → exactly one more publication (via tick).
    session.stopCapture();
    if (session.testPublishedViewCount() != base + 1)
        return false;
    session.tick();
    session.tick();
    if (session.testPublishedViewCount() != base + 2)
        return false;

    return true;
}

// ── 阶段 2：新 take 覆盖旧段的裁剪/切分测试 ─────────────────────────────

// 构造一份带内容的小 ContentState（48000 Hz）。
OpenTune::ContentState makeContentState(int64_t numSamples,
                                        double sampleRate,
                                        std::function<float(int64_t)> sampleAt,
                                        std::vector<OpenTune::Note> notes = {})
{
    OpenTune::ContentState state;
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, static_cast<int>(numSamples));
    for (int64_t s = 0; s < numSamples; ++s)
        pcm->setSample(0, static_cast<int>(s), sampleAt(s));
    state.audioBuffer = pcm;
    state.sampleRate = sampleRate;
    state.notes = std::move(notes);
    return state;
}

// 运行一次 arm → feed → stop → tick(twice)，返回 finalize 后 Processing 新段指针集合。
void runTake(CaptureSession& session, int64_t hostStart, int numSamples, float value, double sr)
{
    if (!session.armNewCapture())
        return;
    juce::AudioBuffer<float> buffer(1, numSamples);
    for (int s = 0; s < numSamples; ++s)
        buffer.setSample(0, s, value);
    session.processBlock(buffer, hostStart, sr, true);
    session.stopCapture();
    session.tick();
    session.tick();
}

bool testNewTakeFullyCoversOldEditedSegment()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 1);

    auto state = makeContentState(64, 48000.0, [](int64_t s) { return 0.25f + static_cast<float>(s) * 0.001f; });
    const uint64_t oldId = session.testInjectSegment(std::move(state), SegmentState::Edited,
                                                     0.0, 64.0 / 48000.0, 1, 48000.0);

    runTake(session, 0, 64, 0.9f, 48000.0);

    for (const auto& seg : session.testSegments()) {
        if (seg->contentKey.objectId == oldId)
            return false;  // 旧段必须被移除
    }
    bool sawNew = false;
    for (const auto& seg : session.testSegments()) {
        if (seg->getState() == SegmentState::Processing
            && seg->hostStartSample.load(std::memory_order_acquire) == 0
            && seg->hostSampleCount.load(std::memory_order_acquire) == 64)
            sawNew = true;
    }
    return sawNew;
}

bool testNewTakeCoversOldSegmentHead()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 1);

    // 旧段 [0, 128)，覆盖头部 [0, 64) → 保留尾部 [64, 128)。
    auto note = OpenTune::Note{};
    note.startTime = 0.0;
    note.endTime = 128.0 / 48000.0;
    auto state = makeContentState(128, 48000.0,
                                  [](int64_t s) { return static_cast<float>(s) * 0.001f; },
                                  {note});
    const uint64_t oldId = session.testInjectSegment(std::move(state), SegmentState::Edited,
                                                     0.0, 128.0 / 48000.0, 1, 48000.0);

    runTake(session, 0, 64, 0.9f, 48000.0);

    for (const auto& seg : session.testSegments()) {
        if (seg->contentKey.objectId == oldId)
            return false;
        if (seg->getState() != SegmentState::Edited)
            continue;
        const int64_t start = seg->hostStartSample.load(std::memory_order_acquire);
        const int64_t count = seg->hostSampleCount.load(std::memory_order_acquire);
        if (start != 64 || count != 64)
            continue;
        const auto* audio = publishedAudio(*seg);
        if (audio == nullptr || audio->getNumSamples() != 64)
            return false;
        // 音频样本值：host 样本 64 → 原 buffer offset 64。
        if (std::abs(audio->getSample(0, 0) - 0.064f) > 1e-4f
            || std::abs(audio->getSample(0, 63) - 0.127f) > 1e-4f)
            return false;
        // notes 时间平移到 0 起点。
        for (const auto& n : seg->content->content().notes) {
            if (n.startTime < -1e-6 || n.endTime > 64.0 / 48000.0 + 1e-6)
                return false;
        }
        if (seg->content->content().notes.empty())
            return false;
        return true;
    }
    return false;
}

bool testNewTakeCoversOldSegmentTail()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 1);

    // 旧段 [0, 128)，覆盖尾部 [64, 128) → 保留头部 [0, 64)。
    auto state = makeContentState(128, 48000.0,
                                  [](int64_t s) { return static_cast<float>(s) * 0.001f; });
    const uint64_t oldId = session.testInjectSegment(std::move(state), SegmentState::Edited,
                                                     0.0, 128.0 / 48000.0, 1, 48000.0);

    runTake(session, 64, 64, 0.9f, 48000.0);

    for (const auto& seg : session.testSegments()) {
        if (seg->contentKey.objectId == oldId)
            return false;
        if (seg->getState() != SegmentState::Edited)
            continue;
        const int64_t start = seg->hostStartSample.load(std::memory_order_acquire);
        const int64_t count = seg->hostSampleCount.load(std::memory_order_acquire);
        if (start != 0 || count != 64)
            continue;
        const auto* audio = publishedAudio(*seg);
        if (audio == nullptr || audio->getNumSamples() != 64)
            return false;
        if (std::abs(audio->getSample(0, 0) - 0.0f) > 1e-6f
            || std::abs(audio->getSample(0, 63) - 0.063f) > 1e-4f)
            return false;
        return true;
    }
    return false;
}

bool testNewTakeSplitsOldSegmentInMiddle()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 1);

    // 旧段 [0, 192)，新 take 覆盖中间 [64, 128) → 左 [0,64) + 右 [128,192)。
    auto state = makeContentState(192, 48000.0,
                                  [](int64_t s) { return static_cast<float>(s) * 0.001f; });
    const uint64_t oldId = session.testInjectSegment(std::move(state), SegmentState::Edited,
                                                     0.0, 192.0 / 48000.0, 1, 48000.0);

    runTake(session, 64, 64, 0.9f, 48000.0);

    int pieces = 0;
    for (const auto& seg : session.testSegments()) {
        if (seg->contentKey.objectId == oldId)
            return false;
        if (seg->getState() != SegmentState::Edited)
            continue;
        const int64_t start = seg->hostStartSample.load(std::memory_order_acquire);
        const int64_t count = seg->hostSampleCount.load(std::memory_order_acquire);
        if (start == 0 && count == 64)
            ++pieces;
        else if (start == 128 && count == 64)
            ++pieces;
    }
    return pieces == 2;
}

bool testProcessingWithCurveCallbacksDiscardOldKey()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 1);

    // 旧 Processing 段 [0,128) 带切片曲线 → 覆盖头部后新片段保持 Processing 并 requestFullRender。
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(64);
    curve->setSampleRate(48000.0);
    curve->setOriginalF0(std::vector<float>(128, 220.0f));
    auto state = makeContentState(128, 48000.0,
                                  [](int64_t s) { return static_cast<float>(s) * 0.001f; });
    state.analysis.pitchCurve = curve;
    state.analysis.setOriginalF0State(OpenTune::OriginalF0State::Ready);
    const uint64_t oldId = session.testInjectSegment(std::move(state), SegmentState::Processing,
                                                     0.0, 128.0 / 48000.0, 1, 48000.0);

    runTake(session, 0, 64, 0.9f, 48000.0);

    // 找到保留尾部的 Processing 新片段。
    CaptureSegment* kept = nullptr;
    for (auto& seg : session.testSegments()) {
        if (seg->contentKey.objectId == oldId)
            return false;
        if (seg->getState() == SegmentState::Processing
            && seg->hostStartSample.load(std::memory_order_acquire) == 64)
            kept = seg.get();
    }
    if (kept == nullptr)
        return false;

    // 新 key 正常完成 F0 提交后 tick 推进。
    const int fullRenderAfterTrim = counters.fullRender;
    auto committed = std::make_shared<OpenTune::PitchCurve>();
    committed->setHopSize(64);
    committed->setSampleRate(48000.0);
    committed->setOriginalF0(std::vector<float>(64, 220.0f));
    if (!session.commitSegmentF0Result(kept->contentKey, committed, OpenTune::OriginalF0State::Ready))
        return false;
    session.tick();

    return fullRenderAfterTrim > 0 && counters.fullRender == fullRenderAfterTrim
        && kept->getState() != SegmentState::Failed;
}

bool testProcessingWithoutCurveRefreshesNewKey()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 1);

    // 旧 Processing 段 [0,128) 无曲线 → 新片段 refreshSegment。
    auto state = makeContentState(128, 48000.0,
                                  [](int64_t s) { return static_cast<float>(s) * 0.001f; });
    state.analysis.setOriginalF0State(OpenTune::OriginalF0State::Extracting);
    const uint64_t oldId = session.testInjectSegment(std::move(state), SegmentState::Processing,
                                                     0.0, 128.0 / 48000.0, 1, 48000.0);

    runTake(session, 0, 64, 0.9f, 48000.0);

    int refreshTargetIds = 0;
    for (auto& seg : session.testSegments()) {
        if (seg->contentKey.objectId == oldId)
            return false;
        if (seg->getState() == SegmentState::Processing
            && counters.publishPerId.count(seg->contentKey.objectId) > 0)
            ++refreshTargetIds;
    }
    return counters.refresh > 0 && refreshTargetIds > 0;
}

bool testTrimmedSegmentSerializeRoundTrip()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 1);

    // 旧段 [0,128)，覆盖头部 [0,64) → 尾片段 [64,128)。
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(1);
    curve->setSampleRate(48000.0);
    curve->setOriginalF0(std::vector<float>(128, 220.0f));
    OpenTune::PitchCorrectionSegment correction;
    correction.startFrame = 0;
    correction.endFrame = 128;
    correction.f0Data.resize(128);
    for (int i = 0; i < 128; ++i)
        correction.f0Data[static_cast<size_t>(i)] = 100.0f + static_cast<float>(i);
    curve->replaceCorrectionSegments({correction});

    auto state = makeContentState(128, 48000.0,
                                  [](int64_t s) { return static_cast<float>(s) * 0.001f; });
    state.analysis.pitchCurve = curve;
    state.analysis.setOriginalF0State(OpenTune::OriginalF0State::Ready);
    session.testInjectSegment(std::move(state), SegmentState::Edited,
                              0.0, 128.0 / 48000.0, 1, 48000.0);
    runTake(session, 0, 64, 0.9f, 48000.0);

    const CaptureSegment* kept = nullptr;
    for (auto& seg : session.testSegments()) {
        if (seg->getState() == SegmentState::Edited
            && seg->hostStartSample.load(std::memory_order_acquire) == 64)
            kept = seg.get();
    }
    if (kept == nullptr)
        return false;

    const auto block = session.serialize();
    CaptureSession restored(countingBindings(counters));
    restored.prepareToPlay(48000.0, 512, 1);
    if (!restored.deserialize(block))
        return false;

    for (auto& seg : restored.testSegments()) {
        if (seg->hostStartSample.load(std::memory_order_acquire) != 64)
            continue;
        const auto* audio = publishedAudio(*seg);
        if (audio == nullptr || audio->getNumSamples() != 64)
            return false;
        if (seg->hostSampleCount.load(std::memory_order_acquire) != 64)
            return false;

        // 切片曲线必须随 v14 归档往返一致。
        const auto& restoredCurve = seg->content->content().analysis.pitchCurve;
        if (restoredCurve == nullptr)
            return false;
        const auto segments = restoredCurve->getSnapshot()->getCorrectionSegments();
        if (segments.size() != 1)
            return false;
        const auto& restoredSegment = segments.front();
        if (restoredSegment.startFrame != 0 || restoredSegment.endFrame != 64)
            return false;
        if (restoredSegment.f0Data.size() != 64)
            return false;
        return restoredSegment.f0Data.front() == 164.0f
            && restoredSegment.f0Data.back() == 227.0f;
    }
    return false;
}

bool testActiveDisplayFollowsTrimmedPiece()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 1);

    // 旧 Edited 段 [0,128) 是 activeDisplay；覆盖尾部后 activeDisplay 指向保留的头部片段。
    auto state = makeContentState(128, 48000.0,
                                  [](int64_t s) { return static_cast<float>(s) * 0.001f; });
    session.testInjectSegment(std::move(state), SegmentState::Edited,
                              0.0, 128.0 / 48000.0, 1, 48000.0);
    runTake(session, 64, 64, 0.9f, 48000.0);

    // 回退语义：活动显示片段指向保留的头部片段，起点仍为 0。
    const auto activeId = session.getActiveDisplaySegmentId();
    for (const auto& info : session.listEditedSegments())
        if (info.contentKey.objectId == activeId)
            return info.T_start == 0.0;
    return false;
}

bool testApplyExternalEditCombinesAllOwners()
{
    Counters counters;
    CaptureSession session(countingBindings(counters));
    session.prepareToPlay(48000.0, 512, 1);

    const int64_t numSamples = 128;
    auto state = makeContentState(numSamples, 48000.0,
                                  [](int64_t s) { return static_cast<float>(s) * 0.001f; });
    state.analysis.setOriginalF0State(OpenTune::OriginalF0State::Extracting);
    const uint64_t id = session.testInjectSegment(std::move(state), SegmentState::Edited,
                                                  0.0, static_cast<double>(numSamples) / 48000.0,
                                                  1, 48000.0);
    CaptureSegment* seg = findById(session, id);
    if (seg == nullptr || !seg->content)
        return false;
    const ContentKey key = seg->contentKey;

    // External edit document payload: curve with usable Original F0 + correction segments,
    // notes, pitch-shift settings, volume envelope.
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(1);
    curve->setSampleRate(48000.0);
    curve->setOriginalF0(std::vector<float>(static_cast<size_t>(numSamples), 220.0f));
    OpenTune::PitchCorrectionSegment correction;
    correction.startFrame = 0;
    correction.endFrame = numSamples;
    correction.f0Data.assign(static_cast<size_t>(numSamples), 110.0f);
    curve->replaceCorrectionSegments({correction});

    std::vector<OpenTune::Note> notes;
    OpenTune::Note note;
    note.startTime = 0.0;
    note.endTime = static_cast<double>(numSamples) / 48000.0;
    note.pitch = 69.0f;
    notes.push_back(note);

    OpenTune::AutomationLane envelope;
    envelope = OpenTune::AutomationLane::fromSnapshot({OpenTune::AutomationPoint{0.0, -6.0f}});

    const OpenTune::PitchShiftSettings shiftSettings{2, 50};
    const auto preCurve = seg->content->content().analysis.pitchCurve;
    if (!session.applyExternalEdit(key, notes, curve, envelope, shiftSettings))
        return false;

    const auto& content = seg->content->content();
    // Notes replaced.
    if (content.notes.size() != 1 || std::abs(content.notes.front().pitch - 69.0f) > 1e-5f)
        return false;
    // Curve + Ready Original F0 applied (was Extracting before).
    if (content.analysis.pitchCurve == nullptr || preCurve == content.analysis.pitchCurve)
        return false;
    if (content.analysis.originalF0State != OpenTune::OriginalF0State::Ready)
        return false;
    // Correction segments from the curve are present.
    const auto segments = content.analysis.pitchCurve->getSnapshot()->getCorrectionSegments();
    if (segments.size() != 1 || segments.front().f0Data.front() != 110.0f)
        return false;
    // Pitch-shift settings written.
    if (!(content.pitchShiftSettings == shiftSettings))
        return false;
    // Envelope applied; note outputGainDb derived from the new envelope.
    if (std::abs(content.notes.front().outputGainDb - (-6.0f)) > 1e-4f)
        return false;

    // Invalid key: returns false and leaves existing content untouched.
    ContentKey bogus;
    bogus.domainKind = DomainKind::RegularVST3Capture;
    bogus.objectId = 0xdeadbeef;
    const auto revisionBefore = content.contentRevision;
    const auto notesRevisionBefore = content.notesRevision;
    if (session.applyExternalEdit(bogus, notes, curve, envelope, shiftSettings))
        return false;
    if (seg->content->content().contentRevision != revisionBefore
        || seg->content->content().notesRevision != notesRevisionBefore
        || seg->content->content().notes.size() != 1)
        return false;
    return true;
}

// Event-driven advance: audio latches / stopCapture wake exactly once, and the
// message-thread tick that consumes the latch produces the same taken content.
bool testEventDrivenLatchAndStopWakes()
{
    Counters counters;
    std::atomic<int> wakes{0};
    ProcessorBindings bindings = countingBindings(counters);
    bindings.requestAdvance = [&wakes] { wakes.fetch_add(1, std::memory_order_relaxed); };
    CaptureSession session(std::move(bindings));
    session.prepareToPlay(48000.0, 256, 2);
    if (!session.armNewCapture() || wakes.load() != 0)
        return false;

    // Rewind overlap: last write per host sample wins after event-driven stop.
    feedBlock(session, 256, 0, true, 0.25f, -0.5f);
    feedBlock(session, 256, 0, true, 0.75f, 0.125f);
    const int publishesAfterArm = counters.publishCount;
    session.stopCapture();
    if (wakes.load() != 1)
        return false;  // successful stop wakes once
    if (counters.publishCount != publishesAfterArm)
        return false;  // stopCapture transitions; tick publishes
    session.stopCapture();
    if (wakes.load() != 1)
        return false;  // idle stop does not signal

    session.tick();
    CaptureSegment* seg = nullptr;
    for (auto& candidate : session.testSegments()) {
        if (candidate->getState() == SegmentState::Processing)
            seg = candidate.get();
    }
    if (seg == nullptr || !seg->content)
        return false;
    const ContentKey key = seg->contentKey;
    const auto* audio = publishedAudio(*seg);
    if (audio == nullptr || audio->getNumSamples() != 256)
        return false;
    for (int s = 0; s < audio->getNumSamples(); ++s) {
        if (audio->getSample(0, s) != 0.75f || audio->getSample(1, s) != 0.125f)
            return false;
    }
    const int publishesAfterFinalize = counters.publishCount;
    if (publishesAfterFinalize <= publishesAfterArm)
        return false;

    // Render completion event moves Processing -> Edited without a timer.
    session.onRenderComplete(key);
    seg = findById(session, key.objectId);
    if (seg == nullptr || seg->getState() != SegmentState::Edited)
        return false;

    // Host sample-rate change latches once (writer released first) and tick ends the take.
    wakes.store(0);
    if (!session.armNewCapture())
        return false;
    feedBlock(session, 256, 10000, true, 0.5f, 0.5f, 48000.0);
    feedBlock(session, 256, 10256, true, 0.5f, 0.5f, 44100.0);
    if (wakes.load() != 1)
        return false;
    feedBlock(session, 256, 10512, true, 0.5f, 0.5f, 44100.0);
    if (wakes.load() != 1)
        return false;
    session.tick();
    for (auto& candidate : session.testSegments()) {
        if (candidate->getState() == SegmentState::Capturing
            || candidate->getState() == SegmentState::Pending)
            return false;
    }

    // Host stop transition latches once without any timer.
    wakes.store(0);
    if (!session.armNewCapture())
        return false;
    feedBlock(session, 256, 20000, true, 0.5f, 0.5f, 48000.0);
    feedBlock(session, 256, 20256, false, 0.5f, 0.5f, 48000.0);
    if (wakes.load() != 1)
        return false;
    feedBlock(session, 256, 20512, false, 0.5f, 0.5f, 48000.0);
    if (wakes.load() != 1)
        return false;
    session.tick();
    for (auto& candidate : session.testSegments()) {
        if (candidate->getState() == SegmentState::Capturing
            || candidate->getState() == SegmentState::Pending)
            return false;
    }

    // Zero-sample stop block still latches the host stop transition before any
    // buffer-size early return; a later stop block must not signal again.
    wakes.store(0);
    if (!session.armNewCapture())
        return false;
    feedBlock(session, 256, 30000, true, 0.5f, 0.5f, 48000.0);
    juce::AudioBuffer<float> emptyStop(2, 0);
    session.processBlock(emptyStop, 30256, 48000.0, false);
    if (wakes.load() != 1)
        return false;
    feedBlock(session, 256, 30256, false, 0.5f, 0.5f, 48000.0);
    if (wakes.load() != 1)
        return false;
    session.tick();
    for (auto& candidate : session.testSegments()) {
        if (candidate->getState() == SegmentState::Capturing
            || candidate->getState() == SegmentState::Pending)
            return false;
    }

    // Span budget exhaustion latches once; stopCapture on the exhausted take does not signal.
    Counters budgetCounters;
    std::atomic<int> budgetWakes{0};
    ProcessorBindings budgetBindings = countingBindings(budgetCounters);
    budgetBindings.requestAdvance = [&budgetWakes] { budgetWakes.fetch_add(1, std::memory_order_relaxed); };
    CaptureSession budgetSession(std::move(budgetBindings));
    budgetSession.prepareToPlay(48000.0, 512, 2);
    budgetSession.testSetSpanCapacityOverride(2);
    if (!budgetSession.armNewCapture())
        return false;
    feedBlock(budgetSession, 512, 0, true);
    feedBlock(budgetSession, 512, 100000, true);
    feedBlock(budgetSession, 512, 200000, true);
    if (budgetWakes.load() != 1)
        return false;
    feedBlock(budgetSession, 512, 200512, true);
    budgetSession.stopCapture();
    if (budgetWakes.load() != 1)
        return false;
    budgetSession.tick();
    for (auto& candidate : budgetSession.testSegments()) {
        if (candidate->getState() == SegmentState::Capturing
            || candidate->getState() == SegmentState::Pending)
            return false;
    }
    return budgetCounters.publishCount == 0;
}

// ─── E5 旧 timerCallback oracle ────────────────────────────────────────────
// 旧实现原样（git 1c57cb7f^ Source/PluginProcessor.cpp:3117-3133）：
//   void OpenTuneAudioProcessor::syncProcessorTimer()
//   {
//       const bool shouldRun = (captureSession_ != nullptr) || externalEditSessionActive();
//       if (shouldRun && !isTimerRunning()) startTimerHz(30);
//       else if (!shouldRun && isTimerRunning()) stopTimer();
//   }
//   void OpenTuneAudioProcessor::timerCallback()
//   {
//       collectPlaybackSnapshots();
//       if (auto* session = getCaptureSession())
//           session->tick();
//       pollReturnedExternalEdit();
//   }
// 30Hz timer 每周期无条件推进采集会话，不依赖 latch；collectPlaybackSnapshots() 只发布
// 播放快照，pollReturnedExternalEdit() 只处理外部编辑返回，二者都不进入 CaptureSession，
// 所以逐值对拍只保留旧回调里“存在会话即 tick()”的控制流。
void legacyVst3TimerCallbackTick(CaptureSession* session)
{
    if (auto* captureSession = session)
        captureSession->tick();
}

struct CaptureObservation
{
    struct Segment
    {
        ContentKey key;
        SegmentState state = SegmentState::Pending;
        int64_t hostStart = 0;
        int64_t hostSampleCount = 0;
        std::vector<float> channel0;
        std::vector<float> channel1;

        bool operator==(const Segment& rhs) const
        {
            return key == rhs.key && state == rhs.state && hostStart == rhs.hostStart
                && hostSampleCount == rhs.hostSampleCount && channel0 == rhs.channel0
                && channel1 == rhs.channel1;
        }
    };

    std::vector<Segment> segments;
    std::vector<std::pair<ContentKey, bool>> publishedReplacements;

    bool operator==(const CaptureObservation& rhs) const
    {
        return segments == rhs.segments && publishedReplacements == rhs.publishedReplacements;
    }
};

CaptureObservation observeCapture(const CaptureSession& session)
{
    CaptureObservation observation;
    for (const auto& seg : session.testSegments()) {
        CaptureObservation::Segment item;
        item.key = seg->contentKey;
        item.state = seg->getState();
        item.hostStart = seg->hostStartSample.load(std::memory_order_acquire);
        item.hostSampleCount = seg->hostSampleCount.load(std::memory_order_acquire);
        if (seg->content) {
            const auto& buffer = seg->content->content().audioBuffer;
            if (buffer != nullptr) {
                if (buffer->getNumChannels() > 0)
                    item.channel0.assign(buffer->getReadPointer(0),
                                         buffer->getReadPointer(0) + buffer->getNumSamples());
                if (buffer->getNumChannels() > 1)
                    item.channel1.assign(buffer->getReadPointer(1),
                                         buffer->getReadPointer(1) + buffer->getNumSamples());
            }
        }
        observation.segments.push_back(std::move(item));
    }

    auto reader = session.testHoldPublishedView();
    if (reader) {
        for (size_t i = 0; i < reader->snapshot.size(); ++i)
            observation.publishedReplacements.emplace_back(
                reader->snapshot[i]->contentKey, reader->replacements[i].has_value());
    }
    return observation;
}

// 旧 30Hz timer 的无条件 tick 与新事件推进（latch -> requestAdvance -> 阻塞唤醒线程
// -> 消息线程 tick）逐值对拍：旧实现驱动期望，覆盖播放中 / 停止 / 后台处理中 /
// 渲染完成 / 采样率变化 / 零样本停止块 / 预算耗尽。
bool testLegacyTimerCallbackOracleMatchesEventAdvance()
{
    Counters oracleCounters;
    Counters eventCounters;
    ProcessorBindings oracleBindings = countingBindings(oracleCounters);
    ProcessorBindings eventBindings = countingBindings(eventCounters);

    std::atomic<bool> advancePending{false};
    std::atomic<int> eventWakes{0};
    eventBindings.requestAdvance = [&] {
        advancePending.store(true, std::memory_order_release);
        eventWakes.fetch_add(1, std::memory_order_relaxed);
    };

    CaptureSession oracleSession(std::move(oracleBindings));
    CaptureSession eventSession(std::move(eventBindings));
    oracleSession.prepareToPlay(48000.0, 256, 2);
    eventSession.prepareToPlay(48000.0, 256, 2);

    // 旧路径：每个 30Hz 周期无条件运行旧 timerCallback 的采集分支。
    // 新路径：requestAdvance 只置位推进事件；真实插件由 CaptureAdvanceWake 阻塞线程唤醒后
    // 经 scheduleCaptureAdvanceOnMessageThread() 投递回消息线程，这里在消息线程消费事件并 tick。
    const auto deliverMessageThreadAdvance = [&] {
        if (advancePending.exchange(false, std::memory_order_acq_rel))
            eventSession.tick();
    };
    const auto periodicTick = [&] {
        legacyVst3TimerCallbackTick(&oracleSession);
        deliverMessageThreadAdvance();
    };
    const auto observationsMatch = [&] {
        return observeCapture(oracleSession) == observeCapture(eventSession)
            && oracleCounters.publishCount == eventCounters.publishCount;
    };
    const auto armBoth = [&] { return oracleSession.armNewCapture() && eventSession.armNewCapture(); };
    const auto feedBoth = [&](int numSamples, int64_t hostSample, bool playing,
                              float left, float right, double rate = 48000.0) {
        feedBlock(oracleSession, numSamples, hostSample, playing, left, right, rate);
        feedBlock(eventSession, numSamples, hostSample, playing, left, right, rate);
    };

    // 1) 播放中：无 latch，新路径每周期无 tick；旧路径无条件 tick，二者一致。
    if (!armBoth())
        return false;
    for (int i = 0; i < 4; ++i) {
        feedBoth(256, i * 256, true, 0.25f + 0.1f * i, -0.5f - 0.05f * i);
        periodicTick();
    }
    if (eventWakes.load() != 0 || !observationsMatch())
        return false;

    // 2) 宿主停止：latch 只唤醒一次；tick 后新路径与旧周期逐值一致。
    feedBoth(256, 1024, false, 0.75f, 0.125f);
    if (eventWakes.load() != 1 || !observationsMatch())
        return false;
    periodicTick();
    if (!observationsMatch())
        return false;
    feedBoth(256, 1280, false, 0.5f, 0.5f);
    if (eventWakes.load() != 1)
        return false;
    periodicTick();
    if (!observationsMatch())
        return false;

    // 3) 渲染完成：真实插件在 onRenderComplete 后调用 scheduleCaptureAdvanceOnMessageThread()
    //    投递消息线程事件（不是音频线程直接 tick）；这里置位同一推进事件后由消息线程消费。
    ContentKey completedKey;
    for (const auto& seg : oracleSession.testSegments()) {
        if (seg->getState() == SegmentState::Processing)
            completedKey = seg->contentKey;
    }
    if (!completedKey.isValid())
        return false;
    oracleSession.onRenderComplete(completedKey);
    eventSession.onRenderComplete(completedKey);
    advancePending.store(true, std::memory_order_release);
    periodicTick();
    if (!observationsMatch())
        return false;
    bool edited = false;
    for (const auto& seg : oracleSession.testSegments())
        edited = edited || seg->getState() == SegmentState::Edited;
    if (!edited)
        return false;

    // 4) 后台处理中：用户停止先进入 Pending，下一次 tick 才 finalize。
    if (!armBoth())
        return false;
    eventWakes.store(0);
    feedBoth(256, 5000, true, 0.25f, -0.25f);
    periodicTick();
    if (!observationsMatch())
        return false;
    oracleSession.stopCapture();
    eventSession.stopCapture();
    if (eventWakes.load() != 1 || !observationsMatch())
        return false;
    periodicTick();
    if (!observationsMatch())
        return false;

    // 5) 采样率变化：latch 一次，tick 结束 take。
    if (!armBoth())
        return false;
    eventWakes.store(0);
    feedBoth(256, 10000, true, 0.5f, 0.5f, 48000.0);
    feedBoth(256, 10256, true, 0.5f, 0.5f, 44100.0);
    if (eventWakes.load() != 1)
        return false;
    periodicTick();
    if (!observationsMatch())
        return false;
    feedBoth(256, 10512, true, 0.5f, 0.5f, 44100.0);
    if (eventWakes.load() != 1)
        return false;

    // 6) 零样本宿主停止块：tick 前先 latch，一次且后续停止块不再唤醒。
    if (!armBoth())
        return false;
    eventWakes.store(0);
    feedBoth(256, 20000, true, 0.25f, -0.5f);
    {
        juce::AudioBuffer<float> emptyStop(2, 0);
        oracleSession.processBlock(emptyStop, 20256, 48000.0, false);
        eventSession.processBlock(emptyStop, 20256, 48000.0, false);
    }
    if (eventWakes.load() != 1)
        return false;
    feedBoth(256, 20256, false, 0.5f, 0.5f);
    if (eventWakes.load() != 1)
        return false;
    periodicTick();
    if (!observationsMatch())
        return false;

    // 7) 预算耗尽：latch 一次，整段丢弃，旧周期与新推进结果一致。
    oracleSession.testSetSpanCapacityOverride(2);
    eventSession.testSetSpanCapacityOverride(2);
    if (!armBoth())
        return false;
    eventWakes.store(0);
    feedBoth(256, 30000, true, 0.5f, 0.5f);
    feedBoth(256, 130000, true, 0.5f, 0.5f);
    feedBoth(256, 230000, true, 0.5f, 0.5f);
    if (eventWakes.load() != 1)
        return false;
    periodicTick();
    if (!observationsMatch())
        return false;
    oracleSession.stopCapture();
    eventSession.stopCapture();
    if (eventWakes.load() != 1)
        return false;
    periodicTick();
    return observationsMatch();
}

// ─── E2 旧 contentKey 线性查找 oracle ───────────────────────────────────────
// 旧实现原样（git 1c57cb7f^ Source/Plugin/Capture/CaptureSession.cpp:295-337）：
//   if (!bindings_.replaceWithRendered || view->replacements.empty())
//       return;
//   for (auto* seg : view->snapshot) {
//       if (seg->getState() != SegmentState::Edited)
//           continue;
//       const SegmentsView::Replacement* replacement = nullptr;
//       for (const auto& entry : view->replacements) {
//           if (entry.contentKey == seg->contentKey) {
//               replacement = &entry;
//               break;
//           }
//       }
//       if (replacement == nullptr || replacement->placement.playbackRate != hostSampleRate)
//           continue;
//       ... 区间求交、replaceWithRendered ...
//   }
// 旧视图的 replacements 是带 contentKey 的扁平条目：发布时不按状态过滤，因此 Processing
// 等有来源的段也会出现在条目里，由旧查找逐个按 key 命中；新实现改为 snapshot 同索引槽位。
struct LegacyReplacementEntry
{
    ContentKey contentKey;
    OpenTune::Capture::SegmentsView::Replacement replacement;
};

void legacyApplyReplacementPass(const OpenTune::Capture::SegmentsView& view,
                                const std::vector<LegacyReplacementEntry>& entries,
                                juce::AudioBuffer<float>& buffer,
                                int64_t blockStart,
                                int64_t blockEnd,
                                double hostSampleRate,
                                const std::function<void(juce::AudioBuffer<float>&, int, int,
                                                         const OpenTune::PlaybackReadSource&,
                                                         int64_t, double, double)>& renderReplacement)
{
    if (entries.empty())
        return;

    for (auto* seg : view.snapshot) {
        if (seg->getState() != SegmentState::Edited)
            continue;

        const LegacyReplacementEntry* replacement = nullptr;
        for (const auto& entry : entries) {
            if (entry.contentKey == seg->contentKey) {
                replacement = &entry;
                break;
            }
        }
        if (replacement == nullptr
            || replacement->replacement.placement.playbackRate != hostSampleRate)
            continue;

        const auto overlap = OpenTune::PlaybackSampleGeometry::intersect(
            OpenTune::PlaybackSampleGeometry::hostPlaybackSpan(
                replacement->replacement.placement),
            {blockStart, blockEnd});
        if (overlap.empty())
            continue;

        const int destStart = static_cast<int>(overlap.begin - blockStart);
        const int overlapNumSamples = static_cast<int>(overlap.end - overlap.begin);
        const int64_t readStartSample =
            overlap.begin - replacement->replacement.placement.offsetSamples;
        const double outputStartSeconds = replacement->replacement.outputAnchorSeconds
            + OpenTune::TimeCoordinate::samplesToSeconds(
                overlap.begin - replacement->replacement.placement.playbackBeginSample,
                hostSampleRate);
        renderReplacement(buffer, destStart, overlapNumSamples, replacement->replacement.source,
                          readStartSample, outputStartSeconds, hostSampleRate);
    }
}

bool testReplacementIndexMatchesLinearKeyLookupOracle()
{
    OpenTune::PlaybackReadSource sourceFirst;
    OpenTune::PlaybackReadSource sourceProcessing;
    OpenTune::PlaybackReadSource sourceSecond;
    OpenTune::PlaybackReadSource sourceLast;

    const auto renderReplacement = [](juce::AudioBuffer<float>& buffer, int start, int count,
                                      const OpenTune::PlaybackReadSource& frozen,
                                      int64_t readStart, double, double) {
        buffer.copyFrom(0, start, *frozen.canonicalBuffer, 0,
                        static_cast<int>(readStart), count);
    };

    ProcessorBindings b;
    b.getPlaybackReadSource = [&](ContentKey key, double,
                                  OpenTune::PlaybackReadSource& out) {
        if (key.objectId == 1) { out = sourceFirst; return sourceFirst.contentSnapshot != nullptr; }
        if (key.objectId == 2) { out = sourceProcessing; return sourceProcessing.contentSnapshot != nullptr; }
        if (key.objectId == 3) { out = sourceSecond; return sourceSecond.contentSnapshot != nullptr; }
        if (key.objectId == 5) { out = sourceLast; return sourceLast.contentSnapshot != nullptr; }
        return false;  // id 4: Edited without a playable source -> miss
    };
    b.replaceWithRendered = renderReplacement;
    CaptureSession session(std::move(b));
    session.prepareToPlay(1000.0, 128, 1);

    const auto makePcm = [](int samples, float value) {
        auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, samples);
        std::fill_n(pcm->getWritePointer(0), samples, value);
        return pcm;
    };
    session.testInjectEditedSegment(0.0, 0.125, 1, makePcm(125, 0.25f), 1000.0);
    session.testInjectProcessingSegment(0.032, 0.032, 2, makePcm(32, 0.9f), 1000.0);
    session.testInjectEditedSegment(0.032, 0.064, 3, makePcm(64, 0.75f), 1000.0);
    session.testInjectEditedSegment(0.064, 0.064, 4, makePcm(64, 0.6f), 1000.0);
    session.testInjectEditedSegment(0.128, 0.064, 5, makePcm(64, 0.4f), 1000.0);

    const auto bindSource = [&session](uint64_t id, OpenTune::PlaybackReadSource& source) {
        const auto* seg = findById(session, id);
        if (seg == nullptr || !seg->content)
            return false;
        source.contentKey = seg->contentKey;
        source.contentSnapshot = seg->content->snapshotContent();
        source.nativeSource = source.contentSnapshot->nativeSource;
        source.canonicalBuffer = source.contentSnapshot->audioBuffer;
        source.canonicalSampleRate = source.contentSnapshot->audioSampleRate;
        source.firstCanonicalSample = source.contentSnapshot->firstCanonicalSample;
        return true;
    };
    if (!bindSource(1, sourceFirst) || !bindSource(2, sourceProcessing)
        || !bindSource(3, sourceSecond) || !bindSource(5, sourceLast))
        return false;
    session.refreshPublishedReplacementGeometry();

    auto view = session.testHoldPublishedView();
    if (!view)
        return false;

    // 旧扁平条目按 segment 身份配对（不依赖新实现的槽位顺序），覆盖命中、未命中、
    // 多 content、非 Edited 跳过四类。
    std::vector<LegacyReplacementEntry> legacyEntries;
    int hits = 0;
    int misses = 0;
    int skippedNonEdited = 0;
    for (const auto& seg : session.testSegments()) {
        const auto slot = std::find(view->snapshot.begin(), view->snapshot.end(), seg.get());
        if (slot == view->snapshot.end())
            return false;
        const size_t index = static_cast<size_t>(slot - view->snapshot.begin());
        if (seg->getState() == SegmentState::Edited) {
            if (view->replacements[index])
                ++hits;
            else
                ++misses;
        } else {
            ++skippedNonEdited;
        }
        if (view->replacements[index])
            legacyEntries.push_back({seg->contentKey, *view->replacements[index]});
    }
    if (hits != 3 || misses != 1 || skippedNonEdited != 1)
        return false;

    // 逐值对拍：旧线性查找驱动期望 buffer，新索引槽位由生产 processBlock 输出。
    const auto compareBlock = [&](int64_t blockStart, int numSamples, double hostSampleRate) {
        juce::AudioBuffer<float> expected(1, numSamples);
        juce::AudioBuffer<float> actual(1, numSamples);
        for (int s = 0; s < numSamples; ++s) {
            expected.setSample(0, s, 0.5f);
            actual.setSample(0, s, 0.5f);
        }
        legacyApplyReplacementPass(*view, legacyEntries, expected, blockStart,
                                   blockStart + numSamples, hostSampleRate, renderReplacement);
        session.processBlock(actual, blockStart, hostSampleRate, true);
        for (int s = 0; s < numSamples; ++s) {
            if (actual.getSample(0, s) != expected.getSample(0, s))
                return false;
        }
        // 场景非空转：命中样本被来源值覆盖、未命中与空隙保留输入。
        if (hostSampleRate == 1000.0 && blockStart == 0) {
            // id1 0..125；id3 32..96 覆盖前者；id4 64..128 无来源未命中，
            // 100/126 仍显示 id1 尾部与空隙输入。
            if (expected.getSample(0, 0) != 0.25f || expected.getSample(0, 50) != 0.75f
                || expected.getSample(0, 100) != 0.25f || expected.getSample(0, 126) != 0.5f)
                return false;
        }
        if (hostSampleRate == 1000.0 && blockStart == 96) {
            // id1 尾部 96..125 仍覆盖；id4 无来源未命中；id5 从 128 起命中。
            if (expected.getSample(0, 0) != 0.25f || expected.getSample(0, 28) != 0.25f
                || expected.getSample(0, 32) != 0.4f)
                return false;
        }
        return true;
    };

    // 边界：整块覆盖、跨段起点/终点、段尾半开区间、速率不匹配全部跳过。
    if (!compareBlock(0, 128, 1000.0) || !compareBlock(96, 96, 1000.0)
        || !compareBlock(0, 128, 2000.0))
        return false;

    // 空条目：所有 Edited 段都没有可播放来源时旧实现提前返回，结果等于输入。
    ProcessorBindings emptyBindings;
    emptyBindings.replaceWithRendered = renderReplacement;
    CaptureSession emptySession(std::move(emptyBindings));
    emptySession.prepareToPlay(1000.0, 128, 1);
    emptySession.testInjectEditedSegment(0.0, 0.125, 7, makePcm(125, 0.25f), 1000.0);
    emptySession.refreshPublishedReplacementGeometry();
    auto emptyView = emptySession.testHoldPublishedView();
    if (!emptyView)
        return false;
    if (std::any_of(emptyView->replacements.begin(), emptyView->replacements.end(),
                    [](const auto& slot) { return slot.has_value(); }))
        return false;
    juce::AudioBuffer<float> emptyExpected(1, 128);
    juce::AudioBuffer<float> emptyActual(1, 128);
    for (int s = 0; s < 128; ++s) {
        emptyExpected.setSample(0, s, 0.5f);
        emptyActual.setSample(0, s, 0.5f);
    }
    legacyApplyReplacementPass(*emptyView, {}, emptyExpected, 0, 128, 1000.0, renderReplacement);
    emptySession.processBlock(emptyActual, 0, 1000.0, true);
    for (int s = 0; s < 128; ++s) {
        if (emptyActual.getSample(0, s) != emptyExpected.getSample(0, s)
            || emptyActual.getSample(0, s) != 0.5f)
            return false;
    }
    return true;
}

} // namespace

int main()
{
    int failed = 0;
    if (!testSpanBudgetExhaustionDropsWholeTake()) {
        std::fputs("FAIL: span budget exhaustion drops the whole take\n", stderr);
        ++failed;
    }
    if (!testLoopRewindKeepsLastWritePerHostSample()) {
        std::fputs("FAIL: loop rewind keeps the last write per host sample\n", stderr);
        ++failed;
    }
    if (!testWindowWrapAroundReadWrite()) {
        std::fputs("FAIL: window wrap-around read/write\n", stderr);
        ++failed;
    }
    if (!testWindowOverflowEndsTakeAndKeepsWrittenContent()) {
        std::fputs("FAIL: window overflow ends the take and keeps written content\n", stderr);
        ++failed;
    }
    if (!testDiscontinuityAppendsSpanAndContiguousExtends()) {
        std::fputs("FAIL: contiguous blocks extend a span, jumps append one\n", stderr);
        ++failed;
    }
    if (!testDryCaptureBeforeReplacement(1, 1, 1) || !testDryCaptureBeforeReplacement(2, 2, 2)
        || !testDryCaptureBeforeReplacement(1, 4, 1) || !testDryCaptureBeforeReplacement(4, 4, 2)
        || !testDryCaptureBeforeReplacement(2, 1, 2)) {
        std::fputs("FAIL: dry capture and wet playback across host channel layouts\n", stderr);
        ++failed;
    }
    if (!testRejectedCaptureStillPlays()) {
        std::fputs("FAIL: capture rejection must preserve valid playback\n", stderr);
        ++failed;
    }
    if (!testReclaimWaitsForPublishedViewReaders()) {
        std::fputs("FAIL: reclaim waits for published-view readers\n", stderr);
        ++failed;
    }
    if (!testEditedStillReplacesPlaybackWhileProcessingDoesNot()) {
        std::fputs("FAIL: Edited replaces playback, Processing does not\n", stderr);
        ++failed;
    }
    if (!testReplacementBoundToSegmentIndex()) {
        std::fputs("FAIL: replacement is bound to segment index\n", stderr);
        ++failed;
    }
    if (!testConcurrentArmStopProcessStress()) {
        std::fputs("FAIL: concurrent arm/stop/process stress\n", stderr);
        ++failed;
    }
    if (!testStopRequestSurvivesActiveWriter()) {
        std::fputs("FAIL: stop request survives an active writer\n", stderr);
        ++failed;
    }
    if (!testRetireHappensAfterAudioReadersExitOnce()) {
        std::fputs("FAIL: retire happens once after audio readers exit\n", stderr);
        ++failed;
    }
    if (!testRetirePublishedSegmentAfterReaderExit()) {
        std::fputs("FAIL: retire published segment once after readers exit\n", stderr);
        ++failed;
    }
    if (!testPublishCountTracksStructuralChanges()) {
        std::fputs("FAIL: publish count tracks structural changes\n", stderr);
        ++failed;
    }
    if (!testNewTakeFullyCoversOldEditedSegment()) {
        std::fputs("FAIL: new take fully covers old Edited segment\n", stderr);
        ++failed;
    }
    if (!testNewTakeCoversOldSegmentHead()) {
        std::fputs("FAIL: new take covers old segment head keeps tail\n", stderr);
        ++failed;
    }
    if (!testNewTakeCoversOldSegmentTail()) {
        std::fputs("FAIL: new take covers old segment tail keeps head\n", stderr);
        ++failed;
    }
    if (!testNewTakeSplitsOldSegmentInMiddle()) {
        std::fputs("FAIL: new take splits old segment into two pieces\n", stderr);
        ++failed;
    }
    if (!testProcessingWithCurveCallbacksDiscardOldKey()) {
        std::fputs("FAIL: Processing with curve: full render on new key after trim\n", stderr);
        ++failed;
    }
    if (!testProcessingWithoutCurveRefreshesNewKey()) {
        std::fputs("FAIL: Processing without curve: refreshSegment on new key after trim\n", stderr);
        ++failed;
    }
    if (!testTrimmedSegmentSerializeRoundTrip()) {
        std::fputs("FAIL: trimmed segment serialize/deserialize round trip\n", stderr);
        ++failed;
    }
    if (!testActiveDisplayFollowsTrimmedPiece()) {
        std::fputs("FAIL: activeDisplaySegmentId follows trimmed piece\n", stderr);
        ++failed;
    }
    if (!testApplyExternalEditCombinesAllOwners()) {
        std::fputs("FAIL: applyExternalEdit combines all owners in one commit\n", stderr);
        ++failed;
    }
    if (!testEventDrivenLatchAndStopWakes()) {
        std::fputs("FAIL: event-driven latch/stop wakes once and tick matches old path\n", stderr);
        ++failed;
    }
    if (!testLegacyTimerCallbackOracleMatchesEventAdvance()) {
        std::fputs("FAIL: legacy 30Hz timerCallback oracle matches event-driven advance\n",
                   stderr);
        ++failed;
    }
    if (!testReplacementIndexMatchesLinearKeyLookupOracle()) {
        std::fputs("FAIL: replacement index lookup matches legacy linear contentKey oracle\n",
                   stderr);
        ++failed;
    }
    if (failed == 0) {
        std::puts("All CaptureSession explicit-recording tests passed.");
        return 0;
    }
    std::fprintf(stderr, "%d test(s) FAILED.\n", failed);
    return 1;
}
