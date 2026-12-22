#include "OpenTunePlaybackRenderer.h"

#include "../Render/ContentRenderService.h"
#include "../Utils/PlaybackAudioReader.h"
#include "../Utils/PlaybackSampleGeometry.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace OpenTune {

namespace {

void requireMessageThread()
{
    auto* messageManager = juce::MessageManager::getInstance();
    if (messageManager == nullptr || !messageManager->isThisTheMessageThread())
        std::terminate();
}

struct RenderOrderKey
{
    double startInPlaybackTime{0.0};
    double endInPlaybackTime{0.0};
    double startInModificationTime{0.0};
    double endInModificationTime{0.0};
    uint64_t regionId{0};
};

RenderOrderKey makeRenderOrderKey(
    const OpenTunePlaybackRenderer::PlaybackRegionRenderItem& item) noexcept
{
    return { item.startInPlaybackTime,
             item.endInPlaybackTime,
             item.startInModificationTime,
             item.endInModificationTime,
             item.regionId };
}

bool renderOrderLess(const RenderOrderKey& lhs, const RenderOrderKey& rhs) noexcept
{
    if (lhs.startInPlaybackTime != rhs.startInPlaybackTime)
        return lhs.startInPlaybackTime < rhs.startInPlaybackTime;
    if (lhs.endInPlaybackTime != rhs.endInPlaybackTime)
        return lhs.endInPlaybackTime < rhs.endInPlaybackTime;
    if (lhs.startInModificationTime != rhs.startInModificationTime)
        return lhs.startInModificationTime < rhs.startInModificationTime;
    if (lhs.endInModificationTime != rhs.endInModificationTime)
        return lhs.endInModificationTime < rhs.endInModificationTime;
    return lhs.regionId < rhs.regionId;
}

struct RenderOrderLess
{
    bool operator()(const RenderOrderKey& lhs, const RenderOrderKey& rhs) const noexcept
    {
        return renderOrderLess(lhs, rhs);
    }
};

bool renderOrderKeyEqual(const RenderOrderKey& lhs, const RenderOrderKey& rhs) noexcept
{
    return lhs.startInPlaybackTime == rhs.startInPlaybackTime
        && lhs.endInPlaybackTime == rhs.endInPlaybackTime
        && lhs.startInModificationTime == rhs.startInModificationTime
        && lhs.endInModificationTime == rhs.endInModificationTime
        && lhs.regionId == rhs.regionId;
}

// Provenance of a contiguous slice boundary. It encodes exactly the branches of
// the legacy sameContinuityProvenance: always the native source identity; only
// non-identity content adds content key, time grid, source window and the
// playback-to-anchor translation. Candidate entries use end boundaries, lookup
// entries use start boundaries.
struct ContinuityKey
{
    const juce::AudioBuffer<float>* nativeBuffer{nullptr};
    double nativeSampleRate{0.0};
    int64_t firstSourceSample{0};
    uint64_t audioRevision{0};
    bool identity{false};
    ContentKey contentKey;
    const TimeGridSnapshot* timeGrid{nullptr};
    double sourceWindowStart{0.0};
    double sourceWindowEnd{0.0};
    double anchorTranslation{0.0};
    double playbackBoundary{0.0};
    double modificationBoundary{0.0};

