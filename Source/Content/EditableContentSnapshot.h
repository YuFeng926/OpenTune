#pragma once
#include "NativePcmSource.h"
#include "../Utils/SourceWindow.h"
#include "../Utils/Note.h"
#include "../Utils/AutomationLane.h"
#include "../Utils/PitchCurve.h"
#include "../Utils/TimeGrid.h"
#include "../Utils/PitchShiftSettings.h"
#include "../Utils/ContentAnalysisState.h"
#include "../Utils/SilentGapDetector.h"
#include "../Utils/DetectedKey.h"
#include "../DSP/ReferenceFeatures.h"
#include "NoteIndex.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <memory>
#include <string>
#include <vector>
#include <cstdint>

namespace OpenTune {

/** 分析网格默认值：F0 提取器的 hop 与采样率（160 @ 16 kHz）。曲线尚不可用时，
 *  控制面按此网格报告帧长。 */
constexpr int    kAnalysisDefaultHopSize = 160;
constexpr double kAnalysisDefaultSampleRate = 16000.0;

struct EditableContentSnapshot
{
    SourceWindow sourceWindow;

    // canonical 渲染输入（44.1 kHz 编辑域），大量编辑消费者直接使用。
    // audioBuffer 本地 sample 0 对应全局 source sample 网格上的 firstCanonicalSample。
    std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer;
    double audioSampleRate{0.0};  // 与 audioBuffer 绑定
    uint64_t audioRevision{0};

    // 原始采样率 PCM 值元数据与全局 source 网格位置。
    NativePcmSource nativeSource;
    int64_t firstCanonicalSample{0};

    std::vector<Note> notes;
    // 快照所属内容的不可变读索引（由 owner 在发布快照时填入同一缓存指针）；投影本身不构建索引。
    // Control 读取的快照必须携带该索引（当前只解析 StandaloneClip 内容）。
    std::shared_ptr<const NoteIndex> noteIndex;
    std::shared_ptr<const PitchCurveSnapshot> pitchCurve;
    // Snapshot identity follows ContentState: an empty/new snapshot still has
    // a non-null identity grid rather than using nullptr as a sentinel.
    std::shared_ptr<const TimeGridSnapshot> timeGrid{TimeGridSnapshot::bootstrapIdentity()};
    PitchShiftSettings pitchShiftSettings;

    OriginalF0State originalF0State{OriginalF0State::NotRequested};
    std::string originalF0FailureReason;
    DetectedKey detectedKey;
    std::vector<SilentGap> silentGaps;
    // 与 AnalysisState 同一完成真值：区分“分析完且零静音段”与“尚未分析”。
    bool silentGapsAnalyzed{false};
    ReferenceFeatureSet referenceFeatures;
    AutomationLane volumeEnvelope;

    uint64_t notesRevision{0};
    bool noteTopologyInitialized{false};  // 内容是否经历过至少一次音符拓扑提交（含合法空结果）
    uint64_t pitchRevision{0};
    uint64_t timeGridRevision{0};
    uint64_t analysisRevision{0};
    uint64_t keyRevision{0};
    uint64_t pitchShiftRevision{0};
    // 与 ContentState 对齐：手工构造的可发布 snapshot 也是新内容身份，从 1 开始。
    uint64_t contentRevision{1};

    /** Authoritative F0 availability check. All Stage1 render decisions should
     *  gate on this, never on originalF0State enum alone. */
    bool hasUsableOriginalF0() const
    {
        if (!pitchCurve)
            return false;
        return !pitchCurve->getOriginalF0().empty()
            && pitchCurve->getHopSize() > 0
            && pitchCurve->getSampleRate() > 0.0;
    }

    // 拖拽预览仅替换同一帧轴上的修正段，空档仍使用基础快照的原始 F0 和全局移调。
    template <typename Sink>
    void forEachEffectiveF0Span(int startFrame, int endFrame, Sink&& sink,
                                const PitchCurveSnapshot* correctionCurve = nullptr) const
    {
        if (pitchCurve == nullptr)
            return;

        const auto& curveSnapshot = correctionCurve ? *correctionCurve : *pitchCurve;
        const auto& originalF0 = pitchCurve->getOriginalF0();
        const float gapGain = static_cast<float>(pitchShiftSettings.getPitchRatio());

        curveSnapshot.forEachCorrectionF0Span(
            startFrame,
            endFrame,
            [&](int spanStartFrame, const float* values, int count)
            {
                const bool isCorrection = values != nullptr;
                sink(spanStartFrame,
                     isCorrection ? values : originalF0.data() + spanStartFrame,
                     count,
                     isCorrection ? 1.0f : gapGain);
            });
    }

    // 分页采样：对请求区间 [startFrame, startFrame + (count - 1) * step + 1) 调用一次
    // forEachEffectiveF0Span，按采样点升序回调 sink(sample, frame, value)。修正段回调
    // 修正值，修正缺口回调 原始 F0 × pitch-shift 增益，曲线尾端之外或无曲线回调 0；
    // 等价于旧实现把请求区间零初始化成帧数组后由 span 覆盖，但不分配帧数组。
    template <typename Sink>
    void forEachEffectiveF0Sample(int startFrame, int step, int count, Sink&& sink) const
    {
        if (count <= 0 || step <= 0)
            return;
        const auto frameAt = [&](int sample) { return startFrame + sample * step; };
        int nextSample = 0;
        if (pitchCurve != nullptr) {
            const int spanEnd = frameAt(count - 1) + 1;
            forEachEffectiveF0Span(startFrame, spanEnd,
                                   [&](int spanStartFrame, const float* values, int length, float gain)
                                   {
                                       while (nextSample < count && frameAt(nextSample) < spanStartFrame) {
                                           const int sample = nextSample++;
                                           sink(sample, frameAt(sample), 0.0f);
                                       }
                                       while (nextSample < count && frameAt(nextSample) < spanStartFrame + length) {
                                           const int sample = nextSample++;
                                           const int frame = frameAt(sample);
                                           sink(sample, frame, values[frame - spanStartFrame] * gain);
                                       }
                                   });
        }
        while (nextSample < count) {
            const int sample = nextSample++;
            sink(sample, frameAt(sample), 0.0f);
        }
    }

    // 单帧有效 F0：与 forEachEffectiveF0Span 同一规则（修正段取修正值，空档取
    // 原始 F0 × 移调增益）；无曲线或曲线外返回 0。
    float effectiveF0At(int frame) const
    {
        if (pitchCurve == nullptr || frame < 0 || frame >= static_cast<int>(pitchCurve->size()))
            return 0.0f;
        float value = 0.0f;
        forEachEffectiveF0Span(frame, frame + 1,
                               [&value](int, const float* values, int count, float gain)
                               {
                                   if (count > 0)
                                       value = values[0] * gain;
                               });
        return value;
    }
};

} // namespace OpenTune
