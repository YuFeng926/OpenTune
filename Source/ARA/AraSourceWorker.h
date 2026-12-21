#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "AudioSource.h"
#include "../Content/ContentKey.h"
#include "../Content/OriginalF0InputStamp.h"
#include "../Services/F0ExtractionService.h"
#include "../Utils/SilentGapDetector.h"
#include "../Utils/SourceWindow.h"

namespace OpenTune {

class OpenTuneDocumentController;

// Canonical editing-window geometry derived from the authoritative seconds.
struct AraCanonicalWindow
{
    int64_t firstCanonicalSample{0};
    int64_t canonicalEndSample{0};
    int64_t canonicalLength{0};
};

AraCanonicalWindow canonicalWindowForSeconds(double sourceStartSeconds, double sourceEndSeconds);

struct AraSourceReadTask
{
    ContentKey contentKey;
    uint64_t wrapperGeneration{0};
    uint64_t birthRevision{0};
    SourceWindow window;
    bool analysisRequested{false};
    bool analysisOnly{false};
    OriginalF0InputStamp stamp;
    std::shared_ptr<const juce::AudioBuffer<float>> canonicalForAnalysis;
};

struct AraSourceReadTaskResult
{
    ContentKey contentKey;
    uint64_t wrapperGeneration{0};
    uint64_t birthRevision{0};
    std::string failure;
    bool analysisRequested{false};
    bool analysisOnly{false};
    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer;
    int64_t firstCanonicalSample{0};
    std::vector<SilentGap> silentGaps;
    AraF0Pcm pcm;
    OriginalF0InputStamp stamp;
};

struct AraSourceReadJob
{
    uint64_t jobId{0};
    juce::ARAAudioSource* sourceObject{nullptr};
    const ARA::PlugIn::HostAudioReader* reader{nullptr};
    uint64_t readerLeaseGeneration{0};
    uint64_t contentVersion{0};
    AraSourceShape shape;
    std::shared_ptr<const juce::AudioBuffer<float>> nativePcm;
    std::shared_ptr<std::atomic<bool>> cancel;
    std::vector<AraSourceReadTask> tasks;
};

struct AraSourceReadJobResult
{
    uint64_t jobId{0};
    juce::ARAAudioSource* sourceObject{nullptr};
    uint64_t readerLeaseGeneration{0};
    uint64_t contentVersion{0};
    AraSourceShape shape;
    std::shared_ptr<const juce::AudioBuffer<float>> nativePcm;
    std::vector<AraSourceReadTaskResult> tasks;
};

// Completion mailbox owned by the document controller. The worker only appends
// and wakes the message thread once; the controller drains on the message thread.
struct AraSourceReadMailbox
{
    std::mutex mutex;
    std::deque<AraSourceReadJobResult> results;
    std::atomic<OpenTuneDocumentController*> controller{nullptr};
    std::atomic<bool> wakePosted{false};
};

// Single non-realtime thread for all ARA source PCM reads and pure conversions.
class AraSourceWorker
{
public:
    using Completion = std::function<void(AraSourceReadJobResult)>;

    explicit AraSourceWorker(Completion completion);
    ~AraSourceWorker();

    AraSourceWorker(const AraSourceWorker&) = delete;
    AraSourceWorker& operator=(const AraSourceWorker&) = delete;

    void submit(AraSourceReadJob job);
    // Cancels queued jobs of one source and waits until its in-flight host read
    // call has returned; pure conversions of that job are not waited for.
    void cancelAndFence(juce::ARAAudioSource* sourceObject);
    void cancelAllAndFence();
    void shutdown();

private:
    friend struct OpenTuneDocumentControllerTestAccess;
    void waitForIdleForTest();
    void run();
    std::optional<AraSourceReadJobResult> execute(AraSourceReadJob& job);

    Completion completion_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<AraSourceReadJob> queue_;
    juce::ARAAudioSource* executingSource_{nullptr};
    std::shared_ptr<std::atomic<bool>> executingCancel_;
    bool executingInRead_{false};
    bool shutdown_{false};
    std::thread thread_;
};

} // namespace OpenTune
