#include "ProcessRenderRuntime.h"

#include "../DSP/AutoTunePeriodDetector.h"
#include "../DSP/AutoTunePitchShifter.h"
#include "../Editor/ConfirmDialogContent.h"
#include "../DSP/MelSpectrogram.h"
#include "../DSP/HybridAperiodicResidual.h"
#include "../DSP/NoteEqProcessor.h"
#include "../Inference/VocoderDomain.h"
#include "../Render/RenderChunkPlanner.h"
#include "../Utils/AccelerationDetector.h"
#include "../Utils/AppLogger.h"
#include "../Utils/ChannelLayoutLogger.h"
#include "../Utils/ModelPathResolver.h"
#include "../Utils/LocalizationManager.h"
#include "../Utils/PitchCurve.h"
#include "../Utils/F0GapFill.h"
#include "../Utils/TimeCoordinate.h"
#include "ProcessF0Runtime.h"

#include <juce_events/juce_events.h>

#if JUCE_IOS
#include <TargetConditionals.h>
#endif

#include <algorithm>
#include <cmath>
#include <optional>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#elif JUCE_WINDOWS || JUCE_LINUX || JUCE_BSD
namespace juce::detail {
// Pinned JUCE 8.0.12 dispatcher used to drain the plugin's own message queue
// when final shutdown runs on the message thread.
bool dispatchNextMessageOnSystemQueue(bool returnIfNoPendingMessages);
}
#endif

