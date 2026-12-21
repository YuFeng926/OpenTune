#pragma once

#include "PlaybackReadSource.h"
#include "../Content/ContentKey.h"
#include <functional>
#include <map>
#include <mutex>

namespace OpenTune {

// Control/worker-side source registry. Audio callbacks borrow the immutable
// views already held by their Capture, Standalone, or ARA playback snapshot.
// Prepared dry PCM is cached per (NativePcmSource identity, target sample rate)
// and owned while at least one published source references that identity.
class PlaybackSourcePublisher
{
public:
    void publish(ContentKey key, PlaybackReadSource source);

    bool get(ContentKey key, PlaybackReadSource& out) const noexcept;
    // Fills out.preparedDry for targetSampleRate from the immutable per-rate
    // cache (identity content only). Message/control thread only.
    bool getForRate(ContentKey key, double targetSampleRate, PlaybackReadSource& out) const;
    void remove(ContentKey key);
    void clear();

private:
    // Preparation thread / offline export. Native identity and global origin
    // travel with the immutable result.
    static PlaybackPreparedDry prepareDry(const NativePcmSource& native, double targetSr);

    struct NativeIdentityLess
    {
        bool operator()(const NativePcmSource& lhs, const NativePcmSource& rhs) const noexcept
        {
            if (lhs.buffer.get() != rhs.buffer.get())
                return std::less<const juce::AudioBuffer<float>*>{}(lhs.buffer.get(), rhs.buffer.get());
            if (lhs.sampleRate != rhs.sampleRate)
                return lhs.sampleRate < rhs.sampleRate;
            if (lhs.firstSourceSample != rhs.firstSourceSample)
                return lhs.firstSourceSample < rhs.firstSourceSample;
            return lhs.audioRevision < rhs.audioRevision;
        }
    };
    struct NativeDrySlot
    {
        size_t sourceRefs{0};
        std::map<double, PlaybackPreparedDry> byRate;
    };

    void retainNativeLocked(const NativePcmSource& native);
    void releaseNativeLocked(const NativePcmSource& native);

    mutable std::mutex mutex_;
    std::map<ContentKey, PlaybackReadSource> entries_;
    mutable std::map<NativePcmSource, NativeDrySlot, NativeIdentityLess> nativeSlots_;
};

} // namespace OpenTune