    bool operator==(const ContinuityKey& rhs) const noexcept
    {
        return nativeBuffer == rhs.nativeBuffer
            && nativeSampleRate == rhs.nativeSampleRate
            && firstSourceSample == rhs.firstSourceSample
            && audioRevision == rhs.audioRevision
            && identity == rhs.identity
            && contentKey == rhs.contentKey
            && timeGrid == rhs.timeGrid
            && sourceWindowStart == rhs.sourceWindowStart
            && sourceWindowEnd == rhs.sourceWindowEnd
            && anchorTranslation == rhs.anchorTranslation
            && playbackBoundary == rhs.playbackBoundary
            && modificationBoundary == rhs.modificationBoundary;
    }
};

size_t mixHash(size_t seed, size_t value) noexcept
{
    return seed ^ (value + static_cast<size_t>(0x9e3779b97f4a7c15ULL)
        + (seed << 6) + (seed >> 2));
}

struct ContinuityKeyHash
{
    size_t operator()(const ContinuityKey& key) const noexcept
    {
        size_t hash = 0;
        hash = mixHash(hash, std::hash<const void*>{}(key.nativeBuffer));
        hash = mixHash(hash, std::hash<double>{}(key.nativeSampleRate));
        hash = mixHash(hash, std::hash<int64_t>{}(key.firstSourceSample));
        hash = mixHash(hash, std::hash<uint64_t>{}(key.audioRevision));
        hash = mixHash(hash, std::hash<bool>{}(key.identity));
        hash = mixHash(hash, std::hash<ContentKey>{}(key.contentKey));
        hash = mixHash(hash, std::hash<const void*>{}(key.timeGrid));
        hash = mixHash(hash, std::hash<double>{}(key.sourceWindowStart));
        hash = mixHash(hash, std::hash<double>{}(key.sourceWindowEnd));
        hash = mixHash(hash, std::hash<double>{}(key.anchorTranslation));
        hash = mixHash(hash, std::hash<double>{}(key.playbackBoundary));
        hash = mixHash(hash, std::hash<double>{}(key.modificationBoundary));
        return hash;
    }
};

std::optional<ContinuityKey> makeContinuityKey(
    const OpenTunePlaybackRenderer::PlaybackRegionRenderItem& item,
    bool asCandidate)
{
    const auto* snapshot = item.source.contentSnapshot.get();
    if (snapshot == nullptr || snapshot->timeGrid == nullptr)
        return std::nullopt;

    const auto& native = item.source.nativeSource;
    const bool identity = snapshot->timeGrid->isIdentity();
    const double playbackBoundary = asCandidate
        ? item.endInPlaybackTime : item.startInPlaybackTime;
    const double modificationBoundary = asCandidate
        ? item.endInModificationTime : item.startInModificationTime;
    if (!std::isfinite(native.sampleRate)
        || !std::isfinite(playbackBoundary)
        || !std::isfinite(modificationBoundary))
        return std::nullopt;

    ContinuityKey key;
    key.nativeBuffer = native.buffer.get();
    key.nativeSampleRate = native.sampleRate;
    key.firstSourceSample = native.firstSourceSample;
    key.audioRevision = native.audioRevision;
    key.identity = identity;
    key.playbackBoundary = playbackBoundary;
    key.modificationBoundary = modificationBoundary;
    if (identity)
        return key;

    const auto& window = snapshot->sourceWindow;
    const double anchorTranslation = item.startInPlaybackTime - item.placementAnchorSeconds;
    if (!std::isfinite(window.sourceStartSeconds)
        || !std::isfinite(window.sourceEndSeconds)
        || !std::isfinite(anchorTranslation))
        return std::nullopt;

    key.contentKey = item.source.contentKey;
    key.timeGrid = snapshot->timeGrid.get();
    key.sourceWindowStart = window.sourceStartSeconds;
    key.sourceWindowEnd = window.sourceEndSeconds;
    key.anchorTranslation = anchorTranslation;
    return key;
}

bool samePlacement(const PlaybackSampleGeometry::Placement& lhs,
                   const PlaybackSampleGeometry::Placement& rhs) noexcept
{
    return lhs.playbackRate == rhs.playbackRate
        && lhs.offsetSamples == rhs.offsetSamples
        && lhs.playbackBeginSample == rhs.playbackBeginSample
        && lhs.playbackEndSample == rhs.playbackEndSample;
}

bool sourcesPreparedAtRate(
    const std::vector<std::shared_ptr<const OpenTunePlaybackRenderer::PlaybackRegionRenderItem>>& items,
    double sampleRate) noexcept
{
    for (const auto& handle : items) {
        const auto& item = *handle;
        if (!item.source.contentSnapshot->timeGrid->isIdentity())
            continue;
        if (item.source.preparedDry.sampleRate != sampleRate
            || item.source.renderCache == nullptr
            || !item.source.renderCache->isPreparedRateReady(sampleRate))
            return false;
    }
    return true;
}

struct RegionAnchors
{
    double placementAnchorSeconds{0.0};
    double semanticAnchorSeconds{0.0};
};

RegionAnchors makeRegionAnchors(const PlaybackReadSource& source,
                                double startInModificationTime) noexcept
{
    const auto& snapshot = *source.contentSnapshot;
    const double localSourceSeconds =
        startInModificationTime - snapshot.sourceWindow.sourceStartSeconds;
    if (snapshot.timeGrid->isIdentity())
        return { startInModificationTime, localSourceSeconds };

    // Non-identity content: both the fixed mapping and the automation anchor
    // live in the Stage2 output domain, relative to the content origin.
    const double outputSeconds = snapshot.timeGrid->tauForward(localSourceSeconds);
    return { outputSeconds, outputSeconds };
}

} // namespace