namespace OpenTune {

namespace {
void postApplicationRenderFailure(ContentKey key,
                                 uint64_t contentRevision,
                                 uint64_t targetRevision,
                                 const juce::String& reason,
                                 std::shared_ptr<RenderCache> renderCache,
                                 std::shared_ptr<ProcessRenderRuntime::CompletionGate> gate)
{
    const auto failureReason = reason;
    const bool posted = ProcessRenderRuntime::postAsyncCallback(
        [key, contentRevision, targetRevision, failureReason,
         renderCache = std::move(renderCache), gate]() mutable
    {
        ProcessRenderRuntime::CompletionCallbackLease callbackLease(std::move(gate));
        if (callbackLease)
            ProcessRenderRuntime::displayApplicationRenderFailure(
                key, contentRevision, targetRevision, failureReason, std::move(renderCache));
    });
    if (!posted)
        AppLogger::error("[ProcessRenderRuntime] render failure notification dispatcher rejected");
}
} // namespace

void ProcessRenderRuntime::displayApplicationRenderFailure(ContentKey key,
                                                           uint64_t contentRevision,
                                                           uint64_t targetRevision,
                                                           const juce::String& reason,
                                                           std::shared_ptr<RenderCache> renderCache)
{
    juce::ignoreUnused(targetRevision);
    if (renderCache != nullptr
        && !renderCache->markFailureNotificationForContentRevision(contentRevision))
        return;

    const auto displayedReason = reason.isNotEmpty()
        ? reason
        : juce::String("Render failure reason is unavailable from the reporting stage");
    const auto contentId = juce::String(static_cast<juce::int64>(key.objectId));
    ConfirmDialogContent::showDiagnostic(
        nullptr,
        LOC(kRenderFailure),
        Loc::format(LOC(kRenderFailureDetail), contentId,
                    getDomainKindName(key.domainKind), displayedReason),
        AppLogger::makeDiagnosticText("Render", displayedReason));
}

void ProcessRenderRuntime::notifyApplicationRenderFailure(ContentKey key,
                                                           uint64_t contentRevision,
                                                           uint64_t targetRevision,
                                                           const juce::String& reason,
                                                           std::shared_ptr<RenderCache> renderCache,
                                                           std::shared_ptr<CompletionGate> gate)
{
    postApplicationRenderFailure(key, contentRevision, targetRevision, reason,
                                 std::move(renderCache), std::move(gate));
}

void ProcessRenderRuntime::notifyApplicationRenderFailure(ContentKey key,
                                                           uint64_t contentRevision,
                                                           uint64_t targetRevision,
                                                           const juce::String& reason,
                                                           std::shared_ptr<RenderCache> renderCache)
{
    postApplicationRenderFailure(key, contentRevision, targetRevision, reason,
                                 std::move(renderCache), nullptr);
}

namespace {

// Tracks whether the current thread is executing a process-runtime delivery.
// Final shutdown must never run inside the message batch it has to drain.
thread_local int t_activeAsyncDeliveries = 0;

// ==============================================================================
// Effective F0 Materialization
// ==============================================================================
// 将 contentSnap 的 forEachEffectiveF0Span 复制与 gain 应用封装为文件内函数，
// 消除 leading lookback、trailing lookahead、主 chunk 三处完全相同的逻辑。

std::vector<float> materializeEffectiveF0Range(
    const EditableContentSnapshot& contentSnap, int startFrame, int endFrame)
{
    const int rangeLength = std::max(0, endFrame - startFrame);
    std::vector<float> effectiveF0(static_cast<size_t>(rangeLength), 0.0f);
    contentSnap.forEachEffectiveF0Span(startFrame, endFrame,
        [&effectiveF0, startFrame](int frameIndex, const float* values, int spanLength, float gain)
        {
            const int offset = frameIndex - startFrame;
            for (int k = 0; k < spanLength; ++k)
                effectiveF0[static_cast<size_t>(offset + k)] = values[static_cast<size_t>(k)] * gain;
        });
    return effectiveF0;
}

struct FrozenRenderBoundaries
{
    int64_t trueStartSample{0};
    int64_t trueEndSample{0};
    int64_t synthEndSample{0};
    int64_t publishSampleCount{0};
    int64_t synthSampleCount{0};
    int frameCount{0};
    int hopSize{0};
};

// claim 的样本范围必须原样落在音频内：不做裁剪，越界即视为该 claim 无效，
// 由调用方以原始 claim 身份结算失败。
bool freezeRenderBoundaries(int64_t audioNumSamples,
                            int64_t startSample,
                            int64_t endSampleExclusive,
                            int hopSize,
                            FrozenRenderBoundaries& out)
{
    out = FrozenRenderBoundaries{};

    if (hopSize <= 0 || startSample < 0 || endSampleExclusive > audioNumSamples
        || endSampleExclusive <= startSample)
        return false;

    out.trueStartSample = startSample;
    out.trueEndSample = endSampleExclusive;
    out.publishSampleCount = out.trueEndSample - out.trueStartSample;

    const bool isLastChunk = out.trueEndSample == audioNumSamples;
    if (!isLastChunk && (out.publishSampleCount % hopSize) != 0)
    {
        out = FrozenRenderBoundaries{};
        return false;
    }

    out.frameCount = juce::jmax(1, static_cast<int>((out.publishSampleCount + hopSize - 1) / hopSize));
    out.synthSampleCount = isLastChunk ? static_cast<int64_t>(out.frameCount) * hopSize
                                       : out.publishSampleCount;
    out.synthEndSample = out.trueStartSample + out.synthSampleCount;
    out.hopSize = hopSize;
    return true;
}

bool preparePublishedAudioFromSynthesis(const FrozenRenderBoundaries& boundaries,
                                        const std::vector<float>& synthesizedAudio,
                                        std::vector<float>& publishedAudio)
{
    publishedAudio.clear();

    if (boundaries.publishSampleCount <= 0 || boundaries.synthSampleCount <= 0)
        return false;

    if (synthesizedAudio.size() != static_cast<size_t>(boundaries.synthSampleCount))
        return false;

    publishedAudio.assign(synthesizedAudio.begin(),
                          synthesizedAudio.begin() + static_cast<size_t>(boundaries.publishSampleCount));
    return true;
}

void notifyChunkSettled(const ProcessRenderRuntime::CompletionContext& completion,
                        ContentKey key,
                        std::shared_ptr<const EditableContentSnapshot> contentSnapshot,
                        std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer,
                        double audioSampleRate);

void notifyChunkSettled(const ProcessRenderRuntime::CompletionContext& completion,
                        const RenderJob& job)
{
    if (!completion.chunkSettled)
        return;
    notifyChunkSettled(completion, job.contentKey, job.contentSnapshot,
                       job.audioBuffer, job.audioSampleRate);
}

void notifyChunkSettled(const ProcessRenderRuntime::CompletionContext& completion,
                        ContentKey key,
                        std::shared_ptr<const EditableContentSnapshot> contentSnapshot,
                        std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer,
                        double audioSampleRate)
{
    if (!completion.chunkSettled)
        return;
    const auto gate = completion.gate;
    auto callback = completion.chunkSettled;
    const bool posted = ProcessRenderRuntime::postAsyncCallback(
        [gate, callback = std::move(callback), key,
         contentSnapshot = std::move(contentSnapshot), audioBuffer = std::move(audioBuffer), audioSampleRate]() mutable {
            ProcessRenderRuntime::CompletionCallbackLease callbackLease(gate);
            if (!callbackLease)
                return;
            callback(key, std::move(contentSnapshot), std::move(audioBuffer), audioSampleRate);
        });
    if (!posted)
        AppLogger::error("[ProcessRenderRuntime] settled completion dispatcher rejected; hard lifecycle failure");
}

void notifyChunkFailed(const ProcessRenderRuntime::CompletionContext& completion,
                       ContentKey key,
                       uint64_t targetRevision,
                       const juce::String& reason,
                       bool notifyApplication = true)
{
    if (completion.gate != nullptr)
    {
        std::lock_guard<std::mutex> lock(completion.gate->mutex);
        if (completion.gate->closed)
            return;
    }
    // Application notification and owner completion each acquire the gate on
    // the message thread, so owner teardown suppresses both callbacks.
    if (notifyApplication && completion.applicationFailure)
        completion.applicationFailure(key, completion.contentRevision, targetRevision,
                                      reason, completion.renderCache);

    if (!completion.chunkFailed)
        return;
    const auto gate = completion.gate;
    auto callback = completion.chunkFailed;
    const auto failureReason = reason;
    const bool posted = ProcessRenderRuntime::postAsyncCallback(
        [gate, callback = std::move(callback), key, failureReason]() mutable {
            ProcessRenderRuntime::CompletionCallbackLease callbackLease(gate);
            if (!callbackLease)
                return;
            callback(key, failureReason);
        });
    if (!posted)
        AppLogger::error("[ProcessRenderRuntime] failed completion dispatcher rejected; hard lifecycle failure");
}

// 退休不是产品错误：代际切换 / lane 撤租 / 关停导致的失败只结算缓存状态，
// 不发产品失败通知（后端变更事件或对应的编辑事件会接管重渲）。
enum class FailureSettlement : uint8_t { Notify, Silent };

void failChunk(const ProcessRenderRuntime::CompletionContext& completion,
               RenderCache* cache,
               int64_t startSample,
               uint64_t revision,
               ContentKey key,
               const juce::String& reason,
               FailureSettlement mode = FailureSettlement::Notify)
{
    if (cache == nullptr)
    {
        if (mode == FailureSettlement::Notify)
            notifyChunkFailed(completion, key, revision, reason);
        return;
    }
    if (!cache->completeChunkRenderFailure(startSample, revision))
        return;
    if (mode == FailureSettlement::Notify)
        notifyChunkFailed(completion, key, revision, reason);
}


// ==============================================================================
// 路由决策与 per-note EQ
// ==============================================================================
// 一个 chunk 的终态只有 Blank 与发布音频两条出口，发布音频的来源由路由决定。
// 五类"无修音需求"早退条件收敛为 decideRoute 的一条判据（契约 §6）。所有
// Stage1 最终 Note 音频结果（原始、轻量、Vocoder）在写入缓存前统一经
// applyPerNoteEq，位于音量包络前（包络只在播放端 applyAutomationGain 应用）。
// notes 只在本调用栈内读取，不复制、不存储。每个 active Note 使用局部
// NoteEqProcessor，prepare 按固定渲染率计算系数并从 Note 起点重置状态，只处理
// 该 Note 在完整 chunk 内的精确样本范围。
// RenderChunkPlanner 已保证 active-EQ Note 不跨 chunk；Stage1 音频固定 44.1kHz。
constexpr int kNoteEqBoundaryFadeSamples = 12;

enum class RenderRoute : uint8_t { Blank, Raw, AutoTune, Vocoder };

// chunk 发布范围 [trueStartSample, trueEndSample) 是否与任何 active-EQ Note
// 相交（用于原始路径 Blank/失败条件中的 EQ 排除，契约 §6）。
// 秒域边界按 RenderCache::kSampleRate 换算，与接入音频的样本域一致。
bool chunkIntersectsActiveEqNote(const std::vector<Note>& notes,
                                 const FrozenRenderBoundaries& boundaries)
{
    for (const auto& note : notes)
    {
        if (!note.eq.has_value() || !note.eq->active)
            continue;

        const int64_t noteStartSample = TimeCoordinate::secondsToSamplesFloor(
            note.startTime, RenderCache::kSampleRate);
        if (noteStartSample >= boundaries.trueEndSample)
            break;  // notes 按起点升序

        const int64_t noteEndSample = TimeCoordinate::secondsToSamplesCeil(
            note.endTime, RenderCache::kSampleRate);
        if (noteEndSample > boundaries.trueStartSample)
            return true;
    }
    return false;
}

struct RenderRouteDecision
{
    RenderRoute route{RenderRoute::Blank};
    int f0StartFrame{0};
    int numF0Frames{0};
    double f0FrameRate{0.0};
    double firstSampleFramePhase{0.0};
    double trueStartSeconds{0.0};
    double trueEndSeconds{0.0};
    double hopDuration{0.0};
    juce::String failureReason;  // 非空 = 决策阶段失败，不是路由值
};

// 纯函数：内容快照 + 已冻结边界 + 轻量开关 → 路由。决策阶段同时验证 F0 坐标
// 并产出后续两个渲染分支共用的窗口与时间几何，失败原因由调用方以唯一失败
// 结账点结算。
RenderRouteDecision decideRoute(const EditableContentSnapshot& contentSnap,
                                const FrozenRenderBoundaries& boundaries,
                                bool lightPitchEnabled)
{
    RenderRouteDecision decision;
    const auto& pitchCurve = contentSnap.pitchCurve;
    const bool intersectsActiveEqNote = chunkIntersectsActiveEqNote(contentSnap.notes, boundaries);
    const auto rawOrBlank = [intersectsActiveEqNote]() {
        return intersectsActiveEqNote ? RenderRoute::Raw : RenderRoute::Blank;
    };

    decision.trueStartSeconds = TimeCoordinate::samplesToSeconds(
        boundaries.trueStartSample, TimeCoordinate::kRenderSampleRate);
    decision.trueEndSeconds = TimeCoordinate::samplesToSeconds(
        boundaries.trueEndSample, TimeCoordinate::kRenderSampleRate);
    decision.hopDuration = static_cast<double>(boundaries.hopSize) / RenderCache::kSampleRate;

    if (pitchCurve == nullptr)
    {
        if (intersectsActiveEqNote)
        {
            decision.route = RenderRoute::Raw;
            return decision;
        }
        decision.failureReason =
            "Render input has no pitch curve and the chunk contains no active-EQ Note";
        return decision;
    }

    if (!pitchCurve->hasOriginalF0Data())
    {
        decision.route = rawOrBlank();
        return decision;
    }

    const int f0HopSize = pitchCurve->getHopSize();
    const double f0SampleRate = pitchCurve->getSampleRate();
    if (f0HopSize <= 0 || !std::isfinite(f0SampleRate) || f0SampleRate <= 0.0)
    {
        decision.failureReason = "OriginalF0 coordinates are invalid (hopSize="
            + juce::String(f0HopSize) + ", sampleRate=" + juce::String(f0SampleRate, 6) + ")";
        return decision;
    }

    const int originalF0Size = static_cast<int>(pitchCurve->getOriginalF0().size());
    const double f0FrameRate = f0SampleRate / static_cast<double>(f0HopSize);
    const F0Timeline f0Timeline(f0HopSize, f0SampleRate, originalF0Size);
    const double f0TimelineEndSeconds = f0Timeline.timeAtFrame(originalF0Size);
    if (decision.trueEndSeconds <= 0.0 || decision.trueStartSeconds >= f0TimelineEndSeconds)
    {
        decision.route = rawOrBlank();
        return decision;
    }

    const auto contentF0Range = f0Timeline.rangeForTimes(
        decision.trueStartSeconds, decision.trueEndSeconds);
    const int f0StartFrame = contentF0Range.startFrame;
    // One extra frame is operational interpolation context. It is not part of
    // the chunk's absolute content range or published output length.
    const int f0EndFrame = std::min(originalF0Size, contentF0Range.endFrameExclusive + 1);
    const int numF0Frames = std::max(1, f0EndFrame - f0StartFrame);

    // Blank 判定：仅当全局移调为恒等（effectiveF0 与 originalF0 一致，无差异可
    // 合成）且该 chunk 帧范围内无任何 correction segment 时，才 Blank 回退原始
    // 音频缓存播放。非恒等全局移调即使无 correction 也必须进入 vocoder 全量渲染，
    // 否则移调不生效。带 active EQ 的 Note 不得走 Blank：改为发布原始音频并应用 EQ。
    if (contentSnap.pitchShiftSettings.isIdentity()
        && !pitchCurve->hasCorrectionInRange(f0StartFrame, f0EndFrame))
    {
        decision.route = rawOrBlank();
        return decision;
    }

    const auto effectiveF0 = materializeEffectiveF0Range(contentSnap, f0StartFrame, f0EndFrame);
    const bool hasValidF0 = std::any_of(effectiveF0.begin(), effectiveF0.end(),
                                        [](float f) { return f > 0.0f; });
    if (!hasValidF0)
    {
        decision.route = rawOrBlank();
        return decision;
    }

    decision.f0StartFrame = f0StartFrame;
    decision.numF0Frames = numF0Frames;
    decision.f0FrameRate = f0FrameRate;
    decision.firstSampleFramePhase =
        decision.trueStartSeconds * f0FrameRate - static_cast<double>(f0StartFrame);

    // 轻量路由只在恒等移调且掩码未命中时成立。声码器掩码已涵盖轻量合同的
    // 全部判定：NoteBased 修正帧按 ±75 音分阈值标记，手工段有声帧无条件标记，
    // 间隙与无声帧均不标记。掩码命中即整段 AutoTune 分支不执行（目标轨道不再
    // 物化），沿既有 fall-through 进入 vocoder。
    if (lightPitchEnabled && contentSnap.pitchShiftSettings.isIdentity()
        && f0StartFrame >= 0 && f0StartFrame < originalF0Size)
    {
        const int safeNumF0Frames = std::min(numF0Frames, originalF0Size - f0StartFrame);
        if (!pitchCurve->rangeNeedsVocoder(f0StartFrame, f0StartFrame + safeNumF0Frames))
        {
            decision.route = RenderRoute::AutoTune;
            return decision;
        }
    }

    decision.route = RenderRoute::Vocoder;
    return decision;
}

// 发布前唯一后处理：per-note EQ。输入产出音频，返回处理后的音频。
std::vector<float> applyPerNoteEq(const std::vector<Note>& notes,
                                  const FrozenRenderBoundaries& boundaries,
                                  std::vector<float> audio)
{
    for (const auto& note : notes)
    {
        if (!note.eq.has_value() || !note.eq->active)
            continue;

        const int64_t noteStartSample = TimeCoordinate::secondsToSamplesFloor(
            note.startTime, RenderCache::kSampleRate);
        if (noteStartSample >= boundaries.trueEndSample)
            break;  // notes 按起点升序

        const int64_t noteEndSample = TimeCoordinate::secondsToSamplesCeil(
            note.endTime, RenderCache::kSampleRate);
        const int64_t rangeStart = std::max(noteStartSample, boundaries.trueStartSample);
        const int64_t rangeEnd = std::min(noteEndSample, boundaries.trueEndSample);
        if (rangeEnd <= rangeStart)
            continue;

        // planner 保证 active-EQ Note 不跨 chunk，因此处理器仅在本 Note 内存在，
        // 不需要共享状态或跨 chunk 缓存。
        NoteEqProcessor processor;
        processor.prepare(RenderCache::kSampleRate, *note.eq);

        const size_t audioOffset = static_cast<size_t>(rangeStart - boundaries.trueStartSample);
        const int noteSampleCount = static_cast<int>(rangeEnd - rangeStart);
        const bool fadeIn = rangeStart == noteStartSample;
        const bool fadeOut = rangeEnd == noteEndSample;

        if (!fadeIn && !fadeOut)
        {
            float* channelData[1] = { audio.data() + audioOffset };
            juce::AudioBuffer<float> noteBuffer(channelData, 1, noteSampleCount);
            processor.process(noteBuffer);
            continue;
        }

        std::vector<float> filtered(static_cast<size_t>(noteSampleCount));
        std::copy_n(audio.data() + audioOffset, noteSampleCount, filtered.data());
        float* filteredData[1] = { filtered.data() };
        juce::AudioBuffer<float> filteredBuffer(filteredData, 1, noteSampleCount);
        processor.process(filteredBuffer);

        const int fadeInSamples = std::min(kNoteEqBoundaryFadeSamples, noteSampleCount);
        const int fadeOutSamples = std::min(kNoteEqBoundaryFadeSamples, noteSampleCount);
        for (int i = 0; i < noteSampleCount; ++i)
        {
            float wetMix = 1.0f;
            if (fadeIn)
            {
                const float weight = fadeInSamples > 1
                    ? static_cast<float>(i) / static_cast<float>(fadeInSamples - 1)
                    : 0.0f;
                wetMix = std::min(wetMix, weight);
            }
            if (fadeOut)
            {
                const int distanceFromEnd = noteSampleCount - 1 - i;
                const float weight = fadeOutSamples > 1
                    ? static_cast<float>(distanceFromEnd) / static_cast<float>(fadeOutSamples - 1)
                    : 0.0f;
                wetMix = std::min(wetMix, weight);
            }

            const float dry = audio[audioOffset + static_cast<size_t>(i)];
            const float wet = filtered[static_cast<size_t>(i)];
            audio[audioOffset + static_cast<size_t>(i)] = dry + (wet - dry) * wetMix;
        }
    }

    return audio;
}

} // namespace

ProcessRenderRuntime& ProcessRenderRuntime::getInstance()
{
    static ProcessRenderRuntime* instance = new ProcessRenderRuntime();
    return *instance;
}

bool ProcessRenderRuntime::postAsyncCallback(std::function<void()> callback)
{
    return postAsyncCallback([callback = std::move(callback)](bool dispatched) {
        if (dispatched)
            callback();
    });
}

bool ProcessRenderRuntime::postAsyncCallback(std::function<void(bool)> settle)
{
    return getInstance().postAsyncDelivery(std::move(settle));
}

struct ProcessRenderRuntime::AsyncDelivery final : juce::CallbackMessage
{
    AsyncDelivery(ProcessRenderRuntime& owner, std::function<void(bool)> completion)
        : runtime(owner), settle(std::move(completion)) {}

