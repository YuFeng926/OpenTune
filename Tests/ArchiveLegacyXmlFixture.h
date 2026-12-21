#pragma once

#include <juce_core/juce_core.h>

#include "../Source/ARA/AraContentArchive.h"
#include "../Source/Content/ContentState.h"

namespace OpenTune {
namespace AraContentArchiveLegacyFixture {

// Test-only copy of the v3-v10 XML writer removed from production with v11.
// The production archive module keeps only the legacy XML read path.
void serializeAudioModificationContentXml(
    const ContentState& content,
    bool analysisContinuationPending,
    const std::optional<AraContentArchive::ArchivedF0InputStamp>& originalF0InputStamp,
    juce::XmlElement& element);

} // namespace AraContentArchiveLegacyFixture
} // namespace OpenTune