// Message-thread derived index over currentPlan_. Entries are order keys only;
// the item payload stays owned by the plan handles. Insert and erase are the
// only mutation entries and are called while a plan is being published.
struct OpenTunePlaybackRenderer::PlanIndex
{
    std::unordered_map<ContentKey, std::set<RenderOrderKey, RenderOrderLess>> orderKeysByKey;
    std::unordered_map<ContinuityKey, std::set<RenderOrderKey, RenderOrderLess>, ContinuityKeyHash>
        continuityBuckets;

    void clear()
    {
        orderKeysByKey.clear();
        continuityBuckets.clear();
    }

    void insert(const PlaybackRegionRenderItem& item)
    {
        const auto orderKey = makeRenderOrderKey(item);
        orderKeysByKey[item.source.contentKey].insert(orderKey);
        if (const auto candidate = makeContinuityKey(item, true))
            continuityBuckets[*candidate].insert(orderKey);
    }

    void erase(const PlaybackRegionRenderItem& item)
    {
        const auto orderKey = makeRenderOrderKey(item);
        if (const auto contentIt = orderKeysByKey.find(item.source.contentKey);
            contentIt != orderKeysByKey.end())
        {
            contentIt->second.erase(orderKey);
            if (contentIt->second.empty())
                orderKeysByKey.erase(contentIt);
        }
        if (const auto candidate = makeContinuityKey(item, true))
        {
            if (const auto bucketIt = continuityBuckets.find(*candidate);
                bucketIt != continuityBuckets.end())
            {
                bucketIt->second.erase(orderKey);
                if (bucketIt->second.empty())
                    continuityBuckets.erase(bucketIt);
            }
        }
    }

    bool hasItemsFor(const ContentKey& key) const
    {
        const auto it = orderKeysByKey.find(key);
        return it != orderKeysByKey.end() && !it->second.empty();
    }

    std::optional<RenderOrderKey> predecessorKey(
        const PlaybackRegionRenderItem& item,
        const RenderOrderKey& orderKey) const
    {
        const auto lookup = makeContinuityKey(item, false);
        if (!lookup.has_value())
            return std::nullopt;
        const auto bucketIt = continuityBuckets.find(*lookup);
        if (bucketIt == continuityBuckets.end())
            return std::nullopt;
        auto it = bucketIt->second.lower_bound(orderKey);
        if (it == bucketIt->second.begin())
            return std::nullopt;
        --it;
        return *it;
    }
};

