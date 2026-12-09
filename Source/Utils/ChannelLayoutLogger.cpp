#include "ChannelLayoutLogger.h"

namespace OpenTune::ChannelLayoutLog {

namespace {

juce::String makeLine(const juce::String& tail)
{
    return juce::String(kTag) + " " + tail;
}

juce::String escapeName(const juce::String& displayName)
{
    // Display names contain spaces / special chars. Wrap in quotes and replace
    // any embedded quotes so a tester can grep "displayName=\"...\"" reliably.
    if (displayName.isEmpty())
        return {};
    return "\"" + displayName.replaceCharacter('"', '\'') + "\"";
}

}  // namespace

void logEntry(const char* source, int declared, int stored,
              const juce::String& displayName, juce::int64 sourceId)
{
    juce::String line;
    line << "event=entry source=" << source
         << " declared=" << declared
         << " stored=" << stored;
    if (sourceId != 0)
        line << " sourceId=" << sourceId;
    if (displayName.isNotEmpty())
        line << " displayName=" << escapeName(displayName);
    AppLogger::log(makeLine(line));
}

void logReject(const char* source, int declared, const char* reason,
               const juce::String& displayName, juce::int64 sourceId)
{
    juce::String line;
    line << "event=entry source=" << source
         << " REJECT declared=" << declared
         << " reason=" << reason;
    if (sourceId != 0)
        line << " sourceId=" << sourceId;
    if (displayName.isNotEmpty())
        line << " displayName=" << escapeName(displayName);
    AppLogger::log(makeLine(line));
}

void logSessionReconfig(int oldChannels, int newChannels)
{
    juce::String line;
    line << "event=session-reconfig captureChannels old=" << oldChannels
         << " new=" << newChannels;
    AppLogger::log(makeLine(line));
}

void logSegmentArm(juce::int64 segmentId, int captureChannels)
{
    juce::String line;
    line << "event=segment-arm id=" << segmentId
         << " captureChannels=" << captureChannels;
    AppLogger::log(makeLine(line));
}

void logChunkRender(juce::int64 contentId, int stored)
{
    juce::String line;
    line << "event=chunk-render contentId=" << contentId
         << " stored=" << stored
         << " vocoderSource=ch0";
    AppLogger::log(makeLine(line));
}

void logPersistenceSerialize(int segmentCount)
{
    juce::String line;
    line << "event=persistence-serialize segmentCount=" << segmentCount;
    AppLogger::log(makeLine(line));
}

void logPersistenceDeserializeReject(juce::uint32 magic)
{
    juce::String line;
    line << "event=persistence-deserialize REJECT magic=0x"
         << juce::String::toHexString(static_cast<int>(magic))
         << " reason=incompatible-format";
    AppLogger::log(makeLine(line));
}

}  // namespace OpenTune::ChannelLayoutLog
