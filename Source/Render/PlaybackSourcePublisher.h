#pragma once

#include "PlaybackReadSource.h"
#include "../Content/ContentKey.h"
#include "../Utils/TimeCoordinate.h"
#include <map>
#include <mutex>

namespace OpenTune {

// Control/worker-side source registry. Audio callbacks borrow the immutable
// views already held by their Capture, Standalone, or ARA playback snapshot.
class PlaybackSourcePublisher
{
public:
    void setPlaybackSampleRate(double sr);

    void publish(ContentKey key, PlaybackReadSource source);

    bool get(ContentKey key, PlaybackReadSource& out) const noexcept;
    void remove(ContentKey key);
    void clear();

private:
    // Preparation thread / offline export. Native identity and global origin
    // travel with the immutable result.
    static PlaybackPreparedDry prepareDry(const NativePcmSource& native, double targetSr);

    void prepareSourceDryLocked(PlaybackReadSource& source) const;

    mutable std::mutex mutex_;
    std::map<ContentKey, PlaybackReadSource> entries_;
    double playbackSampleRate_{TimeCoordinate::kRenderSampleRate};
};

} // namespace OpenTune
