#pragma once
#include "AnalysisState.h"
#include "NativePcmSource.h"
#include "../Utils/SourceWindow.h"
#include "../Utils/TimeGrid.h"
#include "../Utils/PitchShiftSettings.h"
#include "../Utils/Note.h"
#include "../Utils/AutomationLane.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <memory>
#include <vector>
#include <cstdint>

namespace OpenTune {

/// 内容域统一状态 — Standalone / Capture / ARA 三个 owner 共用同一结构。
/// 不含 render cache、worker、stretcher、playback publisher 所有权，
/// 也不含域生命周期（ARA birth state、Capture retired/session、Standalone retired records）。
struct ContentState
{
    SourceWindow sourceWindow;
    // canonical 渲染输入（44.1 kHz 编辑域），大量编辑消费者直接使用。
    // audioBuffer 本地 sample 0 对应全局 source sample 网格上的 firstCanonicalSample。
    std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer;
    double sampleRate{0.0};

    // 原始采样率 PCM 值元数据与全局 source 网格位置。
    NativePcmSource nativeSource;
    int64_t firstCanonicalSample{0};

    // ── Analysis state ──────────────────────────────────────
    AnalysisState analysis;

    // ── Editable state ──────────────────────────────────────
    std::vector<Note> notes;
    // 始终为非空 identity 或非恒等 snapshot；identity 不用 nullptr 表达。
    // 默认/空状态为 bootstrap identity，真实 source/audio 到达时由 owner 覆盖。
    std::shared_ptr<const TimeGridSnapshot> timeGrid{TimeGridSnapshot::bootstrapIdentity()};
    PitchShiftSettings pitchShiftSettings;
    AutomationLane volumeEnvelope;

    // ── Revisions ───────────────────────────────────────────
    uint64_t notesRevision{0};
    bool noteTopologyInitialized{false};  // 内容是否经历过至少一次音符拓扑提交（含合法空结果）
    uint64_t pitchRevision{0};
    uint64_t timeGridRevision{0};
    // 运行时 cache identity：新 owner/content 从 1 开始，0 只表示"读取不到内容"。
    uint64_t contentRevision{1};
    uint64_t audioRevision{0};
    // key 与 pitchShift 的内容根版本：只在值实际变化时递增（幂等写入不推进）。
    uint64_t keyRevision{0};
    uint64_t pitchShiftRevision{0};
};

} // namespace OpenTune
