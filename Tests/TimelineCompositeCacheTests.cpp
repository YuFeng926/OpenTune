#include "../Source/Standalone/UI/TimelineCompositeCache.h"

#include <cstdio>

using namespace OpenTune;

int main()
{
    TimelineCompositeCache cache;
    BackgroundGenerationSignature background;
    background.pixelsPerSecond = 100.0;
    ForegroundGenerationSignature foreground;
    foreground.pixelsPerSecond = 100.0;

    int backgroundBuilds = 0;
    int foregroundBuilds = 0;
    const auto buildBackground = [&backgroundBuilds](juce::Graphics&, juce::Rectangle<int>,
                                                      TimelineCompositeCache::TileKey) {
        ++backgroundBuilds;
    };
    const auto buildForeground = [&foregroundBuilds](juce::Graphics&, juce::Rectangle<int>,
                                                      TimelineCompositeCache::TileKey) {
        ++foregroundBuilds;
    };

    cache.prepare(background, foreground, 0, 0, 0, 0, buildBackground, buildForeground);
    if (backgroundBuilds != 1 || foregroundBuilds != 1) {
        std::fprintf(stderr, "initial prepare should build both tile layers once\n");
        return 1;
    }

    cache.prepare(background, foreground, 0, 0, 0, 0, buildBackground, buildForeground);
    if (backgroundBuilds != 1 || foregroundBuilds != 1) {
        std::fprintf(stderr, "unchanged signatures should reuse both tile layers\n");
        return 1;
    }

    background.themeId = 1;
    cache.prepare(background, foreground, 0, 0, 0, 0, buildBackground, buildForeground);
    if (backgroundBuilds != 2 || foregroundBuilds != 1) {
        std::fprintf(stderr, "background changes should rebuild only the background layer\n");
        return 1;
    }

    ++foreground.sceneRevision;
    cache.prepare(background, foreground, 0, 0, 0, 0, buildBackground, buildForeground);
    if (backgroundBuilds != 2 || foregroundBuilds != 2) {
        std::fprintf(stderr, "scene changes should rebuild only the foreground layer\n");
        return 1;
    }

    const auto* tile = cache.findTile({0, 0});
    if (tile == nullptr || !tile->hasBackgroundFor(background)
        || !tile->hasForegroundFor(foreground)) {
        std::fprintf(stderr, "prepared tile should retain matching per-layer signatures\n");
        return 1;
    }

    TimelineCompositeCache incrementalCache;
    int incrementalBackgroundBuilds = 0;
    int incrementalForegroundBuilds = 0;
    const auto incrementalBackground = [&incrementalBackgroundBuilds](juce::Graphics&, juce::Rectangle<int>, TimelineCompositeCache::TileKey) { ++incrementalBackgroundBuilds; };
    const auto incrementalForeground = [&incrementalForegroundBuilds](juce::Graphics&, juce::Rectangle<int>, TimelineCompositeCache::TileKey) { ++incrementalForegroundBuilds; };
    incrementalCache.prepareTile(background, foreground, {1, 0}, incrementalBackground, incrementalForeground);
    incrementalCache.prepareTile(background, foreground, {1, 0}, incrementalBackground, incrementalForeground);
    if (incrementalBackgroundBuilds != 1 || incrementalForegroundBuilds != 1) {
        std::fprintf(stderr, "prepareTile should reuse matching signatures\n");
        return 1;
    }
    auto changedBackground = background;
    changedBackground.themeId++;
    incrementalCache.prepareTile(changedBackground, foreground, {1, 0}, incrementalBackground, incrementalForeground);
    if (incrementalBackgroundBuilds != 2 || incrementalForegroundBuilds != 1) {
        std::fprintf(stderr, "prepareTile should rebuild only the changed layer\n");
        return 1;
    }

    // Foreground invalidation is tile/content scoped: background and unaffected
    // foreground tiles are retained, only tiles whose drawn waveform level changed rebuild.
    TimelineCompositeCache scopedCache;
    const ContentKey keyA{DomainKind::StandaloneClip, 11, 0};
    const ContentKey keyB{DomainKind::StandaloneClip, 22, 0};
    int scopedBackgroundBuilds = 0;
    int scopedForegroundBuilds = 0;
    int currentLevelA = -1;
    const auto scopedBackground = [&scopedBackgroundBuilds](juce::Graphics&, juce::Rectangle<int>,
                                                             TimelineCompositeCache::TileKey) {
        ++scopedBackgroundBuilds;
    };
    const auto scopedForeground = [&scopedForegroundBuilds, &scopedCache, &currentLevelA, keyA, keyB](
        juce::Graphics&, juce::Rectangle<int>, TimelineCompositeCache::TileKey key) {
        ++scopedForegroundBuilds;
        auto& levels = scopedCache.beginForegroundWaveformLevels(key);
        levels[key.timeTile == 0 ? keyA : keyB] = key.timeTile == 0 ? currentLevelA : -1;
    };
    scopedCache.prepare(background, foreground, 0, 1, 0, 0, scopedBackground, scopedForeground);
    if (scopedBackgroundBuilds != 2 || scopedForegroundBuilds != 2) {
        std::fprintf(stderr, "two tiles should build both layers once\n");
        return 1;
    }

    const auto* unaffectedBefore = scopedCache.findTile({1, 0});
    if (unaffectedBefore == nullptr || !unaffectedBefore->foreground.isValid()) {
        std::fprintf(stderr, "unaffected tile should hold a valid foreground before progress\n");
        return 1;
    }
    const juce::Image unaffectedImage = unaffectedBefore->foreground;

    currentLevelA = 0;
    scopedCache.applyWaveformLevels({{keyA, 0}});
    scopedCache.prepare(background, foreground, 0, 1, 0, 0, scopedBackground, scopedForeground);
    if (scopedBackgroundBuilds != 2 || scopedForegroundBuilds != 3) {
        std::fprintf(stderr, "progress should rebuild only the tile containing the changed content\n");
        return 1;
    }
    const auto* unaffectedAfter = scopedCache.findTile({1, 0});
    const auto* affectedAfter = scopedCache.findTile({0, 0});
    if (unaffectedAfter == nullptr || affectedAfter == nullptr
        || !unaffectedAfter->hasForegroundFor(foreground)
        || !affectedAfter->hasForegroundFor(foreground)) {
        std::fprintf(stderr, "tiles should stay valid after targeted foreground invalidation\n");
        return 1;
    }
    {
        const juce::Image::BitmapData before(unaffectedImage, juce::Image::BitmapData::readOnly);
        const juce::Image::BitmapData after(unaffectedAfter->foreground, juce::Image::BitmapData::readOnly);
        if (before.data != after.data) {
            std::fprintf(stderr, "unaffected tile should reuse the same foreground image\n");
            return 1;
        }
    }

    scopedCache.applyWaveformLevels({{keyA, 0}});
    scopedCache.prepare(background, foreground, 0, 1, 0, 0, scopedBackground, scopedForeground);
    if (scopedForegroundBuilds != 3) {
        std::fprintf(stderr, "unchanged waveform level should not invalidate any tile\n");
        return 1;
    }

    scopedCache.invalidateForegroundTiles({{1, 0}});
    scopedCache.prepare(background, foreground, 0, 1, 0, 0, scopedBackground, scopedForeground);
    if (scopedBackgroundBuilds != 2 || scopedForegroundBuilds != 4) {
        std::fprintf(stderr, "explicit tile invalidation should rebuild only that foreground tile\n");
        return 1;
    }

    std::puts("TimelineCompositeCache tests passed.");
    return 0;
}
