#pragma once

#include "IF0Extractor.h"
#include <onnxruntime_cxx_api.h>
#include <memory>
#include <functional>
#include <stdexcept>
#include <vector>
#include <cmath>
#include <juce_dsp/juce_dsp.h>

namespace OpenTune {

class ResamplingManager;

class FCPEExtractor : public IF0Extractor {
public:
    FCPEExtractor(
        std::unique_ptr<Ort::Session> session,
        std::shared_ptr<ResamplingManager> resampler,
        std::function<std::unique_ptr<Ort::Session>()> cpuSessionFactory = nullptr,
        bool dmlActive = false
    );
    ~FCPEExtractor() override;

    std::vector<float> extractF0(
        const float* audio,
        size_t length,
        int sampleRate,
        Ort::RunOptions& runOptions,
        std::function<void(float)> progressCallback = nullptr,
        std::function<void(const std::vector<float>&, int)> partialCallback = nullptr
    ) override;

    int getHopSize() const override { return HOP; }
    int getTargetSampleRate() const override { return SAMPLE_RATE; }
    F0ModelType getModelType() const override { return F0ModelType::FCPE; }
    std::string getName() const override { return "FCPE"; }
    size_t getModelSize() const override { return 43 * 1024 * 1024; }

    void setConfidenceThreshold(float threshold) override { confidenceThreshold_ = threshold; }
    void setF0Min(float minHz) override { f0Min_ = minHz; }
    void setF0Max(float maxHz) override { f0Max_ = maxHz; }
    float getConfidenceThreshold() const override { return confidenceThreshold_; }
    float getF0Min() const override { return f0Min_; }
    float getF0Max() const override { return f0Max_; }
    void setInterpUV(bool interp) { interpUV_ = interp; }
    bool getInterpUV() const { return interpUV_; }

    // True if a DirectML Session::Run() failed this lifetime and the CPU
    // fallback path was engaged (regardless of whether the retry succeeded).
    bool didDmlRunFail() const { return dmlRunFailed_; }
    bool isGpuActive() const { return dmlActive_; }

    // CPU 重试授权：由 F0InferenceService 在每次 lease 执行时注入。
    // 回调必须在 runMutex_ 下确认该 lease 仍是 activeLease_ 且 ownerState
    // 未关闭——这次锁内检查是 CPU 重试与 terminate 的线性化顺序。
    // 返回 false 表示已被 terminate 取消，禁止建立 CPU session。
    using RetryAuthorize = std::function<bool()>;
    void setCpuRetryAuthorize(RetryAuthorize authorize) {
        cpuRetryAuthorize_ = std::move(authorize);
    }

    // 授权回调拒绝重试（owner 已 terminate）时抛出，service 据此映射为
    // OperationCancelled。
    class RetryCancelled : public std::runtime_error {
    public:
        RetryCancelled() : std::runtime_error("F0 CPU retry denied: run terminated") {}
    };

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

    bool interpUV_ = false; // 对齐官方 interp_uv（默认关闭）

    // DML run failure -> one-shot CPU retry support (Windows only).
    std::function<std::unique_ptr<Ort::Session>()> cpuSessionFactory_;
    bool dmlActive_ = false;    // current session uses DirectML EP
    bool dmlRunFailed_ = false; // a DML Run() failed at least once
    // 锁内重试授权回调（runMutex_ 下检查 lease 有效性），见上方注释。
    RetryAuthorize cpuRetryAuthorize_;

    void initMelFilterbank();
    void initHannWindow();
    void initCentTable();

    std::vector<std::vector<float>> extractMel(const std::vector<float>& audio);
    std::vector<float> decodeF0(const float* latent, int numFrames, float threshold);
    static void interpF0Gaps(std::vector<float>& f0);

    static float centToF0(float cent) {
        return 10.0f * std::pow(2.0f, cent / 1200.0f);
    }
    static float f0ToCent(float f0) {
        return 1200.0f * std::log2(f0 / 10.0f);
    }
};

} // namespace OpenTune
