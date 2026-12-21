#include "OpenTunePlaybackRenderer.h"

#include "../Render/ContentRenderService.h"
#include "../Utils/PlaybackAudioReader.h"
#include "../Utils/PlaybackSampleGeometry.h"

#include <algorithm>
#include <exception>
#include <iterator>
#include <unordered_set>

namespace OpenTune {

namespace {

void requireMessageThread()
{
    auto* messageManager = juce::MessageManager::getInstance();
    if (messageManager == nullptr || !messageManager->isThisTheMessageThread())
        std::terminate();
}

bool sameContinuityProvenance(const PlaybackReadSource& lhs,
                              const PlaybackReadSource& rhs) noexcept
{
    // Full native identity: buffer, sampling rate, source grid origin, revision.
    if (!(lhs.nativeSource == rhs.nativeSource))
        return false;

    if (lhs.contentSnapshot == nullptr || rhs.contentSnapshot == nullptr
        || lhs.contentSnapshot->timeGrid == nullptr || rhs.contentSnapshot->timeGrid == nullptr)
        return false;

    const bool lhsIdentity = lhs.contentSnapshot->timeGrid->isIdentity();
    const bool rhsIdentity = rhs.contentSnapshot->timeGrid->isIdentity();
    if (lhsIdentity != rhsIdentity)
        return false;

    // Identity content maps source time directly, so the same native PCM is
    // enough for slices from different modifications to share their fixed D.
    if (lhsIdentity)
        return true;

    // Non-identity Stage2 output grids are content-local. Only one output
    // domain may share a mapping; different content origins stay independent.
    const auto& lhsWindow = lhs.contentSnapshot->sourceWindow;
    const auto& rhsWindow = rhs.contentSnapshot->sourceWindow;
    return lhs.contentKey == rhs.contentKey
        && lhs.contentSnapshot->timeGrid == rhs.contentSnapshot->timeGrid
        && lhsWindow.sourceStartSeconds == rhsWindow.sourceStartSeconds
        && lhsWindow.sourceEndSeconds == rhsWindow.sourceEndSeconds;
}

bool sourcesPreparedAtRate(const std::vector<OpenTunePlaybackRenderer::PlaybackRegionRenderItem>& items,
                           double sampleRate) noexcept
{
    for (const auto& item : items) {
        if (!item.source.contentSnapshot->timeGrid->isIdentity())
            continue;
        if (item.source.preparedDry.sampleRate != sampleRate
            || item.source.renderCache == nullptr
            || !item.source.renderCache->isPreparedRateReady(sampleRate))
            return false;
    }
    return true;
}

bool renderItemBefore(const OpenTunePlaybackRenderer::PlaybackRegionRenderItem& lhs,
                      const OpenTunePlaybackRenderer::PlaybackRegionRenderItem& rhs) noexcept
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

OpenTunePlaybackRenderer::OpenTunePlaybackRenderer(
    ARA::PlugIn::DocumentController* araDc,
    OpenTuneDocumentController* docController,
    NotePitchAudition::SuppressionView auditionSuppression)
    : juce::ARAPlaybackRenderer(araDc)
    , documentController_(docController)
    , contentRenderService_(docController->getContentRenderServiceShared())
    , auditionSuppression_(auditionSuppression)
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
    publishRenderPlanFor(getPlaybackRegions(),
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
    const auto isAffectedKey = [&keys](const ContentKey& key)
    {
        return key.isValid()
            && std::find(keys.begin(), keys.end(), key) != keys.end();
    };

    bool hadAffectedItems = false;
    std::vector<PlaybackRegionRenderItem> keptItems;
    if (currentPlan_ != nullptr)
    {
        keptItems.reserve(currentPlan_->items.size());
        for (const auto& item : currentPlan_->items)
        {
            if (isAffectedKey(item.source.contentKey))
                hadAffectedItems = true;
            else
                keptItems.push_back(item);
        }
    }

    std::vector<PlaybackRegionRenderItem> refreshedItems;
    const auto ownRegions = getPlaybackRegions();
    if (!ownRegions.empty())
    {
        const std::unordered_set<juce::ARAPlaybackRegion*> ownRegionSet(
            ownRegions.begin(), ownRegions.end());
        for (size_t index = 0; index < keys.size(); ++index)
        {
            const auto& key = keys[index];
            if (!key.isValid()
                || std::find(keys.begin(), keys.begin() + static_cast<std::ptrdiff_t>(index), key)
                    != keys.begin() + static_cast<std::ptrdiff_t>(index))
                continue;

            const auto projections =
                documentController_->getPlaybackRegionProjectionsForContentKey(key);
            for (const auto& projection : projections)
            {
                if (!projection.isPlaybackRenderable()
                    || ownRegionSet.find(projection.playbackRegion) == ownRegionSet.end())
                    continue;
                PlaybackRegionRenderItem item;
                if (makeRenderItem(projection, targetSampleRate, item))
                    refreshedItems.push_back(std::move(item));
            }
        }
    }

    if (!hadAffectedItems && refreshedItems.empty())
        return;

    std::sort(refreshedItems.begin(), refreshedItems.end(), renderItemBefore);
    std::vector<PlaybackRegionRenderItem> items;
    items.reserve(keptItems.size() + refreshedItems.size());
    std::merge(keptItems.begin(), keptItems.end(),
               refreshedItems.begin(), refreshedItems.end(),
               std::back_inserter(items), renderItemBefore);

    auto next = std::make_shared<RenderPlan>();
    next->targetSampleRate = targetSampleRate;
    next->items = std::move(items);
    assignPlacementsInOrder(next->items, targetSampleRate);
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

std::shared_ptr<OpenTunePlaybackRenderer::RenderPlan> OpenTunePlaybackRenderer::buildRenderPlan(
    std::vector<juce::ARAPlaybackRegion*> playbackRegions,
    double targetSampleRate) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());

