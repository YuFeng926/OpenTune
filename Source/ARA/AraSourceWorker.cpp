#include "AraSourceWorker.h"

#include "../DSP/ResamplingManager.h"
#include "../Utils/TimeCoordinate.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace OpenTune {

AraCanonicalWindow canonicalWindowForSeconds(double sourceStartSeconds, double sourceEndSeconds)
{
    AraCanonicalWindow window;
    window.firstCanonicalSample =
        TimeCoordinate::secondsToSamplesNearest(sourceStartSeconds, TimeCoordinate::kRenderSampleRate);
    window.canonicalEndSample = std::max(
        window.firstCanonicalSample + 1,
        TimeCoordinate::secondsToSamplesNearest(sourceEndSeconds, TimeCoordinate::kRenderSampleRate));
    window.canonicalLength = window.canonicalEndSample - window.firstCanonicalSample;
    return window;
}

AraSourceWorker::AraSourceWorker(Completion completion)
    : completion_(std::move(completion))
    , thread_([this] { run(); })
{
}

AraSourceWorker::~AraSourceWorker()
{
    shutdown();
}

void AraSourceWorker::submit(AraSourceReadJob job)
{
    if (job.cancel == nullptr)
        job.cancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_)
        {
            job.cancel->store(true, std::memory_order_release);
            return;
        }
        queue_.push_back(std::move(job));
    }
    cv_.notify_all();
}

void AraSourceWorker::cancelAndFence(juce::ARAAudioSource* sourceObject)
{
    std::unique_lock<std::mutex> lock(mutex_);
    for (auto it = queue_.begin(); it != queue_.end();)
    {
        if (it->sourceObject == sourceObject)
        {
            if (it->cancel != nullptr)
                it->cancel->store(true, std::memory_order_release);
            it = queue_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    if (executingSource_ == sourceObject && executingCancel_ != nullptr)
        executingCancel_->store(true, std::memory_order_release);
    cv_.wait(lock, [this, sourceObject]
    {
        return executingSource_ != sourceObject || !executingInRead_;
    });
}

void AraSourceWorker::cancelAllAndFence()
{
    std::unique_lock<std::mutex> lock(mutex_);
    for (auto& job : queue_)
        if (job.cancel != nullptr)
            job.cancel->store(true, std::memory_order_release);
    queue_.clear();
    if (executingCancel_ != nullptr)
        executingCancel_->store(true, std::memory_order_release);
    cv_.wait(lock, [this] { return !executingInRead_; });
}

void AraSourceWorker::shutdown()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutdown_ = true;
        for (auto& job : queue_)
            if (job.cancel != nullptr)
                job.cancel->store(true, std::memory_order_release);
        queue_.clear();
        if (executingCancel_ != nullptr)
            executingCancel_->store(true, std::memory_order_release);
    }
    cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
}

void AraSourceWorker::waitForIdleForTest()
{
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this]
    {
        return queue_.empty() && executingSource_ == nullptr && !executingInRead_;
    });
}

void AraSourceWorker::run()
{
    for (;;)
    {
        AraSourceReadJob job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return shutdown_ || !queue_.empty(); });
            if (shutdown_)
                return;
            job = std::move(queue_.front());
            queue_.pop_front();
            executingSource_ = job.sourceObject;
            executingCancel_ = job.cancel;
            executingInRead_ = false;
        }

        auto result = execute(job);
        if (result.has_value() && job.cancel != nullptr
            && !job.cancel->load(std::memory_order_acquire) && completion_)
            completion_(std::move(*result));

        {
            std::lock_guard<std::mutex> lock(mutex_);
            executingSource_ = nullptr;
            executingCancel_.reset();
            executingInRead_ = false;
        }
        cv_.notify_all();
    }
}