namespace {

const OpenTunePlaybackRenderer::PlaybackRegionRenderItem* findItemByOrderKey(
    const std::vector<std::shared_ptr<const OpenTunePlaybackRenderer::PlaybackRegionRenderItem>>& items,
    const RenderOrderKey& key)
{
    const auto it = std::lower_bound(items.begin(), items.end(), key,
        [](const auto& handle, const RenderOrderKey& candidateKey)
        {
            return renderOrderLess(makeRenderOrderKey(*handle), candidateKey);
        });
    if (it != items.end() && renderOrderKeyEqual(makeRenderOrderKey(**it), key))
        return it->get();
    return nullptr;
}

template <typename FindItem>
PlaybackSampleGeometry::Placement computeItemPlacement(
    const OpenTunePlaybackRenderer::PlaybackRegionRenderItem& item,
    const RenderOrderKey& orderKey,
    const OpenTunePlaybackRenderer::PlanIndex& index,
    FindItem&& findItem,
    double targetSampleRate)
{
    if (const auto predecessorKey = index.predecessorKey(item, orderKey))
    {
        const auto* predecessor = findItem(*predecessorKey);
        jassert(predecessor != nullptr);
        return PlaybackSampleGeometry::makeContiguousSlice(
            predecessor->placement, item.startInPlaybackTime, item.endInPlaybackTime);
    }
    return PlaybackSampleGeometry::makePlacement(
        targetSampleRate,
        item.startInPlaybackTime,
        item.endInPlaybackTime,
        item.placementAnchorSeconds);
}

} // namespace

OpenTunePlaybackRenderer::OpenTunePlaybackRenderer(
    ARA::PlugIn::DocumentController* araDc,
    OpenTuneDocumentController* docController,
    NotePitchAudition::SuppressionView auditionSuppression)
    : juce::ARAPlaybackRenderer(araDc)
    , documentController_(docController)
    , contentRenderService_(docController->getContentRenderServiceShared())
    , auditionSuppression_(auditionSuppression)
    , planIndex_(std::make_unique<PlanIndex>())
{
}

OpenTunePlaybackRenderer::~OpenTunePlaybackRenderer()
{
    requireMessageThread();
    cancelPendingUpdate();
    pendingRenderPlanSampleRate_.store(0.0, std::memory_order_release);
    contentRenderService_.reset();
}

void OpenTunePlaybackRenderer::PlanPublication::publish(
    std::shared_ptr<const RenderPlan> next) noexcept
{
    slots_[writerSlot_] = std::move(next);
    writerSlot_ = middle_.exchange(writerSlot_ | dirtyBit_, std::memory_order_acq_rel) & slotMask_;
}

const OpenTunePlaybackRenderer::RenderPlan*
OpenTunePlaybackRenderer::PlanPublication::claimForBlock() noexcept
{
    if ((middle_.load(std::memory_order_acquire) & dirtyBit_) != 0)
        readerSlot_ = middle_.exchange(readerSlot_, std::memory_order_acq_rel) & slotMask_;
    return slots_[readerSlot_].get();
}

void OpenTunePlaybackRenderer::publishRegionTopologyChange()
{
    requireMessageThread();
    const auto playbackRegions = getPlaybackRegions();
    ownedRegions_.clear();
    ownedRegions_.insert(playbackRegions.begin(), playbackRegions.end());
    publishRenderPlanFor(playbackRegions,
                         hostSampleRate_.load(std::memory_order_acquire));
    if (documentController_ != nullptr)
        documentController_->presentationChanges().sendChangeMessage();
}

void OpenTunePlaybackRenderer::didAddPlaybackRegion(ARA::PlugIn::PlaybackRegion* playbackRegion) noexcept
{
    juce::ignoreUnused(playbackRegion);
    publishRegionTopologyChange();
}

void OpenTunePlaybackRenderer::didRemovePlaybackRegion(ARA::PlugIn::PlaybackRegion* playbackRegion) noexcept
{
    juce::ignoreUnused(playbackRegion);
    publishRegionTopologyChange();
}