    auto nextPlan = std::make_shared<RenderPlan>();
    nextPlan->targetSampleRate = targetSampleRate;
    if (documentController_ == nullptr)
        return nextPlan;

    const auto projections = documentController_->getPlaybackRegionProjectionsFor(playbackRegions);
    nextPlan->items.reserve(projections.size());

    for (const auto& projection : projections)
    {
        if (!projection.isPlaybackRenderable())
            continue;

        PlaybackRegionRenderItem item;
        if (makeRenderItem(projection, targetSampleRate, item))
            nextPlan->items.push_back(std::move(item));
    }

    assignContinuityAndPlacements(nextPlan->items, targetSampleRate);
    return nextPlan;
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

void OpenTunePlaybackRenderer::assignContinuityAndPlacements(
    std::vector<PlaybackRegionRenderItem>& items,
    double targetSampleRate)
{
    std::sort(items.begin(), items.end(), renderItemBefore);
    assignPlacementsInOrder(items, targetSampleRate);
}

void OpenTunePlaybackRenderer::assignPlacementsInOrder(
    std::vector<PlaybackRegionRenderItem>& items,
    double targetSampleRate)
{
    for (size_t index = 0; index < items.size(); ++index)
    {
        auto& item = items[index];
        bool inheritedFromPredecessor = false;

        // Other regions may overlap between a slice and its predecessor, so the
        // predecessor is the nearest earlier item with matching provenance and
        // exact shared playback/modification boundaries.
        for (size_t earlier = index; earlier > 0; --earlier)
        {
            const auto& predecessor = items[earlier - 1];
            if (!sameContinuityProvenance(predecessor.source, item.source)
                || predecessor.endInPlaybackTime != item.startInPlaybackTime
                || predecessor.endInModificationTime != item.startInModificationTime)
                continue;

            // A warped source boundary can move within the shared Stage2
            // output domain. Its output anchor must also meet the actual
            // playback boundary under the predecessor's translation.
            if (!item.source.contentSnapshot->timeGrid->isIdentity()
                && predecessor.startInPlaybackTime
                    + (item.placementAnchorSeconds - predecessor.placementAnchorSeconds)
                    != item.startInPlaybackTime)
                continue;

            item.placement = PlaybackSampleGeometry::makeContiguousSlice(
                predecessor.placement,
                item.startInPlaybackTime,
                item.endInPlaybackTime);
            inheritedFromPredecessor = true;
            break;
        }

        if (inheritedFromPredecessor)
            continue;

        item.placement = PlaybackSampleGeometry::makePlacement(
            targetSampleRate,
            item.startInPlaybackTime,
            item.endInPlaybackTime,
            item.placementAnchorSeconds);
    }
}

void OpenTunePlaybackRenderer::publishRenderPlanFor(
    std::vector<juce::ARAPlaybackRegion*> playbackRegions,
    double targetSampleRate)
{
    requireMessageThread();
    if (documentController_ == nullptr)
        return;

    auto next = buildRenderPlan(std::move(playbackRegions), targetSampleRate);

    // Keep topology available while CRS source views catch up to the rate.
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

    for (const auto& item : plan->items)
    {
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
