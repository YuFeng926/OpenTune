#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>
#include <map>
#include <vector>
#include <unordered_map>
#include <cstdint>
#include "../../Content/ContentKey.h"
#include "../../Utils/TimelineDisplayMode.h"

namespace OpenTune {

// Background-plane generation parameters (BPM, time signature and display mode define grid and lanes)
struct BackgroundGenerationSignature {
    double pixelsPerSecond = 0.0;
    float renderScale = 1.0f;   // 有效倍率（peer/host/root transform 真实绘制栈）
    int trackHeight = 0;
    int visibleTrackCount = 2;
    int themeId = 0;
    TimelineDisplayMode displayMode = TimelineDisplayMode::Time;
    double tempo = 120.0;
    int timeSigNumerator = 4;
    int timeSigDenominator = 4;

    bool operator==(const BackgroundGenerationSignature&) const;
};

// Foreground-plane generation parameters: rasterization depends on horizontal zoom,
// scene-wide raster state and vertical geometry; placement content is invalidated per
// affected tile, waveform build progress invalidates only tiles whose drawn level changed.
struct ForegroundGenerationSignature {
    double pixelsPerSecond = 0.0;
    float renderScale = 1.0f;   // 与背景平面同一有效倍率；变化时清除前景平面
    int trackHeight = 0;
    uint64_t sceneRevision = 0; // 场景级栅格状态（主题等）；不含内容与波形进度

    bool operator==(const ForegroundGenerationSignature&) const;
};

class TimelineCompositeCache {
public:
    static constexpr int kTileWidthPx = 1024;
    static constexpr int kWorldTileHeight = 256;

    struct TileKey {
        int64_t timeTile = 0;
        int vertRow = 0;
        bool operator==(const TileKey& o) const { return timeTile == o.timeTile && vertRow == o.vertRow; }
    };

    struct TileKeyHash {
        size_t operator()(const TileKey& k) const {
            return std::hash<int64_t>{}(k.timeTile)
                ^ (std::hash<int>{}(k.vertRow) << 1);
        }
    };

    struct TileEntry {
        juce::Image background;
        juce::Image foreground;
        // Content key -> mip level used for these foreground pixels (-1: no waveform).
        std::unordered_map<ContentKey, int> foregroundWaveformLevels;
        BackgroundGenerationSignature backgroundSignature;
        ForegroundGenerationSignature foregroundSignature;
        bool hasBackgroundSignature = false;
        bool hasForegroundSignature = false;

        bool hasBackgroundFor(const BackgroundGenerationSignature& signature) const noexcept
        {
            return background.isValid() && hasBackgroundSignature
                && backgroundSignature == signature;
        }

        bool hasForegroundFor(const ForegroundGenerationSignature& signature) const noexcept
        {
            return foreground.isValid() && hasForegroundSignature
                && foregroundSignature == signature;
        }
    };

    using TileBuilder = std::function<void(juce::Graphics&, juce::Rectangle<int>, TileKey)>;

    void prepare(
        const BackgroundGenerationSignature& bgSig,
        const ForegroundGenerationSignature& fgSig,
        int64_t firstTimeTile, int64_t lastTimeTile,
        int firstVertRow, int lastVertRow,
        TileBuilder backgroundBuilder,
        TileBuilder foregroundBuilder,
        juce::Rectangle<int64_t> retainedTiles = {});

    void prepareTile(const BackgroundGenerationSignature& bgSig,
                     const ForegroundGenerationSignature& fgSig, TileKey key,
                     TileBuilder backgroundBuilder, TileBuilder foregroundBuilder);

    // Called by the static foreground builder after the tile image is replaced.
    auto& beginForegroundWaveformLevels(TileKey key)
    {
        auto& levels = tiles_.at(key).foregroundWaveformLevels;
        levels.clear();
        return levels;
    }

    // 前景失效：只清除受影响瓦片的前景图层与前景签名（背景图层与其他瓦片保留），
    // 下一次 prepare/prepareTile 按当前签名重建这些瓦片。
    void invalidateForegroundTiles(const std::vector<TileKey>& keys);
    // 波形构建进度：currentLevels 为已变化内容的当前可绘制层级（-1 = 无波形），
    // 只失效记录了该内容且已绘制层级与之不同的前景瓦片。
    void applyWaveformLevels(const std::map<ContentKey, int>& currentLevels);

    const TileEntry* findTile(TileKey key) const noexcept;

    size_t getTileCount() const noexcept { return tiles_.size(); }

private:
    std::unordered_map<TileKey, TileEntry, TileKeyHash> tiles_;
};

} // namespace OpenTune