void OpenTunePlaybackRenderer::refreshRenderPlanFromDocument()
{
    requireMessageThread();
    publishRenderPlanFor(getPlaybackRegions(),
                         hostSampleRate_.load(std::memory_order_acquire));
}

void OpenTunePlaybackRenderer::refreshRenderPlanForContent(const ContentKey& key)
{
    refreshRenderPlanForContent(std::vector<ContentKey>{key});
}

void OpenTunePlaybackRenderer::refreshRenderPlanForContent(const std::vector<ContentKey>& keys)
{
    requireMessageThread();
    if (documentController_ == nullptr)
        return;

    const double targetSampleRate = currentPlan_ != nullptr
        ? currentPlan_->targetSampleRate
        : hostSampleRate_.load(std::memory_order_acquire);

    std::vector<ContentKey> uniqueKeys;
    uniqueKeys.reserve(keys.size());
    for (const auto& key : keys)
    {
        if (!key.isValid())
            continue;
        if (std::find(uniqueKeys.begin(), uniqueKeys.end(), key) != uniqueKeys.end())
            continue;
        uniqueKeys.push_back(key);
    }
    if (uniqueKeys.empty())
        return;
    const std::unordered_set<ContentKey> affectedKeys(uniqueKeys.begin(), uniqueKeys.end());

    bool hadAffectedItems = false;
    for (const auto& key : uniqueKeys)
    {
        if (planIndex_->hasItemsFor(key))
        {
            hadAffectedItems = true;
            break;
        }
    }

    std::vector<std::shared_ptr<PlaybackRegionRenderItem>> newItems;
    for (const auto& key : uniqueKeys)
    {
        const auto projections =
            documentController_->getPlaybackRegionProjectionsForContentKey(key);
        for (const auto& projection : projections)
        {
            if (!projection.isPlaybackRenderable()
                || ownedRegions_.find(projection.playbackRegion) == ownedRegions_.end())
                continue;
            auto item = std::make_shared<PlaybackRegionRenderItem>();
            if (makeRenderItem(projection, targetSampleRate, *item))
                newItems.push_back(std::move(item));
        }
    }

    if (!hadAffectedItems && newItems.empty())
        return;

    std::sort(newItems.begin(), newItems.end(),
        [](const auto& lhs, const auto& rhs)
        {
            return renderOrderLess(makeRenderOrderKey(*lhs), makeRenderOrderKey(*rhs));
        });

    double changedEndPlayback = -std::numeric_limits<double>::infinity();
    std::optional<RenderOrderKey> earliestAffectedKey;
    const auto extendAffected = [&](const RenderOrderKey& orderKey, double endPlayback)
    {
        if (!earliestAffectedKey.has_value() || renderOrderLess(orderKey, *earliestAffectedKey))
            earliestAffectedKey = orderKey;
        if (endPlayback > changedEndPlayback)
            changedEndPlayback = endPlayback;
    };

    std::vector<std::shared_ptr<const PlaybackRegionRenderItem>> remaining;
    if (currentPlan_ != nullptr)
    {
        remaining.reserve(currentPlan_->items.size());
        for (const auto& handle : currentPlan_->items)
        {
            const auto& item = *handle;
            if (affectedKeys.find(item.source.contentKey) != affectedKeys.end())
            {
                const auto orderKey = makeRenderOrderKey(item);
                planIndex_->erase(item);
                extendAffected(orderKey, item.endInPlaybackTime);
            }
            else
            {
                remaining.push_back(handle);
            }
        }
    }

    for (const auto& item : newItems)
    {
        planIndex_->insert(*item);
        extendAffected(makeRenderOrderKey(*item), item->endInPlaybackTime);
    }

    std::vector<std::shared_ptr<const PlaybackRegionRenderItem>> nextItems;
    nextItems.reserve(remaining.size() + newItems.size());
    std::unordered_map<const PlaybackRegionRenderItem*, std::shared_ptr<PlaybackRegionRenderItem>>
        newOwners;
    newOwners.reserve(newItems.size());
    size_t oldIndex = 0;
    size_t newIndex = 0;
    const auto appendNewItem = [&](size_t index)
    {
        newOwners.emplace(newItems[index].get(), newItems[index]);
        nextItems.push_back(
            std::shared_ptr<const PlaybackRegionRenderItem>(newItems[index]));
    };
    while (oldIndex < remaining.size() && newIndex < newItems.size())
    {
        if (renderOrderLess(makeRenderOrderKey(*newItems[newIndex]),
                            makeRenderOrderKey(*remaining[oldIndex])))
            appendNewItem(newIndex++);
        else
            nextItems.push_back(remaining[oldIndex++]);
    }
    while (newIndex < newItems.size())
        appendNewItem(newIndex++);
    while (oldIndex < remaining.size())
        nextItems.push_back(remaining[oldIndex++]);

    if (earliestAffectedKey.has_value() && !nextItems.empty())
    {
        const auto startIt = std::lower_bound(nextItems.begin(), nextItems.end(),
            *earliestAffectedKey,
            [](const auto& handle, const RenderOrderKey& key)
            {
                return renderOrderLess(makeRenderOrderKey(*handle), key);
            });
        for (auto it = startIt; it != nextItems.end(); ++it)
        {
            const auto& handle = *it;
            const auto& item = *handle;
            const auto orderKey = makeRenderOrderKey(item);
            const auto ownerIt = newOwners.find(&item);
            const bool isNew = ownerIt != newOwners.end();
            if (!isNew && item.startInPlaybackTime > changedEndPlayback)
                break;

            const auto placement = computeItemPlacement(item, orderKey, *planIndex_,
                [&nextItems](const RenderOrderKey& key)
                {
                    return findItemByOrderKey(nextItems, key);
                },
                targetSampleRate);
            if (isNew)
            {
                ownerIt->second->placement = placement;
                if (item.endInPlaybackTime > changedEndPlayback)
                    changedEndPlayback = item.endInPlaybackTime;
            }
            else if (!samePlacement(placement, item.placement))
            {
                auto replaced = std::make_shared<PlaybackRegionRenderItem>(item);
                replaced->placement = placement;
                *it = std::move(replaced);
                if (item.endInPlaybackTime > changedEndPlayback)
                    changedEndPlayback = item.endInPlaybackTime;
            }
        }
    }

    auto next = std::make_shared<RenderPlan>();
    next->targetSampleRate = targetSampleRate;
    next->items = std::move(nextItems);
    next->sourceViewsPrepared = targetSampleRate <= 0.0
        || sourcesPreparedAtRate(next->items, targetSampleRate);

    currentPlan_ = next;
    planPublication_.publish(std::move(next));
}

