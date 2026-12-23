#pragma once

#include <onnxruntime_cxx_api.h>
#include <memory>
#include <string>
#include <vector>
#include <cmath>
#include <juce_dsp/juce_dsp.h>

namespace OpenTune {

class ResamplingManager;

class FCPEExtractor {
public:
    // dmlActive 表示该 session 使用 DirectML EP；Run 失败不在此重试，
    // 由调用方返回 ModelInferenceFailed，之后由用户选择 CPU 优先。
    FCPEExtractor(
        std::unique_ptr<Ort::Session> session,
        std::shared_ptr<ResamplingManager> resampler,
        bool dmlActive = false
    );
    ~FCPEExtractor();

    std::vector<float> extractF0(
        const float* audio,
        size_t length,
        int sampleRate,
        Ort::RunOptions& runOptions
    );

    int getHopSize() const { return HOP; }
    int getTargetSampleRate() const { return SAMPLE_RATE; }

    void setConfidenceThreshold(float threshold) { confidenceThreshold_ = threshold; }
    void setF0Min(float minHz) { f0Min_ = minHz; }
    void setF0Max(float maxHz) { f0Max_ = maxHz; }

    bool isGpuActive() const { return dmlActive_; }

    struct PreflightResult {
        bool success = false;
        std::string errorMessage;
        double audioDurationSec = 0.0;
    };

    PreflightResult preflightCheck(size_t audioLength, int sampleRate) const;

    // Longest audio the pitch analysis accepts, in seconds. The preflight rejects
    // longer input; the control API announces the same limit in session.info.
    static constexpr double kMaxAudioDurationSec = 600.0;

private:
    std::unique_ptr<Ort::Session> session_;
    std::shared_ptr<ResamplingManager> resampler_;
    std::unique_ptr<Ort::MemoryInfo> memoryInfo_;

    static constexpr int SAMPLE_RATE = 16000;
    static constexpr int N_FFT = 1024;
    static constexpr int WIN_SIZE = 1024;
    static constexpr int HOP = 160;
    static constexpr int N_MELS = 128;
    static constexpr float CLIP_VAL = 1e-5f;
    static constexpr int OUT_DIMS = 360;
    static constexpr float F0_MIN_DEFAULT = 32.7f;
    static constexpr float F0_MAX_DEFAULT = 1975.5f;

    struct MelBand {
        int startBin = 0;
        int endBin = 0;
        std::vector<float> weights;
    };

    std::vector<MelBand> melFilterbank_;
    std::vector<float> hannWindow_;
    std::vector<float> centTable_;

    juce::dsp::FFT forwardFFT_;

    float confidenceThreshold_ = 0.006f; // 对齐官方 torchfcpe 默认值
    float f0Min_ = F0_MIN_DEFAULT;
    float f0Max_ = F0_MAX_DEFAULT;


    // 当前 session 是否使用 DirectML EP（由构造时确定，不随后续 Run 改变）。
    bool dmlActive_ = false;

    void initMelFilterbank();
    void initHannWindow();
    void initCentTable();

    std::vector<std::vector<float>> extractMel(const std::vector<float>& audio);
    std::vector<float> decodeF0(const float* latent, int numFrames, float threshold);

    static float centToF0(float cent) {
        return 10.0f * std::pow(2.0f, cent / 1200.0f);
    }
    static float f0ToCent(float f0) {
        return 1200.0f * std::log2(f0 / 10.0f);
    }
};

} // namespace OpenTune
