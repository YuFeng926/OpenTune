#pragma once

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_basics/juce_audio_basics.h>
#include <array>
#include <atomic>

namespace OpenTune {

/**
 * 钢琴琴键试听 - 为 PianoRoll 组件提供按键预览声音。
 *
 * MIDI 21-108（88 键）每音对应一个 MP3 采样，从 BinaryData 加载，
 * 按解码器真实采样率换算播放率后播放。音频混入 processBlock 的输出缓冲区。
 *
 * 线程安全：noteOn/noteOff 由消息线程调用，mixIntoBuffer 由音频线程调用。
 * 通过无锁 FIFO 传递事件，单生产者单消费者。
 */
class PianoKeyAudition {
public:
    PianoKeyAudition();

    /// 从 BinaryData 加载 88 个采样。可重复调用（宿主可再次 prepare），已加载时立即返回。
    void loadSamples();

    /// 由消息线程调用
    void noteOn(int midiNote);
    void noteOff(int midiNote);

    /// 由音频线程在 processBlock 中调用。将试听音频混入缓冲区。
    void mixIntoBuffer(juce::AudioBuffer<float>& output, int numSamples, double sampleRate);
private:
    static constexpr int kMaxVoices = 8;
    static constexpr float kReleaseTimeSeconds = 0.05f;
    static constexpr int kEventBufferSize = 64;
    static constexpr int kMidiMin = 21;
    static constexpr int kMidiMax = 108;
    static constexpr int kSampleCount = kMidiMax - kMidiMin + 1;

    // 起音判定：相对整文件峰值的阈值，命中点再回退一段保住击键瞬态。
    static constexpr float kOnsetPeakFraction = 0.05f;
    static constexpr float kOnsetPrerollSeconds = 0.010f;

    struct Sample {
        juce::AudioBuffer<float> pcm;
        double sourceSampleRate = 0.0;  // 解码器报告的真实采样率
        int onsetSample = 0;  // 播放起点：相对峰值阈值的命中点回退一段
    };

    struct Voice {
        bool active = false;
        int midiNote = -1;
        int sampleIndex = -1;
        double position = 0.0;
        double playbackRate = 1.0;
        float gain = 0.7f;
        bool releasing = false;
        float releaseGain = 1.0f;
        float releaseDecrement = 0.0f;
    };

    struct NoteEvent {
        int midiNote = 0;
        bool isOn = false;
    };

    // 无锁 SPSC 事件环形缓冲区
    std::array<NoteEvent, kEventBufferSize> eventBuffer_{};
    std::atomic<int> eventWritePos_{0};
    std::atomic<int> eventReadPos_{0};

    // samples_[midiNote - kMidiMin] 直接索引
    std::array<Sample, kSampleCount> samples_{};
    std::array<Voice, kMaxVoices> voices_{};
    std::atomic<int> pressedNote_{-1};
    // Also the acquire gate that publishes samples_ to the editor renderer's
    // audio thread: the editor view instance loads in prepareToPlay, a different
    // instance mixes on the audio thread.
    std::atomic<bool> samplesLoaded_{false};

    int processEvents(double sampleRate);
    void startVoice(int midiNote, double sampleRate);
    void stopVoice(int midiNote, double sampleRate);

    friend struct PianoKeyAuditionTestAccess;
};

static_assert(std::atomic<int>::is_always_lock_free,
              "PianoKeyAudition event indices must be lock-free");

static_assert(std::atomic<bool>::is_always_lock_free,
              "PianoKeyAudition sample publication gate must be lock-free");

} // namespace OpenTune