void OpenTunePlaybackRenderer::applyPendingSampleRateUpdate()
{
    requireMessageThread();
    const double requestedSampleRate =
        pendingRenderPlanSampleRate_.exchange(0.0, std::memory_order_acq_rel);
    if (requestedSampleRate <= 0.0 || documentController_ == nullptr)
        return;

    // Ensure this renderer's rate has shared prepared views, then freeze the
    // plan at that rate. Other renderers keep their own per-rate views.
    if (contentRenderService_ != nullptr)
        contentRenderService_->preparePlaybackSampleRate(requestedSampleRate);

    publishRenderPlanFor(getPlaybackRegions(), requestedSampleRate);
    documentController_->collectPlaybackSnapshots();
}

void OpenTunePlaybackRenderer::handleAsyncUpdate()
{
    applyPendingSampleRateUpdate();
}

bool OpenTunePlaybackRenderer::makeRenderItem(
    const OpenTuneDocumentController::PlaybackRegionProjection& projection,
    double targetSampleRate,
    PlaybackRegionRenderItem& item) const
{
    auto* crs = contentRenderService_.get();
    PlaybackReadSource readSource;
    if (crs == nullptr
        || !crs->getPlaybackReadSourceForRate(projection.contentKey, targetSampleRate, readSource))
        return false;
    if (readSource.contentSnapshot == nullptr || readSource.contentSnapshot->timeGrid == nullptr)
        return false;

    item.regionId = projection.regionId;
    item.startInPlaybackTime = projection.startInPlaybackTime;
    item.endInPlaybackTime = projection.endInPlaybackTime;
    item.startInModificationTime = projection.startInModificationTime;
    item.endInModificationTime = projection.endInModificationTime;
    const auto anchors = makeRegionAnchors(readSource, projection.startInModificationTime);
    item.placementAnchorSeconds = anchors.placementAnchorSeconds;
    item.semanticAnchorSeconds = anchors.semanticAnchorSeconds;
    item.source = std::move(readSource);
    return true;
}