    ~AsyncDelivery() override
    {
        // std::exchange guarantees exactly one settlement across messageCallback,
        // destructor and a pump-shutdown release. Only registered deliveries
        // hold an outstanding count, so the destructor releases the count
        // together with its registry entry.
        if (settle)
            std::exchange(settle, {})(false);
        std::lock_guard<std::mutex> lock(runtime.asyncDeliveryMutex_);
        auto& deliveries = runtime.asyncDeliveries_;
        const auto entry = std::find(deliveries.begin(), deliveries.end(), this);
        if (entry != deliveries.end())
        {
            deliveries.erase(entry);
            --runtime.asyncOutstandingCount_;
        }
        runtime.asyncDeliveryCv_.notify_all();
    }

    void messageCallback() override
    {
        ++t_activeAsyncDeliveries;
        const juce::ScopeGuard finish{[] { --t_activeAsyncDeliveries; }};
        // A value-side release leaves the message queued; dispatching it after
        // such a release is a no-op, keeping the settlement exactly once.
        if (auto settleFn = std::exchange(settle, {}))
            settleFn(true);
    }

    // Value-side release for pump shutdown. Never destroys the message; the
    // JUCE queue keeps owning it and the destructor stays single-settled.
    void releaseValueSide() noexcept
    {
        if (settle)
            std::exchange(settle, {})(false);
    }

    ProcessRenderRuntime& runtime;
    std::function<void(bool)> settle;
};

bool ProcessRenderRuntime::postAsyncDelivery(std::function<void(bool)> settle)
{
    auto* delivery = new AsyncDelivery(*this, std::move(settle));
    bool accepted = false;
    {
        std::lock_guard<std::mutex> lock(asyncDeliveryMutex_);
        if (!asyncDeliveryClosed_)
        {
            ++asyncPostingCount_;
            ++asyncOutstandingCount_;
            asyncDeliveries_.push_back(delivery);
            accepted = true;
        }
    }
    if (!accepted)
    {
        delivery->releaseValueSide();
        delete delivery;
        return false;
    }

    // The JUCE queue destroys the message after dispatch or when it discards
    // it. A failed post also destroys it synchronously, which erases the
    // registry entry and the outstanding count in the destructor.
    const bool posted = delivery->post();
    {
        std::lock_guard<std::mutex> lock(asyncDeliveryMutex_);
        --asyncPostingCount_;
        asyncDeliveryCv_.notify_all();
    }
    return posted;
}

void ProcessRenderRuntime::releaseRegisteredDeliveriesLocked() noexcept
{
    // 停泵归第三类终态：值侧释放。settle 回调在此锁下执行；与 entriesMutex_
    // 不构成反向锁序（无任何路径在持有 entriesMutex_ 时进入本锁）。
    // 先弹栈再释放：outstanding 计数随登记条目移除，之后到达的析构函数在
    // 登记表中找不到自身，不再递减，恰好单次结算。
    while (!asyncDeliveries_.empty())
    {
        auto* delivery = asyncDeliveries_.back();
        asyncDeliveries_.pop_back();
        --asyncOutstandingCount_;
        delivery->releaseValueSide();
    }
}

void ProcessRenderRuntime::drainAsyncDeliveries()
{
    std::unique_lock<std::mutex> lock(asyncDeliveryMutex_);
    asyncDeliveryClosed_ = true;
    asyncDeliveryCv_.wait(lock, [this] { return asyncPostingCount_ == 0; });
    if (asyncOutstandingCount_ == 0)
        return;

    const auto* manager = juce::MessageManager::getInstanceWithoutCreating();
    if (manager == nullptr || !manager->isThisTheMessageThread())
    {
        // No pump is available on this thread: release every undelivered value
        // instead of waiting for a message thread that may never dispatch.
        releaseRegisteredDeliveriesLocked();
        return;
    }

    if (t_activeAsyncDeliveries != 0)
    {
        AppLogger::emergencyError(
            "[ProcessRenderRuntime] final shutdown started inside an async delivery; hard lifecycle failure");
        std::terminate();
    }

    // On the message thread, drain JUCE's queue directly while the module is loaded.
    while (asyncOutstandingCount_ != 0)
    {
        lock.unlock();
       #if JUCE_MAC || JUCE_IOS
        const auto runResult = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
        const bool dispatched = runResult != kCFRunLoopRunTimedOut && runResult != kCFRunLoopRunFinished;
       #elif JUCE_WINDOWS || JUCE_LINUX || JUCE_BSD
        const bool dispatched = juce::detail::dispatchNextMessageOnSystemQueue(true);
       #else
        const bool dispatched = false;
       #endif
        lock.lock();
        if (!dispatched && asyncOutstandingCount_ != 0)
        {
            // The queue can no longer dispatch before module unload: the
            // undelivered deliveries settle on the value side (third final
            // state) instead of failing the process.
            AppLogger::emergencyError(
                "[ProcessRenderRuntime] queued async deliveries cannot be dispatched before module unload; released on the value side");
            releaseRegisteredDeliveriesLocked();
            return;
        }
    }
}

void ProcessRenderRuntime::retainOwner()
{
#if defined(JucePlugin_Build_AU) && JucePlugin_Build_AU
    std::unique_lock<std::mutex> lifecycleLock(shutdownMutex_);
    if (ownerCount_ == 0 && shuttingDown_.load(std::memory_order_acquire))
    {
        // A new host instance may appear after the previous last instance was
        // destroyed. Complete the already-requested shutdown before reopening
        // the process runtime; this prevents a new owner from inheriting a
        // joined worker and a permanently closed command queue.
        workerExitCv_.wait(lifecycleLock, [this]() {
            return workerExited_;
        });
        const auto generation = shutdownGeneration_.load(std::memory_order_acquire);
        lifecycleLock.unlock();
        finishShutdown(generation);
        lifecycleLock.lock();

        {
            std::lock_guard<std::mutex> controlLock(controlMutex_);
            ensureVocoderQueued_ = false;
            activeTransaction_.reset();
            acceptingCommands_ = true;
            stopQueued_ = false;
        }
        workerExitDispatchPosted_ = false;
        workerExited_ = false;
        shutdownFinishStarted_ = false;
        shutdownFinished_ = false;
        shuttingDown_.store(false, std::memory_order_release);
        shutdownGeneration_.fetch_add(1, std::memory_order_acq_rel);
        if (!controlWorker_.joinable())
            controlWorker_ = std::thread([this]() { controlWorkerLoop(); });
        workerExitCv_.notify_all();
    }
    ++ownerCount_;
#else
    std::lock_guard<std::mutex> lifecycleLock(shutdownMutex_);
    ++ownerCount_;
#endif
}

void ProcessRenderRuntime::releaseOwner() noexcept
{
    std::unique_lock<std::mutex> lifecycleLock(shutdownMutex_);
    --ownerCount_;
#if defined(JucePlugin_Build_AU) && JucePlugin_Build_AU
    if (ownerCount_ == 0)
        shutdownLocked(lifecycleLock);
#endif
}

ProcessRenderRuntime::ProcessRenderRuntime()
{
#if defined(JucePlugin_Build_AU) && JucePlugin_Build_AU
    // AU keeps the eager worker that its owner-count teardown/reopen contract
    // depends on. Standalone and VST3 start the worker on the first accepted
    // control operation.
    controlWorker_ = std::thread([this]() { controlWorkerLoop(); });
#endif
}

void ProcessRenderRuntime::startControlWorker()
{
    std::lock_guard<std::mutex> lifecycleLock(shutdownMutex_);
    if (shuttingDown_.load(std::memory_order_acquire))
        return;
    if (!controlWorker_.joinable())
        controlWorker_ = std::thread([this]() { controlWorkerLoop(); });
}

void ProcessRenderRuntime::beginShutdownLocked(bool postCompletion)
{
    if (shuttingDown_.exchange(true, std::memory_order_acq_rel))
        return;

    const auto generation = shutdownGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
        std::lock_guard<std::mutex> controlLock(controlMutex_);
        acceptingCommands_ = false;
        if (!stopQueued_)
        {
            ControlCommand stop;
            stop.type = ControlCommand::Type::Stop;
            stop.shutdownPostCompletion = postCompletion;
            stop.shutdownGeneration = generation;
            controlQueue_.push_back(std::move(stop));
            stopQueued_ = true;
        }
    }
    if (!controlWorker_.joinable())
        controlWorker_ = std::thread([this]() { controlWorkerLoop(); });
    controlCv_.notify_all();
}

void ProcessRenderRuntime::shutdownLocked(std::unique_lock<std::mutex>& shutdownLock)
{
#if defined(JucePlugin_Build_AU) && JucePlugin_Build_AU
    if (!shuttingDown_.load(std::memory_order_acquire))
        beginShutdownLocked(true);

    const auto generation = shutdownGeneration_.load(std::memory_order_acquire);
    workerExitCv_.wait(shutdownLock, [this, generation]() {
        return workerExited_
            || generation != shutdownGeneration_.load(std::memory_order_acquire);
    });
    if (generation != shutdownGeneration_.load(std::memory_order_acquire))
        return;
    if (!workerExitDispatchPosted_)
    {
        AppLogger::error("[ProcessRenderRuntime] worker-exit dispatcher rejected; synchronously joining");
        shutdownLock.unlock();
        finishShutdown(generation);
    }
#else
    juce::ignoreUnused(shutdownLock);
#endif
}

void ProcessRenderRuntime::shutdownAsync(std::function<void()> completion)
{
    std::unique_lock<std::mutex> lifecycleLock(shutdownMutex_);
    if (shuttingDown_.load(std::memory_order_acquire))
        return;
    shutdownCompletion_ = std::move(completion);
    beginShutdownLocked(true);
}

void ProcessRenderRuntime::shutdownAndJoin()
{
    std::unique_lock<std::mutex> lifecycleLock(shutdownMutex_);
    if (!shuttingDown_.load(std::memory_order_acquire))
        beginShutdownLocked(false);

    const auto generation = shutdownGeneration_.load(std::memory_order_acquire);
    workerExitCv_.wait(lifecycleLock, [this, generation]() {
        return workerExited_
            || generation != shutdownGeneration_.load(std::memory_order_acquire);
    });
    if (generation != shutdownGeneration_.load(std::memory_order_acquire))
        return;
    lifecycleLock.unlock();
    finishShutdown(generation);
    drainAsyncDeliveries();
}

void ProcessRenderRuntime::completeAsyncShutdown(uint64_t generation)
{
    {
        std::unique_lock<std::mutex> lifecycleLock(shutdownMutex_);
        workerExitCv_.wait(lifecycleLock, [this, generation]() {
            return workerExited_
                || generation != shutdownGeneration_.load(std::memory_order_acquire);
        });
        if (generation != shutdownGeneration_.load(std::memory_order_acquire))
            return;
    }
    finishShutdown(generation);

    std::function<void()> completion;
    {
        std::lock_guard<std::mutex> lifecycleLock(shutdownMutex_);
        completion = std::move(shutdownCompletion_);
    }
    if (completion)
        completion();
}

void ProcessRenderRuntime::registerBackendChangeListener(std::weak_ptr<ContentRenderService> service)
{
    const auto retained = service.lock();
    if (retained == nullptr)
        return;
    std::lock_guard<std::mutex> lock(backendListenersMutex_);
    const auto it = std::find_if(backendListeners_.begin(), backendListeners_.end(),
        [&retained](const auto& listener) { return listener.lock() == retained; });
    if (it == backendListeners_.end())
        backendListeners_.push_back(service);
}