std::optional<AraSourceReadJobResult> AraSourceWorker::execute(AraSourceReadJob& job)
{
    const auto& shape = job.shape;
    std::shared_ptr<const juce::AudioBuffer<float>> native = job.nativePcm;
    std::string readFailure;
    if (native == nullptr && job.reader != nullptr)
    {
        jassert(shape.isValid());
        juce::AudioBuffer<float> pcm(shape.numChannels, static_cast<int>(shape.numSamples));
        constexpr int64_t kChunkSamples = 32768;
        int64_t readOffset = 0;
        while (readOffset < shape.numSamples)
        {
            if (job.cancel->load(std::memory_order_acquire))
                return std::nullopt;
            const int64_t chunkSamples = std::min(kChunkSamples, shape.numSamples - readOffset);
            std::vector<void*> channelPointers(static_cast<size_t>(shape.numChannels));
            for (int ch = 0; ch < shape.numChannels; ++ch)
                channelPointers[static_cast<size_t>(ch)] =
                    pcm.getWritePointer(ch, static_cast<int>(readOffset));
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (job.cancel->load(std::memory_order_acquire))
                    return std::nullopt;
                executingInRead_ = true;
            }
            const bool ok = job.reader->readAudioSamples(
                readOffset, static_cast<int>(chunkSamples), channelPointers.data());
            {
                std::lock_guard<std::mutex> lock(mutex_);
                executingInRead_ = false;
            }
            cv_.notify_all();
            if (job.cancel->load(std::memory_order_acquire))
                return std::nullopt;
            if (!ok)
            {
                readFailure = "ARA host audio reader failed (startSample="
                    + std::to_string(readOffset) + ", samples="
                    + std::to_string(chunkSamples) + ", channels="
                    + std::to_string(shape.numChannels) + ")";
                break;
            }
            readOffset += chunkSamples;
        }
        if (readFailure.empty())
            native = std::make_shared<const juce::AudioBuffer<float>>(std::move(pcm));
    }

    AraSourceReadJobResult result;
    result.jobId = job.jobId;
    result.sourceObject = job.sourceObject;
    result.readerLeaseGeneration = job.readerLeaseGeneration;
    result.contentVersion = job.contentVersion;
    result.shape = shape;
    result.nativePcm = readFailure.empty() ? native : nullptr;
    result.tasks.reserve(job.tasks.size());

    ResamplingManager resampling;
    constexpr double canonicalRate = TimeCoordinate::kRenderSampleRate;
    for (auto& task : job.tasks)
    {
        if (job.cancel->load(std::memory_order_acquire))
            return std::nullopt;

        AraSourceReadTaskResult taskResult;
        taskResult.contentKey = task.contentKey;
        taskResult.wrapperGeneration = task.wrapperGeneration;
        taskResult.birthRevision = task.birthRevision;
        taskResult.analysisRequested = task.analysisRequested;
        taskResult.analysisOnly = task.analysisOnly;
        taskResult.stamp = task.stamp;

        if (task.analysisOnly)
        {
            jassert(task.canonicalForAnalysis != nullptr);
            const auto& canonical = *task.canonicalForAnalysis;
            AraF0Pcm pcm{{}, canonicalRate, canonical.getNumChannels()};
            if (canonical.getNumChannels() > 0)
            {
                const float* ch0 = canonical.getReadPointer(0);
                pcm.channel0.assign(ch0, ch0 + canonical.getNumSamples());
            }
            taskResult.pcm = std::move(pcm);
            result.tasks.push_back(std::move(taskResult));
            continue;
        }

        if (!readFailure.empty())
        {
            taskResult.failure = readFailure;
            result.tasks.push_back(std::move(taskResult));
            continue;
        }

        const auto geometry = canonicalWindowForSeconds(
            task.window.sourceStartSeconds, task.window.sourceEndSeconds);
        std::shared_ptr<const juce::AudioBuffer<float>> canonical;
        const int numChannels = shape.numChannels;
        if (shape.sourceSampleRate == canonicalRate)
        {
            constexpr int64_t firstSourceSample = 0;
            const int64_t localStart = geometry.firstCanonicalSample - firstSourceSample;
            const int64_t available = native->getNumSamples() - localStart;
            const int64_t copyLength = std::min(geometry.canonicalLength, available);
            jassert(copyLength > 0);
            if (localStart == 0 && copyLength == native->getNumSamples())
            {
                canonical = native;
            }
            else
            {
                juce::AudioBuffer<float> sliced(numChannels, static_cast<int>(copyLength));
                for (int ch = 0; ch < numChannels; ++ch)
                    sliced.copyFrom(ch, 0, *native, ch % native->getNumChannels(),
                                    static_cast<int>(localStart), static_cast<int>(copyLength));
                canonical = std::make_shared<const juce::AudioBuffer<float>>(std::move(sliced));
            }
        }
        else
        {
            juce::AudioBuffer<float> converted(numChannels, static_cast<int>(geometry.canonicalLength));
            for (int ch = 0; ch < numChannels; ++ch)
            {
                auto resampled = resampling.resampleRange(
                    native->getReadPointer(ch),
                    static_cast<size_t>(native->getNumSamples()),
                    shape.sourceSampleRate,
                    canonicalRate,
                    0,
                    geometry.firstCanonicalSample,
                    static_cast<int>(geometry.canonicalLength));
                const int toCopy = juce::jmin(static_cast<int>(geometry.canonicalLength),
                                              static_cast<int>(resampled.size()));
                converted.copyFrom(ch, 0, resampled.data(), toCopy);
            }
            canonical = std::make_shared<const juce::AudioBuffer<float>>(std::move(converted));
        }

        taskResult.canonicalBuffer = canonical;
        taskResult.firstCanonicalSample = geometry.firstCanonicalSample;
        if (task.analysisRequested)
        {
            taskResult.silentGaps =
                SilentGapDetector::detectAllGapsAdaptive(*canonical, job.cancel.get());
            if (job.cancel->load(std::memory_order_acquire))
                return std::nullopt;
            AraF0Pcm pcm{{}, canonicalRate, numChannels};
            const float* ch0 = canonical->getReadPointer(0);
            pcm.channel0.assign(ch0, ch0 + canonical->getNumSamples());
            taskResult.pcm = std::move(pcm);
        }
        result.tasks.push_back(std::move(taskResult));
    }
    return result;
}

} // namespace OpenTune