void OpenTunePlaybackRenderer::publishRenderPlanFor(
    std::vector<juce::ARAPlaybackRegion*> playbackRegions,
    double targetSampleRate)
{
    requireMessageThread();
    if (documentController_ == nullptr)
        return;

    const auto projections = documentController_->getPlaybackRegionProjectionsFor(playbackRegions);
    std::vector<std::shared_ptr<PlaybackRegionRenderItem>> newItems;
    newItems.reserve(projections.size());
    for (const auto& projection : projections)
    {
        if (!projection.isPlaybackRenderable())
            continue;
        auto item = std::make_shared<PlaybackRegionRenderItem>();
        if (makeRenderItem(projection, targetSampleRate, *item))
            newItems.push_back(std::move(item));
    }

    std::sort(newItems.begin(), newItems.end(),
        [](const auto& lhs, const auto& rhs)
        {
            return renderOrderLess(makeRenderOrderKey(*lhs), makeRenderOrderKey(*rhs));
        });

    planIndex_->clear();
    for (const auto& item : newItems)
        planIndex_->insert(*item);

    std::vector<std::shared_ptr<const PlaybackRegionRenderItem>> constHandleView;
    constHandleView.reserve(newItems.size());
    for (const auto& item : newItems)
        constHandleView.push_back(item);
    for (size_t index = 0; index < newItems.size(); ++index)
    {
        const auto& item = *newItems[index];
        const auto orderKey = makeRenderOrderKey(item);
        newItems[index]->placement = computeItemPlacement(item, orderKey, *planIndex_,
            [&constHandleView](const RenderOrderKey& key)
            {
                return findItemByOrderKey(constHandleView, key);
            },
            targetSampleRate);
    }

    auto next = std::make_shared<RenderPlan>();
    next->targetSampleRate = targetSampleRate;
    next->items.reserve(newItems.size());
    for (auto& item : newItems)
        next->items.push_back(
            std::shared_ptr<const PlaybackRegionRenderItem>(std::move(item)));
    next->sourceViewsPrepared = targetSampleRate <= 0.0
        || sourcesPreparedAtRate(next->items, targetSampleRate);

    currentPlan_ = next;
    planPublication_.publish(std::move(next));
}

void OpenTunePlaybackRenderer::prepareToPlay(double sampleRate,
                                             int maximumSamplesPerBlock,
                                             int numChannels,
                                             juce::AudioProcessor::ProcessingPrecision precision,
                                             AlwaysNonRealtime alwaysNonRealtime)
{
    juce::ignoreUnused(precision, alwaysNonRealtime);

    hostSampleRate_.store(sampleRate, std::memory_order_release);
    playbackScratch_.setSize(juce::jmax(1, numChannels),
                              juce::jmax(1, maximumSamplesPerBlock),
                              false,
                              true,
                              true);

    pendingRenderPlanSampleRate_.store(sampleRate, std::memory_order_release);
#if JUCE_DEBUG
    renderThreadId_ = {};
#endif
    if (juce::MessageManager::existsAndIsCurrentThread())
        applyPendingSampleRateUpdate();
    else
        triggerAsyncUpdate();
}