void ProcessRenderRuntime::unregisterBackendChangeListener(ContentRenderService* service)
{
    std::lock_guard<std::mutex> lock(backendListenersMutex_);
    backendListeners_.erase(
        std::remove_if(backendListeners_.begin(), backendListeners_.end(),
            [service](const auto& listener) {
                const auto retained = listener.lock();
                return retained == nullptr || retained.get() == service;
            }),
        backendListeners_.end());
}

void ProcessRenderRuntime::postBackendChangeNotification()
{
    const bool posted = postAsyncCallback([this]() {
        notifyBackendChangeListeners();
    });
    if (!posted)
        AppLogger::error("[ProcessRenderRuntime] backend change notification dispatcher rejected");
}

void ProcessRenderRuntime::notifyBackendChangeListeners()
{
    std::vector<std::shared_ptr<ContentRenderService>> listeners;
    {
        std::lock_guard<std::mutex> lock(backendListenersMutex_);
        for (auto it = backendListeners_.begin(); it != backendListeners_.end();)
        {
            if (auto service = it->lock())
            {
                listeners.push_back(std::move(service));
                ++it;
            }
            else
            {
                it = backendListeners_.erase(it);
            }
        }
    }
    for (const auto& service : listeners)
        service->notifyBackendChanged();
}

void ProcessRenderRuntime::finishControlTransaction(
    const std::shared_ptr<ControlTransaction>& transaction,
    const char* reason) noexcept
{
    if (!claimControlTransaction(transaction))
        return;
    completeClaimedControlTransaction(transaction, reason);
}

void ProcessRenderRuntime::completeClaimedControlTransaction(
    const std::shared_ptr<ControlTransaction>& transaction,
    const char* reason) noexcept
{
    if (!transaction)
        return;
    if (transaction->crs)
        transaction->crs->notifyWorkStateChanged();
    transaction->crs.reset();
    {
        std::lock_guard<std::mutex> ackLock(transaction->mutex);
        transaction->acked.store(true, std::memory_order_release);
        transaction->cv.notify_all();
    }
    AppLogger::info("[ProcessRenderRuntime] control transaction ack: " + juce::String(reason));
}

bool ProcessRenderRuntime::claimControlTransaction(
    const std::shared_ptr<ControlTransaction>& transaction) noexcept
{
    return transaction != nullptr
        && !transaction->finishing.exchange(true, std::memory_order_acq_rel);
}

void ProcessRenderRuntime::waitForControlTransactionAck(
    const std::shared_ptr<ControlTransaction>& transaction)
{
    if (!transaction)
        return;
    std::unique_lock<std::mutex> ackLock(transaction->mutex);
    transaction->cv.wait(ackLock, [&transaction]() {
        return transaction->acked.load(std::memory_order_acquire);
    });
}

