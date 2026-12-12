// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "Audio/AudioFormatRegistry.h"
#include "Utils/LocalizationManager.h"

#include <string_view>

namespace OpenTune {

inline juce::String importErrorMessage(std::string_view reason, int maxTracks)
{
    if (reason == "track_capacity")
        return Loc::format(LOC(kMaximumTrackCountReached), juce::String(maxTracks));
    if (reason == "too_many_channels")
        return LOC(kAudioImportPreprocessingFailed);
    if (reason == "unsupported_format")
        return Loc::format(LOC(kUnsupportedFileType), AudioFormatRegistry::getImportWildcardFilter());
    if (reason == "file_not_found")
        return LOC(kImportFileNotFound);
    if (reason == "read_failed")
        return LOC(kImportReadFailed);

    // Both import_failed and unrecognised reasons use the localised commit error.
    return LOC(kAudioImportCommitFailed);
}

} // namespace OpenTune