void OpenTunePlaybackRenderer::releaseResources()
{
#if JUCE_DEBUG
    renderThreadId_ = {};
#endif
    playbackScratch_.setSize(0, 0);
}

bool OpenTunePlaybackRenderer::processBlock(juce::AudioBuffer<float>& buffer,
                                             juce::AudioProcessor::Realtime realtime,
                                             const juce::AudioPlayHead::PositionInfo& positionInfo) noexcept
{
#if JUCE_DEBUG
    // readerSlot_ is a plain int: one audio thread owns it for the whole render
    // session. A second thread claiming blocks would silently swap layouts, so
    // debug pins the identity; release compiles this out.
    const auto blockThread = juce::Thread::getCurrentThreadId();
    jassert(renderThreadId_ == nullptr || renderThreadId_ == blockThread);
    renderThreadId_ = blockThread;
#endif

    const uint64_t suppressedRegionId = (realtime == juce::AudioProcessor::Realtime::yes)
        ? auditionSuppression_.suppressedRegion() : 0;
    const int numSamples = buffer.getNumSamples();
    buffer.clear();

    if (!shouldRenderPlaybackBlock(realtime, positionInfo.getIsPlaying()))
        return true;

    const auto timeInSamples = positionInfo.getTimeInSamples();
    if (numSamples <= 0 || !timeInSamples.hasValue())
        return true;

    const auto* plan = planPublication_.claimForBlock();
    if (plan == nullptr || plan->items.empty())
        return true;

    const double planSampleRate = plan->targetSampleRate;
    if (!plan->sourceViewsPrepared
        || planSampleRate <= 0.0
        || planSampleRate != hostSampleRate_.load(std::memory_order_acquire))
        return true;

    const int64_t blockStartSample = *timeInSamples;
    const PlaybackSampleGeometry::SampleSpan blockSpan{
        blockStartSample,
        blockStartSample + static_cast<int64_t>(numSamples)};

    for (const auto& handle : plan->items)
    {
        const auto& item = *handle;
        const auto overlap = PlaybackSampleGeometry::intersect(
            PlaybackSampleGeometry::hostPlaybackSpan(item.placement), blockSpan);
        if (overlap.empty() || (suppressedRegionId != 0 && item.regionId == suppressedRegionId))
            continue;

        const int destinationStartSample =
            static_cast<int>(overlap.begin - blockStartSample);
        const int samplesToCopy = static_cast<int>(overlap.end - overlap.begin);
        if (samplesToCopy <= 0 || destinationStartSample < 0)
            continue;

        const int64_t preparedGlobalIndex = PlaybackSampleGeometry::mapHostSampleToPrepared(
            item.placement,
            overlap.begin);

        const double outputStartSeconds = item.semanticAnchorSeconds
            + TimeCoordinate::samplesToSeconds(overlap.begin - item.placement.playbackBeginSample,
                                               planSampleRate);

        const PlaybackReadRequest request{item.source,
                                          preparedGlobalIndex,
                                          planSampleRate,
                                          samplesToCopy,
                                          outputStartSeconds};

        playbackScratch_.clear();
        const int copied = readPlaybackAudio(request, playbackScratch_, 0);
        const int mixSamples = juce::jmin(juce::jmin(copied, samplesToCopy),
                                          buffer.getNumSamples() - destinationStartSample);
        if (mixSamples <= 0)
            continue;

        const int channels = juce::jmin(buffer.getNumChannels(),
                                        playbackScratch_.getNumChannels());
        for (int channel = 0; channel < channels; ++channel)
            buffer.addFrom(channel,
                           destinationStartSample,
                           playbackScratch_,
                           channel,
                           0,
                           mixSamples);
    }

    return true;
}

} // namespace OpenTune
