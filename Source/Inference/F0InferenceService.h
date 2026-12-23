#pragma once

#include <juce_core/juce_core.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <atomic>
#include "F0Model.h"
#include "../Utils/Error.h"
#include "../Utils/AccelerationDetector.h"

namespace Ort { struct Env; }

namespace OpenTune {

// FCPE 提取参数默认值：无运行期写入点，service 与配置快照共用同一来源。
inline constexpr float kF0ConfidenceThreshold = 0.006f;
inline constexpr float kF0MinHz = 32.7f;
inline constexpr float kF0MaxHz = 1975.5f;

// Processor services own one state. Each ARA origin owns its own state;
// closing it also rejects a late admission after cold initialization.
struct F0RunOwnerState {
    std::atomic<bool> closed{false};
};

struct F0ModelVersion
{
    juce::File file;
    int64_t bytes{0};
    juce::Time writeTime;

    bool operator==(const F0ModelVersion& rhs) const noexcept
    {
        return file == rhs.file && bytes == rhs.bytes && writeTime == rhs.writeTime;
    }
};

struct F0ExtractionConfigSnapshot
{
    F0ModelType modelType{F0ModelType::FCPE};
    std::string modelDirectory;
    float confidence{kF0ConfidenceThreshold};
    float f0Min{kF0MinHz};
    float f0Max{kF0MaxHz};
    AccelerationDetector::BackendSelection backend;
    uint64_t selectionRevision{0};
};

/**
 * F0InferenceService - F0 extraction service (process-level shared service)
 *
 * Responsibilities:
 * - Configure F0 extraction: store model directory and selected model type
 *   without loading an ONNX session; FCPE extraction parameters (confidence,
 *   f0Min, f0Max) are fixed defaults applied to each extractor.
 * - Retain one successful extractor across calls with the same configuration
 *   and model version. The admitted worker replaces it on a mismatch and
 *   discards it on failure or cancellation. A run never retries on another
 *   backend; the next run uses the backend chosen before it starts.
 * - Serialize inference: DML contract allows only one Run() at a time;
 *   runMutex_ admission gate ensures serial execution.
 * - Run lease admission gate: waiters queue on runCv_; cancellation is per-owner
 *   state (pending leases are flagged cancelled and exit without taking the gate,
 *   the active lease is terminated via SetTerminate)
 * - Owner closure is persistent: terminateActiveRun sets state->closed; late-arriving
 *   leases from a closed owner are rejected at admission
 * - Handle model switching: setF0Model() updates the selected model without
 *   creating a session; the next admitted extractF0() uses the new model.
 *   An admitted call keeps its configuration snapshot for the whole extraction.
 *
 * Thread-safe: Yes (runMutex_ serializes all Runs; extractorMutex_ guards config)
 * Lifecycle: Ort::Env/service are process-level; only the admitted worker
 *   accesses the extractor, including its session lifetime.
 */
class F0InferenceService {
public:
    F0InferenceService(std::shared_ptr<Ort::Env> env);
    ~F0InferenceService();

    /**
     * Configure F0 service: save model directory and selected model type.
     * Does NOT load an ONNX session; sessions are created on demand in extractF0().
     * @param modelDir Path to model directory
     * @return true if model file exists and service is configured
     */
    bool initialize(const std::string& modelDir,
                    F0ModelType initialModel = F0ModelType::FCPE,
                    std::string* errorMessage = nullptr);

    /**
     * Extract F0 from audio
     * @param audio Audio samples
     * @param length Number of samples
     * @param sampleRate Sample rate
     * @param ownerState Owner identity for run termination
     * @param gpuInferenceFailed Optional; set false on entry, true only when a
     *        non-CPU backend Run failed with a non-cancel ORT exception (caller
     *        may offer CPU-first for subsequent runs). Never true for
     *        cancellation or other failure kinds.
     * @return Result containing F0 vector
     */
    Result<std::vector<float>> extractF0(
        const float* audio,
        size_t length,
        int sampleRate,
        std::shared_ptr<F0RunOwnerState> ownerState,
        bool* gpuInferenceFailed = nullptr);

    F0ExtractionConfigSnapshot snapshotExtractionConfig() const;
    Result<std::vector<float>> extractF0ForAnalysis(
        const float* audio,
        size_t length,
        int sampleRate,
        std::shared_ptr<F0RunOwnerState> ownerState,
        const F0ExtractionConfigSnapshot& config,
        const F0ModelVersion& model,
        int& actualHopSize,
        int& actualSampleRate,
        std::string& actualBackend,
        bool* gpuInferenceFailed = nullptr);

    /**
     * Permanently close the given owner: set state->closed, flag all pending
     * (waiting) leases sharing that state as cancelled, and terminate the
     * active Run if it shares that state. A closed owner never re-enters, so
     * late-arriving leases (e.g. a worker that dequeued before closure but has
     * not yet reached admission) are rejected at admission. All under the same
     * state lock, so a waiter can never be terminated after it has already
     * taken the gate.
     * Thread-safe: may be called from another thread while a Run is executing.
     * @param ownerState Owner state to close permanently
     */
    void terminateActiveRun(const std::shared_ptr<F0RunOwnerState>& ownerState);

    /**
     * Set F0 model type (does not create a session; next extractF0 uses new model)
     * @param type F0 model type (e.g., FCPE)
     * @return true if model file exists and selection updated
     */
    bool setF0Model(F0ModelType type, std::string* errorMessage = nullptr);

    /**
     * Get F0 extraction parameters
     */
    int getF0HopSize() const;
    int getF0SampleRate() const;

private:
    class Impl;
    std::unique_ptr<Impl> pImpl_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(F0InferenceService)
};

} // namespace OpenTune
