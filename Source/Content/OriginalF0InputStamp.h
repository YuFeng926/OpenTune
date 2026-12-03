#pragma once

#include <cmath>
#include <cstdint>

namespace juce { class ARAAudioSource; }

namespace OpenTune {

// 运行时输入身份：一条 F0 结果对应的 PCM。
// 宿主可以在文档内合法改写既有 ARA 对象的 persistentId
// （ARAInterface.h updateAudioSourceProperties），因此字符串不参与这里的比较；
// 对象身份、样本代际与窗口形状就是身份。存档侧的一次性 provenance 判定用
// AraContentArchive::ArchivedF0InputStamp，两者刻意不可互转。
struct OriginalF0InputStamp
{
    const juce::ARAAudioSource* sourceObject{nullptr};
    uint64_t sourceSampleGeneration{0};
    double sourceStartSeconds{0.0};
    double sourceEndSeconds{0.0};
    double sourceSampleRate{0.0};
    int64_t numSamples{0};
    int numChannels{0};

    bool operator==(const OriginalF0InputStamp& rhs) const noexcept
    {
        return sourceObject == rhs.sourceObject
            && sourceSampleGeneration == rhs.sourceSampleGeneration
            && std::abs(sourceStartSeconds - rhs.sourceStartSeconds) < 1e-9
            && std::abs(sourceEndSeconds - rhs.sourceEndSeconds) < 1e-9
            && std::abs(sourceSampleRate - rhs.sourceSampleRate) < 1e-9
            && numSamples == rhs.numSamples
            && numChannels == rhs.numChannels;
    }

    bool operator!=(const OriginalF0InputStamp& rhs) const noexcept { return !(*this == rhs); }
};

} // namespace OpenTune
