#pragma once

#include <juce_core/juce_core.h>

#include <cmath>
#include <cstdint>
#include <optional>

#include "../Content/ContentState.h"
#include "../Utils/SourceWindow.h"

namespace OpenTune {
namespace AraContentArchive {

constexpr int kVersion = 10;
constexpr int kVersionExplicitSourceEnd = 9;
constexpr int kVersionF0Continuation = 10;

struct ArchivedSourceWindow
{
    juce::String sourcePersistentId;
    double startSeconds{0.0};
    double endSeconds{0.0};
};

// 存档侧输入身份：保存时那条 F0 所属的源状态。persistentId 是保存当时的 live
// 别名，只在恢复那一刻判定一次"归档分析是否仍描述当前父源"；此后运行时一律用
// OriginalF0InputStamp（不含字符串）。
struct ArchivedF0InputStamp
{
    juce::String sourcePersistentId;
    uint64_t sourceSampleGeneration{0};
    double sourceStartSeconds{0.0};
    double sourceEndSeconds{0.0};
    double sourceSampleRate{0.0};
    int64_t numSamples{0};
    int numChannels{0};

    bool operator==(const ArchivedF0InputStamp& rhs) const noexcept
    {
        return sourcePersistentId == rhs.sourcePersistentId
            && sourceSampleGeneration == rhs.sourceSampleGeneration
            && std::abs(sourceStartSeconds - rhs.sourceStartSeconds) < 1e-9
            && std::abs(sourceEndSeconds - rhs.sourceEndSeconds) < 1e-9
            && std::abs(sourceSampleRate - rhs.sourceSampleRate) < 1e-9
            && numSamples == rhs.numSamples
            && numChannels == rhs.numChannels;
    }

    bool operator!=(const ArchivedF0InputStamp& rhs) const noexcept { return !(*this == rhs); }
};

struct RestoredModificationContent
{
    ContentState content;
    bool analysisContinuationPending{false};
    std::optional<ArchivedF0InputStamp> originalF0InputStamp;
};

void writeSourceWindowToArchive(const SourceWindow& window, juce::XmlElement& element);

// R7 的纯解析半：只读 XML 与版本号，不访问宿主对象。
std::optional<ArchivedSourceWindow> readArchivedSourceWindow(const juce::XmlElement& element,
                                                             int archiveVersion);

void serializeAudioModificationContent(const ContentState& content,
                                       bool analysisContinuationPending,
                                       const std::optional<ArchivedF0InputStamp>& originalF0InputStamp,
                                       juce::XmlElement& element);

std::optional<RestoredModificationContent> restoreAudioModificationContent(
    const juce::XmlElement& element, SourceWindow sourceWindow, int archiveVersion);

} // namespace AraContentArchive
} // namespace OpenTune
