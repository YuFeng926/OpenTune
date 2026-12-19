#pragma once

#include "PlaybackReadSource.h"
#include "../Content/ContentKey.h"
#include "../Utils/TimeCoordinate.h"
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace OpenTune {

// Control/worker-side source registry. Audio callbacks borrow the immutable
// views already held by their Capture, Standalone, or ARA playback snapshot.
class PlaybackSourcePublisher
{
public:
    /**
     * Builds every identity dry candidate while holding writer admission.
     * Stage2 and Stage1 target-rate preparations run under this transaction;
     * commit publishes only already-built candidates. A false result or
     * destruction leaves dry buffers and the active rate untouched.
     */
    class PlaybackSampleRateTransaction
    {
    public:
        PlaybackSampleRateTransaction() = default;
        PlaybackSampleRateTransaction(PlaybackSampleRateTransaction&&) = delete;
        PlaybackSampleRateTransaction& operator=(PlaybackSampleRateTransaction&&) = delete;
        PlaybackSampleRateTransaction(const PlaybackSampleRateTransaction&) = delete;
        PlaybackSampleRateTransaction& operator=(const PlaybackSampleRateTransaction&) = delete;

        explicit operator bool() const noexcept { return owner_ != nullptr; }
        void commit() noexcept;

    private:
        friend class PlaybackSourcePublisher;
        PlaybackSampleRateTransaction(
            PlaybackSourcePublisher* owner,
            double targetSr,
            std::unique_lock<std::mutex>&& lock,
            std::vector<std::pair<ContentKey, PlaybackPreparedDry>>&& replacements);

        PlaybackSourcePublisher* owner_{nullptr};
        double targetSr_{0.0};
        std::unique_lock<std::mutex> lock_;
        std::vector<std::pair<ContentKey, PlaybackPreparedDry>> replacements_;
    };

    PlaybackSampleRateTransaction beginPlaybackSampleRatePrepare(double targetSr);

    void publish(ContentKey key, PlaybackReadSource source);

    bool get(ContentKey key, PlaybackReadSource& out) const noexcept;
    void remove(ContentKey key);
    void clear();

private:
    // Preparation thread / offline export. Native identity and global origin
    // travel with the immutable result.
    static bool projectDryGeometry(const NativePcmSource& native,
                                   double targetSr,
                                   int64_t& firstPreparedSample,
                                   int& outputLength) noexcept;
    static bool prepareDry(const NativePcmSource& native,
                           double targetSr,
                           int64_t firstPreparedSample,
                           int outputLength,
                           PlaybackPreparedDry& out);

    void prepareSourceDryLocked(PlaybackReadSource& source) const;

    mutable std::mutex mutex_;
    std::map<ContentKey, PlaybackReadSource> entries_;
    double playbackSampleRate_{TimeCoordinate::kRenderSampleRate};
};

} // namespace OpenTune