void ProcessRenderRuntime::finishShutdown(uint64_t generation)
{
    std::thread worker;
    bool ownsFinish = false;
    {
        std::lock_guard<std::mutex> lifecycleLock(shutdownMutex_);
        if (generation != shutdownGeneration_.load(std::memory_order_acquire))
            return;
        if (shutdownFinished_)
            return;
        if (!shutdownFinishStarted_)
        {
            shutdownFinishStarted_ = true;
            ownsFinish = true;
            worker = std::move(controlWorker_);
        }
    }
    if (!ownsFinish)
    {
        std::unique_lock<std::mutex> lifecycleLock(shutdownMutex_);
        workerExitCv_.wait(lifecycleLock, [this, generation]() {
            return shutdownFinished_
                || generation != shutdownGeneration_.load(std::memory_order_acquire);
        });
        return;
    }
    if (worker.joinable())
    {
        if (worker.get_id() == std::this_thread::get_id())
        {
            AppLogger::error("[ProcessRenderRuntime] control worker self-join rejected; hard failure");
            std::terminate();
        }
        worker.join();
    }
    bool controlStateClear = false;
    {
        std::lock_guard<std::mutex> lock(controlMutex_);
        controlStateClear = controlQueue_.empty() && activeTransaction_ == nullptr;
    }
    if (!controlStateClear)
    {
        std::shared_ptr<ControlTransaction> activeTransaction;
        {
            std::lock_guard<std::mutex> lock(controlMutex_);
            activeTransaction = activeTransaction_;
        }
        waitForControlTransactionAck(activeTransaction);
        {
            std::lock_guard<std::mutex> lock(controlMutex_);
            controlStateClear = controlQueue_.empty() && activeTransaction_ == nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> lock(vocoderMutex_);
        if (vocoderDomain_ != nullptr || !controlStateClear)
        {
            AppLogger::error("[ProcessRenderRuntime] shutdown resource state did not converge");
            std::terminate();
        }
    }
    {
        std::lock_guard<std::mutex> lifecycleLock(shutdownMutex_);
        shutdownFinished_ = true;
    }
    workerExitCv_.notify_all();
}

std::unique_ptr<VocoderDomain> ProcessRenderRuntime::createVocoderDomain(juce::String& errorMessage)
{
    // 该函数始终在 vocoderMutex_ 外执行。ORT Env 初始化、模型加载、Session
    // 创建和失败清理都可能耗时，不能阻塞 UI 的 detach/isVocoderReady。
    const auto modelsDir = ModelPathResolver::getModelsDirectory();
    std::string f0Error;
    if (!ProcessF0Runtime::getInstance().initialize(modelsDir, &f0Error))
    {
        errorMessage = f0Error.empty()
            ? "F0 runtime initialization failed while creating the vocoder domain"
            : juce::String(f0Error);
        return nullptr;
    }

    auto env = ProcessF0Runtime::getInstance().getOrtEnv();
    if (env == nullptr)
    {
        errorMessage = "Vocoder domain could not acquire the ONNX Runtime environment";
        return nullptr;
    }

#if JUCE_IOS && TARGET_OS_SIMULATOR
    // 模拟器只为提交前的界面和音符识别服务。不加载 hifigan，修音回放保持无声。
    vocoderOmitted_.store(true, std::memory_order_release);
    AppLogger::info("VocoderDomain: iOS simulator omits hifigan; pitch-corrected audio stays silent");
    errorMessage.clear();
    return nullptr;
#else
    vocoderOmitted_.store(false, std::memory_order_release);
#endif

    auto domain = std::make_unique<VocoderDomain>(env);
    const auto modelPath = juce::File(modelsDir)
        .getChildFile("hifigan.onnx")
        .getFullPathName()
        .toStdString();
    AppLogger::info("VocoderDomain: loading modelPath=" + modelPath);
    std::string domainError;
    if (!domain->initialize(modelPath, &domainError))
    {
        errorMessage = domainError.empty()
            ? "Vocoder domain initialization failed without an error detail"
            : juce::String(domainError);
        return nullptr;
    }

    return domain;
}

bool ProcessRenderRuntime::vocoderDomainReadyLocked() const noexcept
{
    return vocoderState_ == VocoderState::Ready && vocoderDomain_ != nullptr;
}

uint64_t ProcessRenderRuntime::waitVocoderReadyEpoch(const ContentRenderService* crs,
                                                     uint64_t laneEpoch)
{
    // 模拟器不加载 hifigan：不投递 Ensure、不等待域，修音回放保持无声。
    if (vocoderOmitted_.load(std::memory_order_acquire))
        return 0;
    uint64_t ensureEpoch = 0;
    {
        std::lock_guard<std::mutex> lock(vocoderMutex_);
        if (vocoderState_ == VocoderState::NotLoaded)
        {
            // 冷启动首位触发：锁内守卫保证多个 worker 只投递一次 Ensure。
            vocoderState_ = VocoderState::Loading;
            ensureEpoch = ++vocoderEpoch_;
        }
    }
    if (ensureEpoch != 0)
    {
        ControlCommand command;
        command.type = ControlCommand::Type::EnsureVocoder;
        command.requestEpoch = ensureEpoch;
        if (!postControlCommand(std::move(command)))
            return 0;
    }

    std::unique_lock<std::mutex> lock(vocoderMutex_);
    domainCv_.wait(lock, [this, crs, laneEpoch] {
        return vocoderState_ == VocoderState::Ready
            || vocoderState_ == VocoderState::Failed
            || vocoderOmitted_.load(std::memory_order_acquire)
            || shuttingDown_.load(std::memory_order_acquire)
            || crs->leaseEpoch() != laneEpoch;
    });
    // 关停优先于一切：域恰好仍 Ready 也不得进入渲染。
    if (shuttingDown_.load(std::memory_order_acquire)
        || vocoderState_ != VocoderState::Ready
        || crs->leaseEpoch() != laneEpoch)
        return 0;
    return vocoderEpoch_;
}

juce::String ProcessRenderRuntime::vocoderFailureReason() const
{
    std::lock_guard<std::mutex> lock(vocoderMutex_);
    if (vocoderUnavailableReason_.isNotEmpty())
        return vocoderUnavailableReason_;
    if (shuttingDown_.load(std::memory_order_acquire))
        return "Vocoder domain is unavailable because the render runtime is shutting down";
    return "Vocoder domain is unavailable";
}

bool ProcessRenderRuntime::acquireVocoderConfigForEpoch(uint64_t epoch, VocoderConfig& out) const
{
    std::lock_guard<std::mutex> lock(vocoderMutex_);
    if (!vocoderDomainReadyLocked() || vocoderEpoch_ != epoch)
        return false;
    out.conditioningBins = vocoderDomain_->getConditioningBins();
    out.conditioningType = vocoderDomain_->getConditioningType();
    out.fMax = vocoderDomain_->getFMax();
    out.melFilterbank = vocoderDomain_->getMelFilterbankSpec();
    out.melLogEps = vocoderDomain_->getMelLogEps();
    out.needsHighFrequencyOriginal = vocoderDomain_->needsHighFrequencyOriginal();
    return true;
}

bool ProcessRenderRuntime::isVocoderEpochCurrentLocked(uint64_t epoch) const noexcept
{
    return vocoderEpoch_ == epoch && vocoderDomainReadyLocked();
}

void ProcessRenderRuntime::retireVocoderDomain()
{
    {
        std::lock_guard<std::mutex> lock(vocoderMutex_);
        vocoderState_ = VocoderState::Loading;
        ++vocoderEpoch_;
        // 中止在途 Run：terminateRun 只置 RunOptions 的终止标志，在域锁内调用，
        // 域不会被并发搬走；执行权在下一段取得，此处不等待 Run 结束。
        if (vocoderDomain_ != nullptr)
        {
            vocoderDomain_->terminateRun();
            // 清除由下一次准入在域锁内完成，退出方不抢执行锁。
            vocoderRunTerminated_.store(true, std::memory_order_release);
        }
    }
    domainCv_.notify_all();

    // 执行权内销毁：此刻没有 worker 在 Run，旧 Session 先于新 Session 释放，
    // 销毁发生在 control 线程。
    std::unique_lock<std::mutex> runLock(vocoderRunMutex_);
    {
        std::unique_ptr<VocoderDomain> retired;
        {
            std::lock_guard<std::mutex> lock(vocoderMutex_);
            retired = std::move(vocoderDomain_);
        }
        retired.reset();
    }
}

void ProcessRenderRuntime::advanceLeaseLane(std::atomic<uint64_t>& epoch)
{
    {
        std::lock_guard<std::mutex> lock(vocoderMutex_);
        epoch.fetch_add(1, std::memory_order_acq_rel);
    }
    domainCv_.notify_all();
}

void ProcessRenderRuntime::abortInFlightVocoderRun(const ContentRenderService* lane)
{
    // 只置终止标志，不取执行权、不清标志。清除由下一次准入在域锁内完成，
    // 因此本方法不会阻塞在别人的 Run 上，也不会让排队者继承终止标志。
    std::lock_guard<std::mutex> lock(vocoderMutex_);
    if (vocoderDomain_ == nullptr)
        return;
    if (activeRunLane_.load(std::memory_order_acquire) != lane)
        return; // 空 = 没有 Run 在跑；别的 lane = 不属于本 lane
    vocoderDomain_->terminateRun();
    vocoderRunTerminated_.store(true, std::memory_order_release);
}

ProcessRenderRuntime::ControlResult ProcessRenderRuntime::reconfigureVocoder(
    const ControlCommand& command,
    juce::String& errorMessage)
{
    VocoderState previousState = VocoderState::NotLoaded;
    uint64_t vocoderEpochAtEntry = 0;
    {
        std::lock_guard<std::mutex> lock(vocoderMutex_);
        if (command.type == ControlCommand::Type::EnsureVocoder
            && vocoderState_ == VocoderState::Ready)
            return ControlResult::Unchanged;
        // 在退役前缀之前采样：此后 retireVocoderDomain 会改写状态与 epoch。
        previousState = vocoderState_;
        vocoderEpochAtEntry = vocoderEpoch_;
    }

    // 退役前缀：置 Loading + 广播 → 中止在途 Run → 取执行权 → 销毁旧域。
    retireVocoderDomain();

    if (command.type == ControlCommand::Type::ResetInferenceBackend) {
        auto& detector = AccelerationDetector::getInstance();
        detector.resetAndDetect(command.forceCpu);
    }

    // 创建在锁外：worker 在 Loading 上等待。旧域已销毁，新旧显存不并存。
    auto newDomain = createVocoderDomain(errorMessage);

    // 模拟器省略 hifigan：回到未加载，不记失败、不广播后端变更。
    if (vocoderOmitted_.load(std::memory_order_acquire))
    {
        {
            std::lock_guard<std::mutex> lock(vocoderMutex_);
            vocoderState_ = VocoderState::NotLoaded;
            vocoderUnavailableReason_ = {};
            ++vocoderEpoch_;
        }
        domainCv_.notify_all();
        return ControlResult::Unchanged;
    }

    bool domainAvailable = false;
    {
        // 发布在执行权内：此刻没有 worker 借用旧指针。
        std::unique_lock<std::mutex> runLock(vocoderRunMutex_);
        std::lock_guard<std::mutex> lock(vocoderMutex_);
        vocoderDomain_ = std::move(newDomain);
        domainAvailable = vocoderDomain_ != nullptr;
        if (domainAvailable)
        {
            vocoderState_ = VocoderState::Ready;
            vocoderUnavailableReason_ = {};
            // 新域的 RunOptions 从未 terminate，标志随新域发布清零。
            vocoderRunTerminated_.store(false, std::memory_order_release);
        }
        else
        {
            vocoderState_ = VocoderState::Failed;
            vocoderUnavailableReason_ = errorMessage.isNotEmpty()
                ? errorMessage
                : juce::String("Vocoder domain initialization failed without an error detail");
        }
        ++vocoderEpoch_;
    }
    domainCv_.notify_all();

    if (!domainAvailable)
    {
        if (errorMessage.isEmpty())
            errorMessage = "Vocoder became unavailable during reconfiguration";
        return ControlResult::Failed;
    }

    // 冷启动身份由状态证明：只有本次 Ensure 置 Loading 时记录的 epoch 仍未被
    // 任何状态跃迁覆盖，才算冷启动首位，不广播后端变更。入队时的开关会过期。
    const bool coldStart =
        command.type == ControlCommand::Type::EnsureVocoder
        && command.requestEpoch != 0
        && previousState == VocoderState::Loading
        && vocoderEpochAtEntry == command.requestEpoch;

    return coldStart ? ControlResult::Unchanged : ControlResult::Changed;
}

bool ProcessRenderRuntime::postControlCommand(ControlCommand command)
{
    bool rejected = false;
    bool lifecycleRejected = false;
    {
        std::lock_guard<std::mutex> lock(controlMutex_);
        // A successful push under controlMutex_ is the acceptance point. Once
        // accepted, the command executes to completion behind the Stop.
        if (!acceptingCommands_)
        {
            AppLogger::error("[ProcessRenderRuntime] rejected control command during shutdown; Failed");
            rejected = true;
            lifecycleRejected = true;
        }
        else
        {
            if (command.type != ControlCommand::Type::Stop
                && controlQueue_.size() >= ProcessRenderRuntime::kMaxControlQueueDepth)
            {
                AppLogger::error("[ProcessRenderRuntime] control queue full; Failed");
                rejected = true;
            }
            else if (command.type == ControlCommand::Type::EnsureVocoder)
            {
                if (ensureVocoderQueued_)
                    return true;
                ensureVocoderQueued_ = true;
            }
            if (!rejected)
                controlQueue_.push_back(std::move(command));
        }
    }

    if (rejected)
    {
        if (!lifecycleRejected && command.type != ControlCommand::Type::Stop)
            failRejectedControlCommand(command);
        auto transaction = std::move(command.transaction);
        auto completion = std::move(command.completion);
        auto completionGate = std::move(command.completionGate);
        // No backend operation ran, so the rejection settles its transaction
        // here. The owner callback remains an independent message completion.
        finishControlTransaction(transaction, "rejected control command");
        if (completion)
        {
            const bool posted = postAsyncCallback(
                [completion = std::move(completion), completionGate, lifecycleRejected]() mutable {
                    const auto invokeCompletion = [&]() {
                        try
                        {
                            completion(lifecycleRejected ? ControlResult::Unchanged : ControlResult::Failed,
                                lifecycleRejected
                                    ? juce::String{}
                                    : juce::String("Vocoder control queue is full"));
                        }
                        catch (...)
                        {
                            AppLogger::error("[ProcessRenderRuntime] rejected control completion threw");
                        }
                    };
                    if (completionGate != nullptr)
                    {
                        CompletionCallbackLease callbackLease(completionGate);
                        if (callbackLease)
                            invokeCompletion();
                    }
                    else
                    {
                        invokeCompletion();
                    }
                });
            if (!posted)
                AppLogger::error("[ProcessRenderRuntime] rejected control completion dispatcher rejected");
        }
        return false;
    }
    startControlWorker();
    controlCv_.notify_one();
    return true;
}

void ProcessRenderRuntime::failRejectedControlCommand(const ControlCommand& command)
{
    // 只有冷启动首位 Ensure 参与了 Loading 阶段；其余被拒命令只回 completion，
    // 域状态与 epoch 都不动，避免结算他人置的 Loading。
    if (command.type != ControlCommand::Type::EnsureVocoder || command.requestEpoch == 0)
        return;
    bool failed = false;
    {
        std::lock_guard<std::mutex> lock(vocoderMutex_);
        // 只结束自己发起的那次 Loading：已 Ready 的域不因被拒的请求降级，
        // 过期请求也不覆盖后来的成功。
        if (vocoderEpoch_ == command.requestEpoch
            && vocoderState_ == VocoderState::Loading)
        {
            vocoderState_ = VocoderState::Failed;
            vocoderUnavailableReason_ = "Vocoder control command was rejected by the control queue";
            ++vocoderEpoch_;
            failed = true;
        }
    }
    if (failed)
        domainCv_.notify_all();
}

void ProcessRenderRuntime::controlWorkerLoop()
{
    while (true)
    {
        ControlCommand command;
        {
            std::unique_lock<std::mutex> lock(controlMutex_);
            controlCv_.wait(lock, [this]() { return !controlQueue_.empty(); });
            command = std::move(controlQueue_.front());
            controlQueue_.pop_front();
            if (command.type == ControlCommand::Type::EnsureVocoder)
                ensureVocoderQueued_ = false;
            if (command.type != ControlCommand::Type::Stop)
                activeTransaction_ = command.transaction;
        }
        if (command.type == ControlCommand::Type::Stop)
        {
            // 与重建共用退役前缀：置非 Ready 并广播 → terminateRun → 执行权内销毁。
            retireVocoderDomain();
            {
                std::lock_guard<std::mutex> lock(vocoderMutex_);
                vocoderState_ = VocoderState::NotLoaded;
                vocoderUnavailableReason_ = {};
                ++vocoderEpoch_;
            }
            domainCv_.notify_all();

            bool posted = false;
            if (command.shutdownPostCompletion)
            {
                const auto generation = command.shutdownGeneration;
                posted = postAsyncCallback([this, generation]() { completeAsyncShutdown(generation); });
            }
            {
                std::lock_guard<std::mutex> lock(shutdownMutex_);
                workerExitDispatchPosted_ = posted;
                workerExited_ = true;
            }
            workerExitCv_.notify_all();
            if (command.shutdownPostCompletion && !posted)
            {
#if defined(JucePlugin_Build_AU) && JucePlugin_Build_AU
                AppLogger::error("[ProcessRenderRuntime] worker-exit dispatcher rejected; synchronously joining");
#else
                AppLogger::emergencyError(
                    "[ProcessRenderRuntime] worker-exit dispatcher rejected; hard lifecycle failure");
                std::terminate();
#endif
            }
            return;
        }

        ControlResult result = ControlResult::Failed;
        juce::String errorMessage;
        try
        {
            result = reconfigureVocoder(command, errorMessage);
        }
        catch (const std::exception& e)
        {
            AppLogger::error("[ProcessRenderRuntime] control command failed: "
                + juce::String(e.what()));
            errorMessage = "Vocoder control command threw std::exception: " + juce::String(e.what());
            result = ControlResult::Failed;
        }
        catch (...)
        {
            AppLogger::error("[ProcessRenderRuntime] control command failed: unknown exception");
            errorMessage = "Vocoder control command threw an unknown exception";
            result = ControlResult::Failed;
        }

        if (result == ControlResult::Failed)
        {
            // 控制路径异常中断了 Loading：结算为 Failed 并唤醒域等待者。
            bool failed = false;
            {
                std::lock_guard<std::mutex> lock(vocoderMutex_);
                if (vocoderState_ == VocoderState::Loading)
                {
                    vocoderState_ = VocoderState::Failed;
                    vocoderUnavailableReason_ = errorMessage.isNotEmpty()
                        ? errorMessage
                        : juce::String("Vocoder control command failed without an error detail");
                    ++vocoderEpoch_;
                    failed = true;
                }
            }
            if (failed)
                domainCv_.notify_all();
        }

        auto transaction = std::move(command.transaction);
        auto completion = std::move(command.completion);
        auto completionGate = std::move(command.completionGate);

        // The worker owns the CRS strong reference release and the single ack.
        // Settlement happens before any message completion.
        finishControlTransaction(transaction, result == ControlResult::Changed
            ? "worker changed backend"
            : "worker completed command");
        {
            std::lock_guard<std::mutex> lock(controlMutex_);
            if (activeTransaction_ == transaction)
                activeTransaction_.reset();
        }

        if (result == ControlResult::Changed)
            postBackendChangeNotification();

        if (!completion)
            continue;

        const bool posted = postAsyncCallback(
            [completion = std::move(completion), result, errorMessage, completionGate]() mutable {
                const auto invokeCompletion = [&]() {
                    try
                    {
                        completion(result, errorMessage);
                    }
                    catch (const std::exception& e)
                    {
                        AppLogger::error("[ProcessRenderRuntime] control completion threw: "
                            + juce::String(e.what()));
                    }
                    catch (...)
                    {
                        AppLogger::error("[ProcessRenderRuntime] control completion threw unknown exception");
                    }
                };
                if (completionGate != nullptr)
                {
                    CompletionCallbackLease callbackLease(completionGate);
                    if (callbackLease)
                        invokeCompletion();
                }
                else
                {
                    invokeCompletion();
                }
            });
        if (!posted)
            AppLogger::error("[ProcessRenderRuntime] control completion dispatcher rejected");
    }
}

bool ProcessRenderRuntime::resetInferenceBackend(bool forceCpu,
                                                 std::shared_ptr<ContentRenderService> crs,
                                                 ControlCompletion completion,
                                                 std::shared_ptr<CompletionGate> completionGate)
{
    ControlCommand command;
    command.type = ControlCommand::Type::ResetInferenceBackend;
    command.forceCpu = forceCpu;
    command.transaction = std::make_shared<ControlTransaction>();
    command.transaction->crs = std::move(crs);
    command.completion = std::move(completion);
    command.completionGate = std::move(completionGate);
    return postControlCommand(std::move(command));
}

void ProcessRenderRuntime::resetVocoder(std::shared_ptr<ContentRenderService> crs,
                                        ControlCompletion completion)
{
    ControlCommand command;
    command.type = ControlCommand::Type::ResetVocoder;
    command.transaction = std::make_shared<ControlTransaction>();
    command.transaction->crs = std::move(crs);
    command.completion = std::move(completion);
    postControlCommand(std::move(command));
}

bool ProcessRenderRuntime::isVocoderReady() const noexcept
{
    std::lock_guard<std::mutex> lock(vocoderMutex_);
    return vocoderState_ == VocoderState::Ready;
}

bool ProcessRenderRuntime::isVocoderReconfiguring() const noexcept
{
    std::lock_guard<std::mutex> lock(vocoderMutex_);
    return vocoderState_ == VocoderState::Loading;
}

std::size_t ProcessRenderRuntime::controlQueueDepth() const noexcept
{
    std::lock_guard<std::mutex> lock(controlMutex_);
    return controlQueue_.size();
}

bool ProcessRenderRuntime::hasActiveTransaction() const noexcept
{
    std::lock_guard<std::mutex> lock(controlMutex_);
    return activeTransaction_ != nullptr;
}

uint64_t ProcessRenderRuntime::vocoderEpoch() const noexcept
{
    std::lock_guard<std::mutex> lock(vocoderMutex_);
    return vocoderEpoch_;
}

int ProcessRenderRuntime::ownerCount() const noexcept
{
    std::lock_guard<std::mutex> lock(shutdownMutex_);
    return ownerCount_;
}

bool ProcessRenderRuntime::isControlWorkerJoinable() const noexcept
{
    std::lock_guard<std::mutex> lock(shutdownMutex_);
    return controlWorker_.joinable();
}

void ProcessRenderRuntime::processChunkRenderJob(std::shared_ptr<ContentRenderService> crs,
                                                  RenderJob& job,
                                                  bool lightPitchEnabled,
                                                  CompletionContext completion)
{
    completion.contentRevision = job.contentRevision;
    completion.renderCache = job.renderCache;
    const auto failureCache = job.renderCache;
    const auto failureStartSample = job.startSample;
    const auto failureRevision = job.targetRevision;
    const auto failureContentKey = job.contentKey;
    const auto failFrozen = [&](const juce::String& reason,
                                FailureSettlement mode = FailureSettlement::Notify) {
        failChunk(completion, failureCache.get(), failureStartSample,
                  failureRevision, failureContentKey, reason, mode);
    };

    if (shuttingDown_.load(std::memory_order_acquire))
    {
        failFrozen("Render runtime is shutting down", FailureSettlement::Silent);
        return;
    }

    const uint64_t laneEpoch = job.leaseEpochAtClaim;
    try
    {
    if (job.renderCache == nullptr || !job.contentSnapshot || !job.audioBuffer)
    {
        failFrozen("Render precondition failed: "
            + juce::String(job.renderCache == nullptr ? "RenderCache is unavailable; " : "")
            + juce::String(!job.contentSnapshot ? "content snapshot is unavailable; " : "")
            + juce::String(!job.audioBuffer ? "audio buffer is unavailable" : ""));
        return;
    }

    const auto contentSnap = job.contentSnapshot;

    auto pitchCurve = contentSnap->pitchCurve;

    std::vector<float> monoAudio;
    std::vector<float> vocoderF0;
    std::vector<float> vocoderUv;

    const double relChunkStartSec = TimeCoordinate::samplesToSeconds(
        job.startSample, RenderCache::kSampleRate);
    auto coreJob = std::move(job);
    FrozenRenderBoundaries boundaries;
    int numFrames = 0;
    bool clipFound = false;
    bool boundariesFrozen = false;

    if (coreJob.audioBuffer != nullptr)
    {
        // 边界冻结使用唯一渲染 hop（RenderChunkPlanner::kRenderHopSize），与
        // Vocoder domain 配置无关；vocoder 配置延后到真实 mel/vocoder 分支前获取。
        const int audioNumSamples = coreJob.audioBuffer->getNumSamples();
        const int audioNumChannels = coreJob.audioBuffer->getNumChannels();

        if (freezeRenderBoundaries(audioNumSamples,
                                   coreJob.startSample,
                                   coreJob.endSampleExclusive,
                                   RenderChunkPlanner::kRenderHopSize,
                                   boundaries))
        {
            boundariesFrozen = true;
            if (audioNumChannels > 0)
            {
                numFrames = boundaries.frameCount;
                monoAudio.resize(static_cast<size_t>(boundaries.synthSampleCount), 0.0f);
                const float* ch0 = coreJob.audioBuffer->getReadPointer(0);
                for (int64_t i = 0; i < boundaries.publishSampleCount; ++i)
                    monoAudio[static_cast<size_t>(i)] = ch0[static_cast<int>(boundaries.trueStartSample + i)];
                ChannelLayoutLog::logChunkRender(
                    static_cast<juce::int64>(coreJob.contentKey.objectId),
                    audioNumChannels);
                clipFound = true;
            }
        }
    }
    if (!boundariesFrozen)
    {
        // claim 身份不成立：以原始 claim 结算失败，不推诿给其他代际。
        failFrozen("Render chunk boundaries could not be frozen (startSample="
                   + juce::String(coreJob.startSample)
                   + ", endSampleExclusive=" + juce::String(coreJob.endSampleExclusive)
                   + ", audioSamples=" + juce::String(coreJob.audioBuffer->getNumSamples())
                   + ", hopSize=" + juce::String(RenderChunkPlanner::kRenderHopSize) + ")");
        return;
    }
    if (!clipFound || monoAudio.empty() || numFrames <= 0)
    {
        // 无原始音频可发布：保持既有失败语义
        failFrozen("Render audio chunk could not be prepared for publication (clipFound="
                   + juce::String(clipFound ? "true" : "false")
                   + ", monoSamples=" + juce::String(static_cast<juce::int64>(monoAudio.size()))
                   + ", frames=" + juce::String(numFrames) + ")");
        return;
    }

    const auto decision = decideRoute(*contentSnap, boundaries, lightPitchEnabled);
    if (decision.failureReason.isNotEmpty())
    {
        failFrozen(decision.failureReason);
        return;
    }

    RenderRoute route = decision.route;
    std::vector<float> publishedAudio;
    uint64_t vocoderEpoch = 0;
    const double trueStartSeconds = decision.trueStartSeconds;
    const double hopDuration = decision.hopDuration;
    const int f0StartFrame = decision.f0StartFrame;
    const int numF0Frames = decision.numF0Frames;
    const double f0FrameRate = decision.f0FrameRate;
    const double firstSampleFramePhase = decision.firstSampleFramePhase;

    if (route == RenderRoute::Raw)
        publishedAudio.assign(monoAudio.begin(),
                              monoAudio.begin() + static_cast<size_t>(boundaries.publishSampleCount));

    if (route == RenderRoute::AutoTune)
    {
        const auto& originalF0Full = pitchCurve->getOriginalF0();
        const int originalF0Size = static_cast<int>(originalF0Full.size());
        const int safeNumF0Frames = std::min(numF0Frames, originalF0Size - f0StartFrame);
        AutoTunePitchShifter autoTuneShifter(RenderCache::kSampleRate);

        // Lightweight target track: explicit correction frames carry
        // their absolute corrected F0, unedited frames stay 0 (no
        // correction request => rate 1). The detector period remains
        // the only source measure, so an FCPE octave error cannot be
        // published as a transposition in unedited regions.
        std::vector<float> autoTuneTargetF0(
            static_cast<size_t>(safeNumF0Frames), 0.0f);
        pitchCurve->forEachCorrectionF0Span(
            f0StartFrame, f0StartFrame + safeNumF0Frames,
            [&autoTuneTargetF0, f0StartFrame](
                int frameIndex, const float* values, int spanLength)
            {
                if (values == nullptr)
                    return;
                const int offset = frameIndex - f0StartFrame;
                for (int k = 0; k < spanLength; ++k)
                    autoTuneTargetF0[static_cast<size_t>(offset + k)] =
                        values[static_cast<size_t>(k)];
            });
        // Supply the source context needed by the pitch resampler:
        // preceding waveform history for cycle transitions and future
        // samples for aligned band-limited interpolation.
        float shifterLookahead[AutoTunePitchShifter::kLookaheadSamples] = {};
        int shifterLookaheadSamples = 0;
        const float* shifterLookbehind = nullptr;
        int shifterLookbehindSamples = 0;
        {
            const int64_t clipNumSamples = coreJob.audioBuffer->getNumSamples();
            const int64_t tailStart = boundaries.trueStartSample + boundaries.publishSampleCount;
            const float* clipCh0 = coreJob.audioBuffer->getReadPointer(0);
            const int64_t avail = std::clamp<int64_t>(
                clipNumSamples - tailStart, 0, AutoTunePitchShifter::kLookaheadSamples);
            shifterLookaheadSamples = static_cast<int>(avail);
            for (int64_t i = 0; i < avail; ++i)
                shifterLookahead[i] = clipCh0[tailStart + i];

            // 周期检测器需要完整 coarse window 及其因果 FIR 历史，
            // 其固定上下文长度由 detector 自身声明。
            const int lookbehindCapacity =
                AutoTunePeriodDetector::kRequiredLookbehindSamples
                + AutoTunePitchShifter::kLookaheadSamples + 2;
            const int64_t lookbehindStart = std::max<int64_t>(
                0, boundaries.trueStartSample - lookbehindCapacity);
            shifterLookbehind = clipCh0 + lookbehindStart;
            shifterLookbehindSamples = static_cast<int>(
                boundaries.trueStartSample - lookbehindStart);
        }

        // Chunk-local 双阶段周期检测：downsampled lag 粗搜 + full-rate
        // V=E-2H 局部精搜，逐样本输出 period/valid 影子源交给 shifter。
        // FCPE hint 覆盖完整 originalF0 轨道；phase 把 input[0] 定位到
        // 该全局帧网格，使真实 lookbehind 落到它所属的 hint 帧。
        const int detectorNumSamples = static_cast<int>(boundaries.publishSampleCount);
        // UV/V is decided by the waveform detector itself.  RMVPE's
        // originalF0 remains the editable source/target track, but it
        // must not gate the AutoTune detector's periodicity analysis.
        const std::vector<AutoTunePeriodDetector::DetectedPeriod>
            detectorFrames = AutoTunePeriodDetector::analyze(
                shifterLookbehind, shifterLookbehindSamples,
                monoAudio.data(), detectorNumSamples,
                RenderCache::kSampleRate,
                originalF0Full.data(), originalF0Size, f0FrameRate,
                static_cast<double>(f0StartFrame) + firstSampleFramePhase);

        // snapMode 逐帧轨道：默认锁定（DSP 跳过 EMA 直接锁目标），只有
        // retuneSpeed < 1.0 的音符命中其时间区间的帧才切到 EMA。远处慢速
        // 音符不再改变本块 100% 修音音符的音频。
        const double f0SecondsPerFrame = static_cast<double>(pitchCurve->getHopSize())
            / pitchCurve->getSampleRate();
        const std::unique_ptr<bool[]> snapModeFrames = OpenTune::buildSnapModeTrack(
            contentSnap->notes, f0SecondsPerFrame, f0StartFrame, safeNumF0Frames);

        auto repair = autoTuneShifter.shiftChunkWithOctaveRepair(
            monoAudio.data(),
            detectorNumSamples,
            originalF0Full.data() + f0StartFrame,
            autoTuneTargetF0.data(),
            safeNumF0Frames,
            f0FrameRate,
            firstSampleFramePhase,
            shifterLookahead,
            shifterLookaheadSamples,
            shifterLookbehind,
            shifterLookbehindSamples,
            detectorFrames.data(),
            detectorNumSamples,
            snapModeFrames.get());

        // 轻量移调未满足 ±75 音分合同或输出长度不符时，记录失败
        // 并沿自然 fall-through 进入 vocoder 全量渲染，不发布空音频。
        const auto shiftedAudioSamples = repair.audio.size();
        if (!repair.success
            || shiftedAudioSamples != static_cast<size_t>(boundaries.publishSampleCount))
        {
            AppLogger::warn("RenderWorker: AutoTune pitch-shift contract not met, falling through to vocoder (startSample="
                + juce::String(boundaries.trueStartSample)
                + ", expectedSamples=" + juce::String(boundaries.publishSampleCount)
                + ", bestOctave=" + juce::String(repair.octave)
                + ", targetErrorCents=" + juce::String(repair.targetErrorCents, 3)
                + ", continuityCents=" + juce::String(repair.continuityCents, 3)
                + ", actualSamples=" + juce::String(static_cast<juce::int64>(shiftedAudioSamples))
                + ", revision=" + juce::String(static_cast<juce::int64>(coreJob.targetRevision)) + ")");
            route = RenderRoute::Vocoder;
        }
        else
        {
            publishedAudio = std::move(repair.audio);
        }
    }

    if (route == RenderRoute::Vocoder)
    {
        // 域就绪等待：Raw/Blank 与轻量产物已在上方产出，绝不触发模型加载。
        // 冷启动时由本次等待触发唯一的 EnsureVocoder。
        vocoderEpoch = waitVocoderReadyEpoch(crs.get(), laneEpoch);
        if (vocoderEpoch == 0)
        {
            if (crs->leaseEpoch() != laneEpoch)
                failFrozen("Render lane retired while waiting for the vocoder domain",
                           FailureSettlement::Silent);
            else if (shuttingDown_.load(std::memory_order_acquire))
                failFrozen(vocoderFailureReason(), FailureSettlement::Silent);
            else
                failFrozen(vocoderFailureReason());
            return;
        }

        // 配置从同代域快照读取：与随后的 Run 属于同一 domain，不存在跨域混用。
        VocoderConfig vocoderCfg;
        if (!acquireVocoderConfigForEpoch(vocoderEpoch, vocoderCfg))
        {
            failFrozen("Vocoder domain changed before the conditioning was computed",
                       FailureSettlement::Silent);
            return;
        }

        const int conditioningBins = vocoderCfg.conditioningBins;
        const float fMax = vocoderCfg.fMax;
        if (conditioningBins <= 0)
        {
            failFrozen("Vocoder conditioning bin count is invalid (bins="
                       + juce::String(conditioningBins) + ")");
            return;
        }

        MelSpectrogramConfig conditioningConfig;
        conditioningConfig.sampleRate = static_cast<int>(RenderCache::kSampleRate);
        conditioningConfig.nMels = conditioningBins;
        conditioningConfig.fMax = fMax;
        conditioningConfig.melFilterbank = vocoderCfg.melFilterbank;
        conditioningConfig.logEps = vocoderCfg.melLogEps;

        const bool linearSpec = vocoderCfg.conditioningType == VocoderConditioningType::LogLinearSpec;
        std::vector<float> conditioning;
        int actualFrames = 0;
        std::optional<HybridRenderPayload> hybridPayload;
        if (vocoderCfg.needsHighFrequencyOriginal)
        {
            if (linearSpec)
            {
                failFrozen("High-frequency original rendering requires a LogMel vocoder");
                return;
            }

            // Hybrid model, current-training-config estimate: ~14 mel-frame convolutional
            // receptive-field radius (conv_pre + five upsampling ResBlock1 stages).
            constexpr int hybridContextFrames = 15;
            const auto& originalF0 = pitchCurve->getOriginalF0();
            auto sourceF0Track = originalF0;
            OpenTune::fillF0GapsForVocoder(sourceF0Track);
            auto effectiveTrack = materializeEffectiveF0Range(
                *contentSnap, 0, static_cast<int>(originalF0.size()));
            OpenTune::fillF0GapsForVocoder(effectiveTrack, pitchCurve->getErasedRanges());

            const int64_t clipSamples = coreJob.audioBuffer->getNumSamples();
            const int64_t clipFrames = (clipSamples + RenderChunkPlanner::kRenderHopSize - 1)
                / RenderChunkPlanner::kRenderHopSize;
            const int64_t contextStartFrame = std::max<int64_t>(0,
                boundaries.trueStartSample / RenderChunkPlanner::kRenderHopSize - hybridContextFrames);
            const int64_t contextEndFrame = std::min<int64_t>(clipFrames,
                (boundaries.trueEndSample + RenderChunkPlanner::kRenderHopSize - 1)
                    / RenderChunkPlanner::kRenderHopSize + hybridContextFrames);
            const int contextFrames = static_cast<int>(contextEndFrame - contextStartFrame);
            const auto& erasedRanges = pitchCurve->getErasedRanges();
            const auto isErased = [&erasedRanges](int frame) {
                return std::any_of(erasedRanges.begin(), erasedRanges.end(),
                    [frame](const F0FrameRange& range) {
                        return frame >= range.startFrame && frame < range.endFrameExclusive;
                    });
            };
            const auto interpolateTrack = [](const std::vector<float>& track, double position) {
                if (position < 0.0)
                    return 0.0f;
                const int first = static_cast<int>(position);
                if (first >= static_cast<int>(track.size()))
                    return 0.0f;
                const int second = std::min(first + 1, static_cast<int>(track.size()) - 1);
                const float value0 = track[static_cast<size_t>(first)];
                const float value1 = track[static_cast<size_t>(second)];
                if (value0 > 0.0f && value1 > 0.0f)
                {
                    const double fraction = position - first;
                    return static_cast<float>(std::exp(
                        std::log(value0) * (1.0 - fraction) + std::log(value1) * fraction));
                }
                return value0 > 0.0f ? value0 : value1;
            };

            const int64_t contextStartSample = contextStartFrame * RenderChunkPlanner::kRenderHopSize;

            std::vector<float> sourceF0(static_cast<size_t>(contextFrames), 0.0f);
            std::vector<uint8_t> voicedFrames(static_cast<size_t>(contextFrames), 0);
            vocoderF0.assign(static_cast<size_t>(contextFrames), 0.0f);
            vocoderUv.assign(static_cast<size_t>(contextFrames), 0.0f);
            for (int i = 0; i < contextFrames; ++i)
            {
                const int64_t globalMelFrame = contextStartFrame + i;
                const double framePosition = static_cast<double>(globalMelFrame)
                    * RenderChunkPlanner::kRenderHopSize / RenderCache::kSampleRate * f0FrameRate;
                if (framePosition < 0.0)
                    continue;
                const int first = static_cast<int>(framePosition);
                if (first >= static_cast<int>(originalF0.size()))
                    continue;
                const int second = std::min(first + 1, static_cast<int>(originalF0.size()) - 1);
                const int nearest = static_cast<int>(std::nearbyint(framePosition));
                const bool voiced = nearest >= 0 && nearest < static_cast<int>(originalF0.size())
                    && originalF0[static_cast<size_t>(nearest)] > 0.0f
                    && !isErased(nearest);
                voicedFrames[static_cast<size_t>(i)] = voiced ? 1 : 0;
                vocoderUv[static_cast<size_t>(i)] = voiced ? 1.0f : 0.0f;
                sourceF0[static_cast<size_t>(i)] = interpolateTrack(sourceF0Track, framePosition);
                const bool erasedFirst = isErased(first);
                const bool erasedSecond = isErased(second);
                if (erasedFirst || erasedSecond)
                    continue;

                vocoderF0[static_cast<size_t>(i)] = interpolateTrack(effectiveTrack, framePosition);
            }

            std::vector<float> cleanAudio;
            hybridPayload.emplace();
            const float* sourceAudio = coreJob.audioBuffer->getReadPointer(0);
            auto extracted = extractAperiodicHigh(
                sourceAudio, static_cast<size_t>(clipSamples), sourceF0, voicedFrames,
                static_cast<size_t>(contextStartFrame), static_cast<size_t>(clipFrames));
            cleanAudio.resize(extracted.alignedAudio.size());
            for (size_t i = 0; i < cleanAudio.size(); ++i)
                cleanAudio[i] = extracted.alignedAudio[i] - extracted.residual[i];
            hybridPayload->sourceAudio = std::move(extracted.alignedAudio);
            hybridPayload->residual = std::move(extracted.residual);
            auto cleanConditioning = computeLogMelSpectrogram(
                cleanAudio.data(), static_cast<int>(cleanAudio.size()), contextFrames,
                conditioningConfig);
            if (!cleanConditioning.ok())
            {
                failFrozen(juce::String(cleanConditioning.error().fullMessage()));
                return;
            }
            conditioning = std::move(cleanConditioning).value();
            actualFrames = static_cast<int>(conditioning.size() / conditioningConfig.nMels);

            hybridPayload->voicedSamples.resize(hybridPayload->sourceAudio.size(), 0);
            for (size_t i = 0; i < hybridPayload->voicedSamples.size(); ++i)
            {
                const int64_t globalSample = contextStartSample + static_cast<int64_t>(i);
                const double framePosition = static_cast<double>(globalSample)
                    / RenderCache::kSampleRate * f0FrameRate;
                const int nearest = static_cast<int>(std::nearbyint(framePosition));
                const bool voiced = globalSample < clipSamples
                    && nearest >= 0 && nearest < static_cast<int>(originalF0.size())
                    && originalF0[static_cast<size_t>(nearest)] > 0.0f
                    && !isErased(nearest);
                hybridPayload->voicedSamples[i] = voiced ? 1 : 0;
            }
            hybridPayload->globalSampleOffset = contextStartSample;
            hybridPayload->synthesisOffsetSamples = static_cast<size_t>(
                boundaries.trueStartSample - contextStartSample);
            hybridPayload->publishSampleCount = static_cast<size_t>(boundaries.publishSampleCount);
        }
        else
        {
            auto conditioningResult = linearSpec
                ? computeLogLinearSpectrogram(monoAudio.data(),
                                              static_cast<int>(monoAudio.size()),
                                              numFrames,
                                              conditioningConfig)
                : computeLogMelSpectrogram(monoAudio.data(),
                                           static_cast<int>(monoAudio.size()),
                                           numFrames,
                                           conditioningConfig);
            if (!conditioningResult.ok())
            {
                failFrozen(juce::String(conditioningResult.error().fullMessage()));
                return;
            }

            conditioning = std::move(conditioningResult).value();
            actualFrames = static_cast<int>(conditioning.size() / conditioningConfig.nMels);

            // Gap filling remains the ordinary vocoder's complete-timeline conditioning rule.
            const auto& originalF0 = pitchCurve->getOriginalF0();
            auto vocoderSourceF0 = materializeEffectiveF0Range(
                *contentSnap, 0, static_cast<int>(originalF0.size()));
            const auto preFillF0 = vocoderSourceF0;
            OpenTune::fillF0GapsForVocoder(vocoderSourceF0, pitchCurve->getErasedRanges());

            vocoderF0.assign(static_cast<size_t>(actualFrames), 0.0f);
            vocoderUv.assign(static_cast<size_t>(actualFrames), 0.0f);
            for (int i = 0; i < actualFrames; ++i)
            {
                const double melTimeSec = trueStartSeconds + i * hopDuration;
                const double srcPos = melTimeSec * f0FrameRate - static_cast<double>(f0StartFrame);
                if (srcPos < 0.0)
                    continue;
                const int srcIdx0 = static_cast<int>(srcPos);
                if (srcIdx0 >= numF0Frames)
                    continue;
                const int srcIdx1 = std::min(srcIdx0 + 1, numF0Frames - 1);
                const double frac = srcPos - static_cast<double>(srcIdx0);
                const int globalIdx0 = f0StartFrame + srcIdx0;
                const int globalIdx1 = f0StartFrame + srcIdx1;
                const auto isErased = [&](int frame) {
                    return std::any_of(pitchCurve->getErasedRanges().begin(), pitchCurve->getErasedRanges().end(),
                        [frame](const F0FrameRange& range) { return frame >= range.startFrame && frame < range.endFrameExclusive; });
                };
                const bool erased0 = isErased(globalIdx0);
                const bool erased1 = isErased(globalIdx1);
                const float f0_0 = erased0 ? 0.0f : (globalIdx0 >= 0
                    && globalIdx0 < static_cast<int>(vocoderSourceF0.size())
                    ? vocoderSourceF0[static_cast<size_t>(globalIdx0)] : 0.0f);
                const float f0_1 = erased1 ? 0.0f : (globalIdx1 >= 0
                    && globalIdx1 < static_cast<int>(vocoderSourceF0.size())
                    ? vocoderSourceF0[static_cast<size_t>(globalIdx1)] : 0.0f);
                if (erased0 || erased1)
                    vocoderF0[static_cast<size_t>(i)] = 0.0f;
                else if (f0_0 > 0.0f && f0_1 > 0.0f)
                    vocoderF0[static_cast<size_t>(i)] =
                        static_cast<float>(std::exp(std::log(f0_0) * (1.0 - frac) + std::log(f0_1) * frac));
                else if (f0_0 > 0.0f)
                    vocoderF0[static_cast<size_t>(i)] = f0_0;
                else if (f0_1 > 0.0f)
                    vocoderF0[static_cast<size_t>(i)] = f0_1;

                const bool voiced0 = globalIdx0 >= 0
                    && globalIdx0 < static_cast<int>(preFillF0.size())
                    && preFillF0[static_cast<size_t>(globalIdx0)] > 0.0f;
                const bool voiced1 = globalIdx1 >= 0
                    && globalIdx1 < static_cast<int>(preFillF0.size())
                    && preFillF0[static_cast<size_t>(globalIdx1)] > 0.0f;
                vocoderUv[static_cast<size_t>(i)] = (erased0 || erased1) ? 0.0f : ((voiced0 || voiced1) ? 1.0f : 0.0f);
            }
        }

        // ---- 阶段 A：执行（持执行权；此处不做任何逐样本后处理）----
        std::vector<float> synthAudio;
        {
            std::unique_lock<std::mutex> runLock(vocoderRunMutex_);
            VocoderDomain* domain = nullptr;
            bool admitted = false;
            {
                std::lock_guard<std::mutex> lock(vocoderMutex_);
                // 域代际与 lane 代际必须同时有效：撤租后到达的 job 不得进入 Run。
                admitted = isVocoderEpochCurrentLocked(vocoderEpoch)
                    && crs->leaseEpoch() == laneEpoch;
                if (admitted)
                {
                    domain = vocoderDomain_.get();
                    // 上一次退役或退出中止留下的终止标志由本次准入负责清除：
                    // 让"清除"发生在真正要使用 options 的线程上，避免退出方与下一个
                    // 准入者抢执行锁、以及排队者继承粘性标志。
                    if (vocoderRunTerminated_.load(std::memory_order_acquire))
                    {
                        domain->unsetTerminate();
                        vocoderRunTerminated_.store(false, std::memory_order_release);
                    }
                    activeRunLane_.store(crs.get(), std::memory_order_release);
                }
            }
            if (!admitted)
            {
                runLock.unlock();
                failFrozen("Vocoder domain or render lane changed before the run",
                           FailureSettlement::Silent);
                return;
            }

            AppLogger::log("VocoderTrace: run start f0_frames=" + juce::String(vocoderF0.size()));
            auto synth = domain->synthesize(
                vocoderF0, vocoderUv,
                conditioning.empty() ? nullptr : conditioning.data(), conditioning.size());
            AppLogger::log("VocoderTrace: run end samples="
                + juce::String(static_cast<juce::int64>(synth.ok() ? synth.value().size() : 0)));
            {
                std::lock_guard<std::mutex> lock(vocoderMutex_);
                activeRunLane_.store(nullptr, std::memory_order_release);
            }
            runLock.unlock();
            if (!synth.ok())
            {
                // SetTerminate 让 Run 以 OperationCancelled 返回：后端切换与退出期的
                // 中止不是产品失败，按 Silent 结算，宿主不会把 segment 永久置 Failed。
                const auto& error = synth.error();
                const bool cancelled = error.code == ErrorCode::OperationCancelled;
                AppLogger::error("ChunkRender: vocoder failed objId="
                    + juce::String(static_cast<juce::int64>(coreJob.contentKey.objectId))
                    + " error=" + juce::String(error.fullMessage()));
                failFrozen(juce::String(error.fullMessage()),
                           cancelled ? FailureSettlement::Silent : FailureSettlement::Notify);
                return;
            }
            synthAudio = std::move(synth).value();
        }

        // ---- 阶段 B：混音与裁剪（不持锁）----
        bool prepared = false;
        if (hybridPayload.has_value())
        {
            publishedAudio = mixHybridRender(synthAudio, *hybridPayload);
            prepared = publishedAudio.size() == static_cast<size_t>(boundaries.publishSampleCount);
        }
        else
        {
            prepared = preparePublishedAudioFromSynthesis(boundaries, synthAudio, publishedAudio);
        }
        if (!prepared)
        {
            failFrozen((hybridPayload.has_value()
                ? juce::String("Hybrid vocoder synthesis context or crop length mismatch (expectedSamples=")
                : juce::String("Vocoder synthesis output length mismatch (expected="))
                + juce::String(hybridPayload.has_value()
                    ? boundaries.publishSampleCount : boundaries.synthSampleCount)
                + ", actual=" + juce::String(static_cast<juce::int64>(synthAudio.size())) + ")");
            return;
        }
    }

    // 阶段 B（续）：per-note EQ 是发布前唯一后处理，位于音量包络之前。
    if (route != RenderRoute::Blank)
        publishedAudio = applyPerNoteEq(contentSnap->notes, boundaries, std::move(publishedAudio));

    // ---- 阶段 C：候选就绪 + 域锁内短提交 ----
    // 候选（PCM 预算、canonical 快照、被替代 owner）在域锁外构建；域锁内只复核
    // 双代际、写 chunk 状态并发布候选。prepared 收尾在域锁外由 finish() 完成。
    // 事务在走完 finish/丢弃后先析构，再进入失败结算（结算需要 cache 写事务）。
    bool retired = false;
    RenderCache::ChunkRenderResult publishResult = RenderCache::ChunkRenderResult::Stale;
    const std::size_t publishedAudioSamples = publishedAudio.size();
    {
        auto completionTx = coreJob.renderCache->prepareChunkCompletion(
            route == RenderRoute::Blank ? coreJob.startSample : boundaries.trueStartSample,
            boundaries.trueEndSample,
            coreJob.targetRevision,
            route == RenderRoute::Blank
                ? std::optional<std::vector<float>>{}
                : std::optional<std::vector<float>>(std::move(publishedAudio)));
        {
            std::unique_lock<std::mutex> domainLock(vocoderMutex_, std::defer_lock);
            if (route == RenderRoute::Vocoder)
            {
                domainLock.lock();
                retired = !isVocoderEpochCurrentLocked(vocoderEpoch)
                    || crs->leaseEpoch() != laneEpoch;
            }
            if (!retired)
                completionTx.commit();
        }
        if (!retired)
            publishResult = completionTx.finish();
    }

    if (route == RenderRoute::AutoTune)
        AppLogger::debug("RenderWorker: AutoTune pitch-shift chunk objId="
            + juce::String(static_cast<juce::int64>(coreJob.contentKey.objectId))
            + " start=" + juce::String(relChunkStartSec, 3));

    if (retired)
    {
        failFrozen("Vocoder domain retired during run", FailureSettlement::Silent);
        return;
    }
    if (publishResult == RenderCache::ChunkRenderResult::Stale)
        return;
    if (publishResult != RenderCache::ChunkRenderResult::Published)
    {
        const auto source = route == RenderRoute::Raw ? juce::String("raw")
            : route == RenderRoute::AutoTune ? juce::String("AutoTune")
            : juce::String("synthesized");
        const auto publishFailureReason =
            route == RenderRoute::Blank
                ? juce::String("RenderCache could not publish the blank-settled state because its memory limit was exceeded")
                : publishResult == RenderCache::ChunkRenderResult::InvalidInput
                ? juce::String("RenderCache rejected ") + source
                    + " audio as invalid input (startSample="
                    + juce::String(boundaries.trueStartSample) + ", endSampleExclusive="
                    + juce::String(boundaries.trueEndSample) + ", expectedSamples="
                    + juce::String(boundaries.publishSampleCount) + ", actualSamples="
                    + juce::String(static_cast<juce::int64>(publishedAudioSamples))
                    + ", revision=" + juce::String(static_cast<juce::int64>(coreJob.targetRevision)) + ")"
                : juce::String("RenderCache could not publish ") + source
                    + " audio because its memory limit was exceeded (samples="
                    + juce::String(static_cast<juce::int64>(publishedAudioSamples)) + ")";
        failFrozen(publishFailureReason);
        return;
    }
    notifyChunkSettled(completion, coreJob);
    }
    catch (const std::exception& e)
    {
        failFrozen("Render processing threw std::exception: " + juce::String(e.what()));
    }
    catch (...)
    {
        failFrozen("Render processing threw an unknown exception");
    }
}

} // namespace OpenTune
