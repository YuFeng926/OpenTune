#pragma once

#include "../Content/ContentKey.h"
#include "../Render/PlaybackReadSource.h"
#include "../Utils/PlaybackSampleGeometry.h"
#include <juce_core/juce_core.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#if JucePlugin_Enable_ARA
#include "OpenTuneDocumentController.h"
#endif

namespace OpenTune {

// JUCE ARA playback semantics: realtime calls render only while the host is
// playing; offline/non-realtime calls may still render while stopped.
inline bool shouldRenderPlaybackBlock(juce::AudioProcessor::Realtime realtime,
                                      bool isPlaying) noexcept
{
    return realtime != juce::AudioProcessor::Realtime::yes || isPlaying;
}

#if JucePlugin_Enable_ARA
class ContentRenderService;
struct OpenTunePlaybackRendererTestAccess;
class OpenTunePlaybackRenderer : public juce::ARAPlaybackRenderer,
                                 private juce::AsyncUpdater
{
public:
    OpenTunePlaybackRenderer(ARA::PlugIn::DocumentController* araDc,
                             OpenTuneDocumentController* docController,
                             NotePitchAudition::SuppressionView auditionSuppression);

    // Published projection of one playback region. The semantic time fields are
    // immutable snapshots of the authoritative owner values; the placement is
    // the fixed integer mapping derived from them at the plan's target rate.
    struct PlaybackRegionRenderItem
    {
        uint64_t regionId{0};
        double startInPlaybackTime{0.0};
        double endInPlaybackTime{0.0};
        double startInModificationTime{0.0};
        double endInModificationTime{0.0};
        // M of the fixed mapping: identity uses the global source time of the
        // region start; non-identity uses the TimeGrid output-domain anchor.
        double placementAnchorSeconds{0.0};
        // Content-local output time at the region's playback start, used as the
        // automation request anchor. Traversal adds integer sample spacing.
        double semanticAnchorSeconds{0.0};
        // Slices with a real predecessor share its fixed D. Predecessors are
        // resolved by source provenance and exact shared boundaries, not by
        // adjacency in the sorted plan.
        PlaybackSampleGeometry::Placement placement;
        PlaybackReadSource source;
    };

    struct RenderPlan
    {
        double targetSampleRate{0.0};
        // False while the plan rate's source dry view or the identity items'
        // RenderCache prepared view is not ready. The plan carries the region
        // topology but must not render.
        bool sourceViewsPrepared{true};
        std::vector<PlaybackRegionRenderItem> items;
    };

    ~OpenTunePlaybackRenderer() override;

    void refreshRenderPlanFromDocument();
    // Message thread: derives a new plan from the last published plan,
    // replacing the items whose content keys match with the current role
    // projections for those keys and merging them in full-plan order.
    // Publishes nothing when neither the plan nor the role has an item for
    // any of the keys.
    void refreshRenderPlanForContent(const ContentKey& key);
    void refreshRenderPlanForContent(const std::vector<ContentKey>& keys);
    void applyPendingSampleRateUpdate();

    // Message-thread pure projection: orders items by playback position,
    // resolves each item's actual predecessor, and derives the fixed mapping at
    // targetSampleRate. Exposed for contract tests.
    static void assignContinuityAndPlacements(
        std::vector<PlaybackRegionRenderItem>& items,
        double targetSampleRate);

    void prepareToPlay(double sampleRate,
                       int maximumSamplesPerBlock,
                       int numChannels,
                       juce::AudioProcessor::ProcessingPrecision precision,
                       AlwaysNonRealtime alwaysNonRealtime) override;

    void releaseResources() override;

    bool processBlock(juce::AudioBuffer<float>& buffer,
                      juce::AudioProcessor::Realtime realtime,
                      const juce::AudioPlayHead::PositionInfo& positionInfo) noexcept override;

protected:
    void didAddPlaybackRegion(ARA::PlugIn::PlaybackRegion* playbackRegion) noexcept override;
    void didRemovePlaybackRegion(ARA::PlugIn::PlaybackRegion* playbackRegion) noexcept override;

private:
    friend struct OpenTunePlaybackRendererTestAccess;

    static_assert(std::atomic<double>::is_always_lock_free);
    static_assert(std::atomic<int>::is_always_lock_free,
                  "ARA render plan handoff must be lock-free");

    // Fixed three-slot handoff between the message-thread publisher and the
    // single-threaded render reader.
    //
    // Slot ownership: writer slot, middle slot and reader slot are three
    // distinct indices at all times. middle_ carries one index plus a dirty bit.
    //   · publish() writes only the writer slot, then moves that index into
    //     middle_ marked dirty and adopts the previous middle index as the next
    //     writer slot.
    //   · claimForBlock() exchanges the dirty middle index once at block entry
    //     and keeps that slot for the whole block; the slot it hands back
    //     becomes the new middle.
    //   · A burst of publishes inside one block never recycles the plan the
    //     reader holds, and the reader touches only its own slot after the
    //     single exchange.
    //
    // Protocol invariants (structural — changing them changes the protocol):
    //   1. Single exclusive reader. readerSlot_ is a plain int; a second thread
    //      entering the read side breaks the handoff. A second reader (offline
    //      export running beside the realtime thread) builds its own plan and
    //      never shares these slots.
    //   2. Exactly three slots. The low two bits carry the index; more slots
    //      need a new protocol, not more bits.
    //   3. The reader always takes the newest version. Unclaimed publishes keep
    //      only the final version; the intermediate plans are destroyed inside
    //      the writer slot.
    //   4. The reader pays no atomic count: one load per block and one exchange
    //      only when a new version is ready. No reader registry, no retry, no
    //      spin.
    class PlanPublication
    {
    public:
        PlanPublication() = default;

        // Message thread: hands over the next immutable plan.
        void publish(std::shared_ptr<const RenderPlan> next) noexcept;

        // Render thread: claims the newest published plan for one block.
        const RenderPlan* claimForBlock() noexcept;

    private:
        static constexpr int slotCount_ = 3;
        static constexpr int slotMask_ = 0x3;
        static constexpr int dirtyBit_ = 0x4;

        std::atomic<int> middle_{1};
        int writerSlot_{0};
        int readerSlot_{2};
        std::shared_ptr<const RenderPlan> slots_[slotCount_];
    };

    void handleAsyncUpdate() override;

    std::atomic<double> hostSampleRate_{0.0};
    std::atomic<double> pendingRenderPlanSampleRate_{0.0};
    juce::AudioBuffer<float> playbackScratch_;

    OpenTuneDocumentController* documentController_ = nullptr;
    std::shared_ptr<ContentRenderService> contentRenderService_;
    NotePitchAudition::SuppressionView auditionSuppression_;

    PlanPublication planPublication_;
    // Message thread: last published plan, source for content-only updates.
    // Independent of the three-slot handoff protocol.
    std::shared_ptr<const RenderPlan> currentPlan_;
    // Debug-only pin for the single audio thread that owns readerSlot_.
#if JUCE_DEBUG
    juce::Thread::ThreadID renderThreadId_{};
#endif

    // Message thread: reads DC projections and source views into an immutable plan.
    std::shared_ptr<RenderPlan> buildRenderPlan(
        std::vector<juce::ARAPlaybackRegion*> playbackRegions,
        double targetSampleRate) const;
    // Single item builder shared by the full and incremental paths (A1 rate
    // lookup lives inside here).
    bool makeRenderItem(const OpenTuneDocumentController::PlaybackRegionProjection& projection,
                        double targetSampleRate,
                        PlaybackRegionRenderItem& item) const;
    // Shared ordered placement/continuity pass: the full path sorts first, the
    // incremental path keeps the existing order.
    static void assignPlacementsInOrder(std::vector<PlaybackRegionRenderItem>& items,
                                        double targetSampleRate);
    void publishRenderPlanFor(std::vector<juce::ARAPlaybackRegion*> playbackRegions,
                              double targetSampleRate);
    void publishRegionTopologyChange();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(OpenTunePlaybackRenderer)
};
#endif // JucePlugin_Enable_ARA

}
