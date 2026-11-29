#include "../Source/StandaloneArrangement.h"
#include "../Source/PluginProcessor.h"
#include "../Source/DSP/AutoTunePitchShifter.h"
#include "../Source/Standalone/UI/PianoRoll/PianoRollToolHandler.h"
#include "../Source/Standalone/UI/ViewMapper.h"
#include "../Source/Utils/PlacementActions.h"
#include "../Source/Utils/UndoManager.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <memory>
#include <vector>

#include <juce_gui_basics/juce_gui_basics.h>

#if defined(OPENTUNE_ENABLE_CONTROL_API)
#include "../Source/Control/ControlUiBridge.h"
#include "../Source/Control/Edit/ControlOriginAction.h"
#include "../Source/Control/Ops/ArrangementOps.h"
#include "../Source/Control/Ops/ContentTuneOps.h"
#include "../Source/Control/Ops/OpsRegistry.h"
#include "../Source/Control/Ops/OpsSupport.h"
#include "../Source/Control/Ops/ProjectReadOps.h"
#include "../Source/Control/Ops/TrackOps.h"
#include "../Source/Control/Ops/UndoOps.h"
#include "../Source/Render/RenderChunkPlanner.h"
#include "../Source/SourceStore.h"
#include "../Source/Standalone/UI/MenuBarComponent.h"
#include "../Source/Utils/ProjectPersistence.h"
#include "../Source/Utils/ProjectSession.h"

#include <string>
#endif

namespace {

using OpenTune::DomainKind;
using OpenTune::StandaloneArrangement;
using OpenTune::kMaxTrackVolumeLinear;

StandaloneArrangement::Placement makePlacement(uint64_t contentId, double start)
{
    StandaloneArrangement::Placement placement;
    placement.contentKey = {DomainKind::StandaloneClip, contentId, 0};
    placement.timelineStartSeconds = start;
    placement.durationSeconds = 2.0;
    placement.name = "test";
    return placement;
}

bool near(double lhs, double rhs)
{
    return std::abs(lhs - rhs) < 1.0e-9;
}

float correctionAtFrame(const OpenTune::EditableContentSnapshot& snapshot, int frame)
{
    for (const auto& segment : snapshot.pitchCurve->getCorrectionSegments()) {
        if (frame >= segment.startFrame && frame < segment.endFrame)
            return segment.f0Data[static_cast<std::size_t>(frame - segment.startFrame)];
    }
    return -1.0f;
}

bool nearF(float lhs, float rhs)
{
    return std::abs(lhs - rhs) < 0.001f;
}

bool expect(bool condition, const char* message)
{
    if (!condition)
        std::cerr << message << '\n';
    return condition;
}

struct ProcessorFixture
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    OpenTune::OpenTuneAudioProcessor processor;

    ProcessorFixture()
    {
        processor.prepareToPlay(44100.0, 512);
        processor.getStandaloneArrangement()->setVisibleTrackCount(4);
    }
};

bool insertTestPlacement(OpenTune::OpenTuneAudioProcessor& processor, int trackId, double start,
                         StandaloneArrangement::Placement& placement)
{
    auto* arrangement = processor.getStandaloneArrangement();
    auto* repository = processor.getStandaloneContentRepository();
    if (arrangement == nullptr || repository == nullptr)
        return false;

    const auto contentKey = repository->createClip();
    if (!contentKey.isValid())
        return false;
    placement = makePlacement(contentKey.objectId, start);
    placement.contentKey = contentKey;
    return arrangement->insertPlacement(trackId, placement);
}

bool commitGain(OpenTune::OpenTuneAudioProcessor& processor, int trackId, uint64_t placementId,
                double gain, const char* failureMessage)
{
    auto* arrangement = processor.getStandaloneArrangement();
    if (arrangement == nullptr)
        return expect(false, failureMessage);

    StandaloneArrangement::Placement placement;
    const auto plan = arrangement->getPlacementById(trackId, placementId, placement)
        ? OpenTune::planPlacementGain(placement, trackId, gain) : std::nullopt;
    if (!plan)
        return expect(false, failureMessage);

    std::vector<std::unique_ptr<OpenTune::UndoAction>> actions;
    if (!OpenTune::commitPlacementEdit(processor, *plan, actions) || actions.size() != 1)
        return expect(false, failureMessage);
    processor.getUndoManager().addAction(std::move(actions.front()));
    return true;
}

bool commitMoveBatch(OpenTune::OpenTuneAudioProcessor& processor,
                     const std::vector<OpenTune::MultiMovePlacementAction::Entry>& entries,
                     OpenTune::PlacementKey primaryAfter, const char* failureMessage)
{
    std::unique_ptr<OpenTune::UndoAction> action;
    if (!OpenTune::applyPlacementMoveBatch(processor, entries, primaryAfter, action) || action == nullptr)
        return expect(false, failureMessage);
    processor.getUndoManager().addAction(std::move(action));
    return true;
}

bool commitDeleteBatch(OpenTune::OpenTuneAudioProcessor& processor,
                       const std::vector<OpenTune::PlacementKey>& placements,
                       const char* failureMessage)
{
    auto deletion = OpenTune::commitPlacementDelete(processor, placements);
    if (deletion.undoAction == nullptr || deletion.outcomes.size() != placements.size())
        return expect(false, failureMessage);
    processor.getUndoManager().addAction(std::move(deletion.undoAction));
    return true;
}

bool testAppliedMovePublishesOnce()
{
    StandaloneArrangement arrangement;
    auto first = makePlacement(1, 1.0);
    auto second = makePlacement(2, 3.0);
    if (!arrangement.insertPlacement(0, first) || !arrangement.insertPlacement(0, second))
        return false;

    const auto before = arrangement.loadPlaybackSnapshot()->epoch;
    const auto result = arrangement.applyPlacementMoves({
        {0, 1, first.placementId, 10.0},
        {0, 1, second.placementId, 12.0}
    });

    StandaloneArrangement::Placement movedFirst;
    StandaloneArrangement::Placement movedSecond;
    const auto after = arrangement.loadPlaybackSnapshot()->epoch;
    return result == StandaloneArrangement::PlacementMoveResult::Applied
        && after == before + 1
        && !arrangement.getPlacementById(0, first.placementId, movedFirst)
        && !arrangement.getPlacementById(0, second.placementId, movedSecond)
        && arrangement.getPlacementById(1, first.placementId, movedFirst)
        && arrangement.getPlacementById(1, second.placementId, movedSecond)
        && near(movedFirst.timelineStartSeconds, 10.0)
        && near(movedSecond.timelineStartSeconds, 12.0);
}

bool testRejectedMoveIsAtomic()
{
    StandaloneArrangement arrangement;
    auto placement = makePlacement(3, 2.0);
    if (!arrangement.insertPlacement(0, placement))
        return false;

    const auto before = arrangement.loadPlaybackSnapshot()->epoch;
    const auto result = arrangement.applyPlacementMoves({
        {0, 1, placement.placementId, 8.0},
        {0, 1, 999999, 9.0}
    });

    StandaloneArrangement::Placement current;
    const bool stillAtSource = arrangement.getPlacementById(0, placement.placementId, current);
    const double sourceStart = current.timelineStartSeconds;
    const bool absentAtTarget = !arrangement.getPlacementById(1, placement.placementId, current);
    return result == StandaloneArrangement::PlacementMoveResult::Rejected
        && arrangement.loadPlaybackSnapshot()->epoch == before
        && stillAtSource
        && absentAtTarget
        && near(sourceStart, 2.0);
}

bool testUnchangedMoveDoesNotPublish()
{
    StandaloneArrangement arrangement;
    auto placement = makePlacement(4, 2.0);
    if (!arrangement.insertPlacement(0, placement))
        return false;

    const auto before = arrangement.loadPlaybackSnapshot()->epoch;
    const auto result = arrangement.applyPlacementMoves({{0, 0, placement.placementId, 2.0}});
    return result == StandaloneArrangement::PlacementMoveResult::Unchanged
        && arrangement.loadPlaybackSnapshot()->epoch == before;
}

bool testTrackVolumeUsesSharedBounds()
{
    StandaloneArrangement arrangement;
    return arrangement.setTrackVolume(0, -1.0f)
        && near(arrangement.getTrackVolume(0), 0.0)
        && arrangement.setTrackVolume(0, 0.0f)
        && near(arrangement.getTrackVolume(0), 0.0)
        && arrangement.setTrackVolume(0, kMaxTrackVolumeLinear)
        && near(arrangement.getTrackVolume(0), kMaxTrackVolumeLinear)
        && arrangement.setTrackVolume(0, kMaxTrackVolumeLinear + 1.0f)
        && near(arrangement.getTrackVolume(0), kMaxTrackVolumeLinear)
        && arrangement.setTrackVolume(0, std::numeric_limits<double>::max())
        && near(arrangement.getTrackVolume(0), kMaxTrackVolumeLinear)
        && arrangement.setTrackVolume(0, std::nextafter(4.0, 0.0))
        && near(arrangement.getTrackVolume(0), kMaxTrackVolumeLinear);
}

bool testPlaybackBorrowRetainsOldViewAndCollectsLatest()
{
    StandaloneArrangement arrangement;
    auto held = arrangement.loadPlaybackSnapshot();
    const auto initialEpoch = held->epoch;
    const auto initialVolume = held->tracks[0].volume;
    for (int i = 1; i <= 12; ++i)
        arrangement.setTrackVolume(0, static_cast<double>(i) / 4.0);

    if (held->epoch != initialEpoch || held->tracks[0].volume != initialVolume)
        return false;
    held = {};
    arrangement.collectPlaybackSnapshots();
    const auto latest = arrangement.loadPlaybackSnapshot();
    return latest->epoch == initialEpoch + 12 && near(latest->tracks[0].volume, 3.0);
}

bool testSelectionSnapshotFollowsTrackIdentityAfterDelete()
{
    StandaloneArrangement arrangement;
    auto placement = makePlacement(5, 2.0);
    if (!arrangement.insertPlacement(2, placement))
        return false;

    const auto trackIdentity = arrangement.getTrackIdentity(2);
    auto selection = arrangement.getSelectionState();
    selection.activeTrackId = 2;
    selection.activeTrackIdentity = trackIdentity;
    selection.selectedPlacementIds[2] = placement.placementId;
    selection.selectedTrackIdentities[2] = trackIdentity;
    selection.placements.insert({2, placement.placementId, trackIdentity});
    if (!arrangement.setSelectionState(selection))
        return false;

    const auto beforeDelete = arrangement.getSelectionState();
    if (!arrangement.removeTrackAndShift(0, 3) || !arrangement.setSelectionState(beforeDelete))
        return false;

    const auto restored = arrangement.getSelectionState();
    return arrangement.getTrackIdentity(1) == trackIdentity
        && restored.activeTrackId == 1
        && restored.activeTrackIdentity == trackIdentity
        && restored.selectedPlacementIds[1] == placement.placementId
        && restored.placements.count({1, placement.placementId, trackIdentity}) == 1;
}

bool testTrackDeletionReconcilesPlacementHistory()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* arrangement = processor.getStandaloneArrangement();
    auto* repository = processor.getStandaloneContentRepository();
    if (!expect(arrangement != nullptr && repository != nullptr, "track-delete fixture stores unavailable"))
        return false;

    StandaloneArrangement::Placement survivor, placementA, placementB;
    if (!expect(insertTestPlacement(processor, 2, 1.0, survivor), "could not create the surviving placement")
        || !expect(insertTestPlacement(processor, 0, 2.0, placementA), "could not create placement A")
        || !expect(insertTestPlacement(processor, 1, 3.0, placementB), "could not create placement B"))
        return false;

    auto& history = processor.getUndoManager();
    const auto survivorIdentity = arrangement->getTrackIdentity(2);
    if (!commitGain(processor, 2, survivor.placementId, 0.75,
                    "could not commit the surviving gain edit")
        || !commitGain(processor, 0, placementA.placementId, 0.25,
                       "could not commit placement A gain edit")
        || !commitDeleteBatch(processor, {{0, placementA.placementId}, {1, placementB.placementId}},
                              "could not commit the cross-track delete"))
        return false;

    const int visibleTrackCount = arrangement->getVisibleTrackCount();
    if (!expect(processor.deleteTrack(1, visibleTrackCount), "could not delete track B"))
        return false;
    processor.runReclaimSweepOnMessageThread();

    if (!expect(history.size() == 1 && history.cursor() == 1,
                "track deletion and sweep must leave only the valid surviving edit"))
        return false;
    const int survivorTrack = arrangement->findTrackIndexByIdentity(survivorIdentity);
    StandaloneArrangement::Placement currentSurvivor;
    if (!expect(survivorTrack == 1
                    && arrangement->getPlacementById(survivorTrack, survivor.placementId, currentSurvivor)
                    && near(currentSurvivor.gain, 0.75),
                "track deletion must preserve the shifted surviving placement and gain"))
        return false;
    const auto retiredPlacements = arrangement->getRetiredPlacements();
    const bool placementAStillRetired = std::any_of(retiredPlacements.begin(), retiredPlacements.end(),
        [&placementA](const auto& retired) { return retired.placementId == placementA.placementId; });
    if (!expect(!placementAStillRetired && repository->findClip(placementA.contentKey) == nullptr,
                "sweep must reclaim A after its cross-track delete history is clipped"))
        return false;

    auto* validatedTop = history.peekUndo();
    if (!expect(validatedTop != nullptr && history.peekUndo() == validatedTop
                    && history.size() == 1 && history.cursor() == 1,
                "post-sweep undo top must validate as the sole surviving edit"))
        return false;
    if (!expect(history.undo() == validatedTop,
                "undo must apply the exact action previously returned by peekUndo"))
        return false;

    StandaloneArrangement::Placement undoneSurvivor;
    return expect(history.size() == 1 && history.cursor() == 0
                      && arrangement->getPlacementById(survivorTrack, survivor.placementId, undoneSurvivor)
                      && near(undoneSurvivor.gain, 1.0),
                  "validated undo must restore the surviving placement gain");
}

bool testDeletedMoveSourceClipsGainHistory()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* arrangement = processor.getStandaloneArrangement();
    if (!expect(arrangement != nullptr, "move-source fixture arrangement unavailable"))
        return false;

    StandaloneArrangement::Placement placementP, placementQ;
    if (!expect(insertTestPlacement(processor, 0, 1.0, placementP), "could not create placement P")
        || !expect(insertTestPlacement(processor, 2, 2.0, placementQ), "could not create placement Q"))
        return false;

    auto& history = processor.getUndoManager();
    const auto trackBIdentity = arrangement->getTrackIdentity(1);
    const auto trackDIdentity = arrangement->getTrackIdentity(3);
    if (!commitGain(processor, 0, placementP.placementId, 0.5, "could not commit P gain edit")
        || !commitMoveBatch(processor,
                            {{0, 1, placementP.placementId, placementP.timelineStartSeconds, 5.0},
                             {2, 3, placementQ.placementId, placementQ.timelineStartSeconds, 7.0}},
                            {1, placementP.placementId}, "could not commit the two-placement move"))
        return false;

    if (!expect(processor.deleteTrack(2, arrangement->getVisibleTrackCount()),
                "could not delete the now-empty C track"))
        return false;
    processor.runReclaimSweepOnMessageThread();

    StandaloneArrangement::Placement currentP, currentQ;
    const int trackD = arrangement->findTrackIndexByIdentity(trackDIdentity);
    if (!expect(history.size() == 0 && history.cursor() == 0 && history.peekUndo() == nullptr,
                "invalid batch move and its now-mislocated prior gain must both leave history"))
        return false;
    return expect(arrangement->findTrackIndexByIdentity(trackBIdentity) == 1
                      && arrangement->getPlacementById(1, placementP.placementId, currentP)
                      && near(currentP.gain, 0.5)
                      && trackD == 2
                      && arrangement->getPlacementById(trackD, placementQ.placementId, currentQ),
                  "P must remain on B at gain 0.5 and Q must remain on shifted D");
}

bool testMoveHistorySurvivesSweepAcrossUndoRedoCursor()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* arrangement = processor.getStandaloneArrangement();
    if (!expect(arrangement != nullptr, "move replay fixture arrangement unavailable"))
        return false;

    StandaloneArrangement::Placement placement;
    if (!expect(insertTestPlacement(processor, 0, 1.0, placement), "could not create replay placement"))
        return false;

    auto& history = processor.getUndoManager();
    if (!commitGain(processor, 0, placement.placementId, 0.5, "could not commit replay gain edit")
        || !commitMoveBatch(processor, {{0, 1, placement.placementId, placement.timelineStartSeconds, 4.0}},
                            {1, placement.placementId}, "could not commit replay move"))
        return false;

    auto* moveAction = history.peekUndo();
    processor.runReclaimSweepOnMessageThread();
    if (!expect(history.size() == 2 && history.cursor() == 2 && history.peekUndo() == moveAction,
                "sweep must retain the prior A gain while the move places the clip on B"))
        return false;
    if (!expect(moveAction != nullptr && history.undo() == moveAction,
                "initial undo must return the move action"))
        return false;
    if (!expect(history.size() == 2 && history.cursor() == 1,
                "move undo must place the history cursor between gain and move"))
        return false;

    processor.runReclaimSweepOnMessageThread();
    auto* gainAction = history.peekUndo();
    if (!expect(history.size() == 2 && history.cursor() == 1 && gainAction != nullptr
                    && history.peekRedo() == moveAction,
                "sweep must preserve valid history on both sides of the cursor"))
        return false;
    StandaloneArrangement::Placement current;
    if (!expect(arrangement->getPlacementById(0, placement.placementId, current) && near(current.gain, 0.5),
                "sweep must preserve the placement at its intermediate A state"))
        return false;

    if (!expect(history.undo() == gainAction
                    && arrangement->getPlacementById(0, placement.placementId, current)
                    && near(current.gain, 1.0),
                "undo after sweep must apply the gain edit at A"))
        return false;
    if (!expect(history.peekRedo() == gainAction && history.redo() == gainAction
                    && arrangement->getPlacementById(0, placement.placementId, current)
                    && near(current.gain, 0.5),
                "redo after sweep must restore gain before replaying the move"))
        return false;
    return expect(history.peekRedo() == moveAction && history.redo() == moveAction
                      && history.size() == 2 && history.cursor() == 2
                      && arrangement->getPlacementById(1, placement.placementId, current)
                      && near(current.timelineStartSeconds, 4.0)
                      && near(current.gain, 0.5),
                  "move redo after sweep must place the gained clip on B");
}

bool testDeleteRevivalRetainsPriorGainHistory()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* arrangement = processor.getStandaloneArrangement();
    auto* repository = processor.getStandaloneContentRepository();
    if (!expect(arrangement != nullptr && repository != nullptr,
                "delete-revival fixture stores unavailable"))
        return false;

    StandaloneArrangement::Placement placement;
    if (!expect(insertTestPlacement(processor, 0, 1.0, placement), "could not create revival placement"))
        return false;

    auto& history = processor.getUndoManager();
    if (!commitGain(processor, 0, placement.placementId, 0.5, "could not commit pre-delete gain edit")
        || !commitDeleteBatch(processor, {{0, placement.placementId}}, "could not commit placement delete"))
        return false;

    processor.runReclaimSweepOnMessageThread();
    if (!expect(history.size() == 2 && history.cursor() == 2
                    && repository->isRetired(placement.contentKey),
                "sweep must retain delete and gain history while delete can revive the placement"))
        return false;

    auto* deleteAction = history.peekUndo();
    if (!expect(deleteAction != nullptr && history.undo() == deleteAction
                    && !repository->isRetired(placement.contentKey),
                "undo after sweep must revive the deleted content"))
        return false;
    StandaloneArrangement::Placement current;
    if (!expect(arrangement->getPlacementById(0, placement.placementId, current) && near(current.gain, 0.5),
                "delete undo must restore the placement before its gain undo"))
        return false;

    auto* gainAction = history.peekUndo();
    if (!expect(gainAction != nullptr && history.undo() == gainAction
                    && arrangement->getPlacementById(0, placement.placementId, current)
                    && near(current.gain, 1.0),
                "retained pre-delete gain must undo after placement revival"))
        return false;
    return expect(history.peekRedo() == gainAction && history.redo() == gainAction
                      && arrangement->getPlacementById(0, placement.placementId, current)
                      && near(current.gain, 0.5),
                  "retained pre-delete gain must redo after placement revival");
}

bool testSplitMergeHistorySurvivesBothReplayDirections()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* arrangement = processor.getStandaloneArrangement();
    auto* repository = processor.getStandaloneContentRepository();
    StandaloneArrangement::Placement original;
    if (!expect(insertTestPlacement(processor, 0, 1.0, original), "could not create split/merge placement"))
        return false;

    auto* content = repository->findClip(original.contentKey);
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 88200);
    audio->clear();
    content->applyImportedSource({111, {}, 0.0, 2.0}, {audio, 44100.0, 0}, 0);
    content->applyAudioBuffer(audio, 44100.0);
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setSampleRate(44100.0);
    curve->setHopSize(441);
    curve->setOriginalF0(std::vector<float>(200, 220.0f));
    content->applyOriginalF0(std::move(curve));

    auto& history = processor.getUndoManager();
    if (!commitGain(processor, 0, original.placementId, 0.5, "could not commit pre-split gain"))
        return false;
    const auto snapshot = processor.getContentSnapshot(original.contentKey);
    auto split = OpenTune::commitPlacementSplit(processor, 0, original.placementId,
        OpenTune::planPlacementSplit(original, *snapshot, 2.0));
    if (!expect(split.has_value(), "could not split the original placement"))
        return false;
    const auto splitOutcome = split->outcome;
    history.addAction(std::move(split->undoAction));

    StandaloneArrangement::Placement leading, trailing;
    if (!expect(arrangement->getPlacementById(0, splitOutcome.leadingPlacementId, leading)
                    && arrangement->getPlacementById(0, splitOutcome.trailingPlacementId, trailing),
                "split must create both child placements"))
        return false;
    auto merge = OpenTune::commitPlacementMerge(processor, OpenTune::planPlacementMerge(
        0, leading, *processor.getContentSnapshot(leading.contentKey),
        0, trailing, *processor.getContentSnapshot(trailing.contentKey)));
    if (!expect(merge.has_value(), "could not merge the split placements"))
        return false;
    const auto mergedId = merge->outcome.mergedPlacementId;
    history.addAction(std::move(merge->undoAction));
    if (!commitGain(processor, 0, mergedId, 0.75, "could not commit post-merge gain"))
        return false;

    processor.runReclaimSweepOnMessageThread();
    if (!expect(history.size() == 4 && history.cursor() == 4,
                "undo replay must retain gain/split/merge/gain history"))
        return false;
    for (int index = 0; index < 4; ++index)
        if (!expect(history.undo() != nullptr, "split/merge history must undo all four actions"))
            return false;
    StandaloneArrangement::Placement restored;
    if (!expect(arrangement->getNumPlacements(0) == 1
                    && arrangement->getPlacementById(0, original.placementId, restored)
                    && near(restored.gain, 1.0),
                "undo must revive the original placement and gain"))
        return false;

    processor.runReclaimSweepOnMessageThread();
    if (!expect(history.size() == 4 && history.cursor() == 0,
                "redo replay must retain both lineage changes and the final merged gain"))
        return false;
    for (int index = 0; index < 4; ++index)
        if (!expect(history.redo() != nullptr, "split/merge history must redo all four actions"))
            return false;
    return expect(arrangement->getNumPlacements(0) == 1
                      && arrangement->getPlacementById(0, mergedId, restored)
                      && near(restored.gain, 0.75),
                  "redo must restore the merged placement and its final gain");
}

#if defined(OPENTUNE_ENABLE_CONTROL_API)
class TrackMixBridge final : public OpenTune::ControlUiBridge
{
public:
    explicit TrackMixBridge(StandaloneArrangement& arrangement) : arrangement_(arrangement) {}

    std::optional<BusyState> queryBusy() const override { return BusyState{}; }
    std::optional<int> visibleTrackCount() const override { return 1; }

    bool setTrackMix(int trackId, std::optional<bool>, std::optional<bool>, std::optional<double> volumeLinear,
                     std::optional<std::uint32_t>) override
    {
        lastVolume_ = volumeLinear;
        return !volumeLinear || arrangement_.setTrackVolume(trackId, *volumeLinear);
    }

    const std::optional<double>& lastVolume() const { return lastVolume_; }

private:
    StandaloneArrangement& arrangement_;
    std::optional<double> lastVolume_;
};

class ArrangementUndoBridge final : public OpenTune::ControlUiBridge
{
public:
    explicit ArrangementUndoBridge(OpenTune::OpenTuneAudioProcessor& processor) : processor_(processor) {}

    std::optional<BusyState> queryBusy() const override { return BusyState{}; }
    std::optional<int> visibleTrackCount() const override
    {
        const auto* arrangement = processor_.getStandaloneArrangement();
        return arrangement != nullptr ? std::optional<int>(arrangement->getVisibleTrackCount()) : std::nullopt;
    }
    std::optional<ViewState> viewState() const override { return ViewState{"arrangement", 0}; }
    std::optional<std::vector<std::uint64_t>> selectedPlacementIds() const override
    {
        std::vector<std::uint64_t> ids;
        const auto* arrangement = processor_.getStandaloneArrangement();
        if (arrangement != nullptr) {
            const int trackId = arrangement->getActiveTrackId();
            if (trackId >= 0 && arrangement->getSelectedPlacementId(trackId) != 0)
                ids.push_back(arrangement->getSelectedPlacementId(trackId));
        }
        return ids;
    }
    void onStructureChanged() override { ++structureNotifications; }
    OpenTune::UndoAction* performUndoRedo(
        bool undo, const std::function<bool(OpenTune::UndoAction*)>& validateTop) override
    {
        auto& manager = processor_.getUndoManager();
        auto* top = undo ? manager.peekUndo() : manager.peekRedo();
        if (validateTop && !validateTop(top))
            return nullptr;
        if (top == nullptr)
            return nullptr;
        auto* applied = undo ? manager.undo() : manager.redo();
        if (applied != nullptr)
            onStructureChanged();
        return applied;
    }

    int structureNotifications = 0;

private:
    OpenTune::OpenTuneAudioProcessor& processor_;
};

bool runControlMethod(const OpenTune::ControlMethod& method, OpenTune::ControlOpContext& context,
                      const OpenTune::JsonValue& params, OpenTune::JsonValue& response)
{
    std::shared_ptr<const void> parsed;
    std::string why;
    if (!method.parse(params, parsed, why)) {
        std::cerr << "Control request parsing failed: " << why << '\n';
        return false;
    }
    const auto result = method.run(context, parsed.get());
    if (!result.ok()) {
        std::cerr << "Control request failed: " << result.error().fullMessage() << '\n';
        return false;
    }
    response = result.value();
    return true;
}

bool runControlMethod(const OpenTune::ControlMethodTable& methods, const char* name,
                      OpenTune::ControlOpContext& context, const OpenTune::JsonValue& params,
                      OpenTune::JsonValue& response)
{
    const auto* method = methods.find(name);
    return method != nullptr && runControlMethod(*method, context, params, response);
}

const OpenTune::JsonValue* historyTop(const OpenTune::JsonValue& response, const char* direction)
{
    const auto* history = response.find("history");
    return history != nullptr ? history->find(direction) : nullptr;
}

bool testControlDeleteUndoSurvivesSweep()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* arrangement = processor.getStandaloneArrangement();
    auto* repository = processor.getStandaloneContentRepository();
    if (arrangement == nullptr || repository == nullptr)
        return false;

    const auto contentKey = repository->createClip();
    auto* content = repository->findClip(contentKey);
    if (content == nullptr)
        return false;
    OpenTune::Note note;
    note.startTime = 0.25;
    note.endTime = 0.75;
    note.pitch = 440.0f;
    note.originalPitch = 440.0f;
    content->applyNotes({note});

    auto placement = makePlacement(contentKey.objectId, 1.0);
    if (!arrangement->insertPlacement(0, placement))
        return false;
    const auto placementId = placement.placementId;

    ArrangementUndoBridge bridge(processor);
    OpenTune::ControlInstanceFacts facts;
    facts.instanceId = "0123456789abcdef0123456789abcdef";
    auto history = std::make_shared<OpenTune::ControlHistory>();
    OpenTune::ControlOpContext context(processor, &bridge, facts, nullptr, {}, history);
    OpenTune::ControlMethodTable methods;
    OpenTune::registerProjectReadOps(methods);
    OpenTune::registerArrangementOps(methods);
    OpenTune::registerUndoOps(methods);

    OpenTune::JsonValue project;
    if (!runControlMethod(methods, "project.get", context, OpenTune::JsonValue::object(), project))
        return false;
    const auto* asOf = project.find("asOf");
    const auto* arrangementRevision = asOf != nullptr ? asOf->find("arrangementRevision") : nullptr;
    const auto* placements = project.find("placements");
    if (arrangementRevision == nullptr || !arrangementRevision->isString() || placements == nullptr
        || !placements->isArray() || placements->size() != 1)
        return expect(false, "project.get must expose one placement and an arrangement revision");
    const auto* placementHandle = placements->at(0).find("placementId");
    if (placementHandle == nullptr || !placementHandle->isString())
        return false;

    auto deleteParams = OpenTune::JsonValue::object();
    deleteParams.appendMember("expectedArrangementRevision", OpenTune::JsonValue::string(arrangementRevision->text()));
    auto deleteOp = OpenTune::JsonValue::object();
    deleteOp.appendMember("op", OpenTune::JsonValue::string("delete"));
    auto placementIds = OpenTune::JsonValue::array();
    placementIds.append(OpenTune::JsonValue::string(placementHandle->text()));
    deleteOp.appendMember("placementIds", std::move(placementIds));
    auto ops = OpenTune::JsonValue::array();
    ops.append(std::move(deleteOp));
    deleteParams.appendMember("ops", std::move(ops));
    deleteParams.appendMember("confirm", OpenTune::JsonValue::boolean(true));
    OpenTune::JsonValue deleted;
    if (!runControlMethod(methods, "arrangement.edit", context, deleteParams, deleted))
        return false;

    processor.runReclaimSweepOnMessageThread();
    const auto retiredPlacements = arrangement->getRetiredPlacements();
    const auto* retiredContent = repository->getRetiredContent(contentKey);
    if (arrangement->getNumPlacements(0) != 0 || !repository->isRetired(contentKey)
        || retiredContent == nullptr || retiredContent->content.notes.size() != 1
        || retiredContent->content.notes[0].pitch != 440.0f
        || bridge.structureNotifications != 1
        || std::none_of(retiredPlacements.begin(), retiredPlacements.end(), [placementId](const auto& retired) {
               return retired.placementId == placementId;
           }))
        return expect(false, "Control delete sweep must retain the placement and note payload");

    OpenTune::JsonValue historyResponse;
    if (!runControlMethod(methods, "edit.getHistory", context, OpenTune::JsonValue::object(), historyResponse))
        return false;
    const auto* undoTop = historyTop(historyResponse, "undoTop");
    const auto* unsafe = undoTop != nullptr ? undoTop->find("unsafe") : nullptr;
    const auto* undoId = undoTop != nullptr ? undoTop->find("undoId") : nullptr;
    if (unsafe == nullptr || !unsafe->isBoolean() || unsafe->asBoolean()
        || undoId == nullptr || !undoId->isString())
        return expect(false, "Control delete history must expose a safe undoId");
    const std::string actualUndoId = undoId->text();

    auto stepParams = OpenTune::JsonValue::object();
    stepParams.appendMember("expectedUndoId", OpenTune::JsonValue::string(actualUndoId));
    OpenTune::JsonValue undone;
    if (!runControlMethod(methods, "edit.undo", context, stepParams, undone))
        return false;
    OpenTune::StandaloneArrangement::Placement restored;
    const auto restoredContent = processor.getContentSnapshot(contentKey);
    const auto selection = bridge.selectedPlacementIds();
    if (!arrangement->getPlacementById(0, placementId, restored) || restored.isRetired
        || restored.contentKey != contentKey || restoredContent == nullptr || restoredContent->notes.size() != 1
        || restoredContent->notes[0].pitch != 440.0f || restoredContent->notes[0].startTime != 0.25
        || restoredContent->notes[0].endTime != 0.75 || repository->isRetired(contentKey)
        || arrangement->getSelectedPlacementId(0) != placementId || !selection || selection->size() != 1
        || selection->front() != placementId || bridge.structureNotifications != 2)
        return expect(false, "Control undo must restore placement, notes and selection");

    if (!runControlMethod(methods, "edit.getHistory", context, OpenTune::JsonValue::object(), historyResponse))
        return false;
    const auto* redoTop = historyTop(historyResponse, "redoTop");
    const auto* redoId = redoTop != nullptr ? redoTop->find("undoId") : nullptr;
    if (redoId == nullptr || !redoId->isString() || redoId->text() != actualUndoId)
        return expect(false, "Control redo must retain the original undoId");
    OpenTune::JsonValue redone;
    if (!runControlMethod(methods, "edit.redo", context, stepParams, redone))
        return false;
    if (bridge.structureNotifications != 3)
        return false;

    processor.runReclaimSweepOnMessageThread();
    const auto finalRetiredPlacements = arrangement->getRetiredPlacements();
    const auto* finalRetiredContent = repository->getRetiredContent(contentKey);
    return arrangement->getNumPlacements(0) == 0 && repository->isRetired(contentKey)
        && finalRetiredContent != nullptr && finalRetiredContent->content.notes.size() == 1
        && finalRetiredContent->content.notes[0].pitch == 440.0f
        && std::any_of(finalRetiredPlacements.begin(), finalRetiredPlacements.end(), [placementId](const auto& retired) {
               return retired.placementId == placementId;
           });
}

bool testNotesOnlyMenuAndControlParity()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    StandaloneArrangement::Placement placement;
    if (!insertTestPlacement(processor, 0, 0.0, placement))
        return false;
    const auto key = placement.contentKey;
    auto* content = processor.getStandaloneContentRepository()->findClip(key);
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 88200);
    audio->clear();
    const auto sourceId = processor.getSourceStore()->createSource({"parity", {}, audio, 44100.0, 1, 88200});
    content->applyImportedSource({sourceId, {}, 0.0, 2.0}, {audio, 44100.0, 0}, 0);
    content->applyAudioBuffer(audio, 44100.0);
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->replaceOriginalAnalysis(std::vector<float>(200, 220.0f), {}, 441, 44100.0);
    content->applyOriginalF0(std::move(curve));

    auto* renderService = processor.getContentRenderService();
    renderService->pauseRenderWorker();
    const auto cache = renderService->getOrCreateRenderCache(key);
    const auto snapshot = processor.getContentSnapshot(key);
    renderService->publishPlaybackSource(key, OpenTune::makePlaybackReadSource(
        key, snapshot, snapshot->nativeSource, audio, 44100.0, 0, cache, renderService->getTimeStretchCache()));

    OpenTune::ProjectSession project(processor, processor.getAppPreferences());
    processor.setContentEditCompletedCallback([&project](OpenTune::ContentKey) { project.markDirty(); });
    OpenTune::MenuBarComponent menu(processor);
    menu.noteGenerationContext = [key] { return std::make_pair(key, OpenTune::NoteGeneratorParams{}); };
    const auto editMenu = menu.getMenuForIndex(1, {});
    juce::PopupMenu::MenuItemIterator items(editMenu);
    int menuItemId = 0;
    while (items.next()) {
        const auto& item = items.getItem();
        if (item.text == LOC(kRegenerateNotes) && item.isEnabled)
            menuItemId = item.itemID;
    }
    if (!expect(menuItemId != 0, "regenerate notes must be enabled for usable Ready F0"))
        return false;

    OpenTune::ControlInstanceFacts facts;
    facts.instanceId = "0123456789abcdef0123456789abcdef";
    OpenTune::ControlOpContext context(processor, nullptr, facts);
    OpenTune::ControlMethodTable methods;
    OpenTune::registerContentTuneOps(methods);
    const auto contentId = OpenTune::controlContentId(context, key);
    auto& undo = processor.getUndoManager();
    const auto run = [&](bool viaControl, bool voiced) -> juce::ValueTree {
        auto f0 = std::make_shared<OpenTune::PitchCurve>();
        f0->replaceOriginalAnalysis(std::vector<float>(200, voiced ? 220.0f : 0.0f), {}, 441, 44100.0);
        f0->replaceCorrectionSegments({{10, 14, {221.0f, 222.0f, 223.0f, 224.0f},
                                        OpenTune::PitchCorrectionSegment::Source::HandDraw}});
        content->applyOriginalF0(std::move(f0));
        content->applyNotes({});
        cache->clear();
        project.clearDirty();
        if (!commitGain(processor, 0, placement.placementId, 0.5, "could not seed redo history")
            || undo.undo() == nullptr || !undo.canRedo())
            return {};
        const auto before = processor.getContentSnapshot(key);
        const auto dirtyBefore = project.getDirtyGeneration();
        if (viaControl) {
            auto params = OpenTune::JsonValue::object();
            params.appendMember("contentId", OpenTune::JsonValue::string(contentId));
            params.appendMember("mode", OpenTune::JsonValue::string("notesOnly"));
            params.appendMember("expectedRevision", OpenTune::JsonValue::string(
                OpenTune::controlContentVersions(context, contentId, *before).revision()));
            OpenTune::JsonValue response;
            if (!runControlMethod(methods, "content.autoTune", context, params, response))
                return {};
        } else {
            menu.menuItemSelected(menuItemId, 1);
        }

        const auto after = processor.getContentSnapshot(key);
        if (!expect(undo.size() == 0 && project.isDirty() && project.getDirtyGeneration() == dirtyBefore + 1
                        && after->notesRevision == before->notesRevision + 1
                        && after->pitchCurve == before->pitchCurve,
                    "notesOnly must commit exactly once, preserve the curve, clear redo and mark dirty"))
            return {};

        int64_t coveredSamples = 0;
        for (const auto& job : cache->getPendingJobs()) {
            OpenTune::RenderCache::RunningChunkSnapshot chunk;
            if (!expect(job.startSample == coveredSamples && cache->claimPendingJob(job)
                            && cache->getRunningChunk(job.startSample, chunk)
                            && chunk.lastRequestedContentRevision == after->contentRevision,
                        "notesOnly must queue contiguous render chunks for the committed content revision"))
                return {};
            coveredSamples = chunk.endSampleExclusive;
        }
        if (!expect(coveredSamples == audio->getNumSamples(), "notesOnly must render the whole content"))
            return {};

        const juce::TemporaryFile file(juce::File::getCurrentWorkingDirectory().getChildFile("notes-parity.otproj"));
        OpenTune::ProjectPersistence persistence;
        if (!expect(persistence.writeProjectFile(project.captureSnapshot(), file.getFile()),
                    "could not save generated topology")) {
            std::cerr << file.getFile().getFullPathName() << '\n';
            return {};
        }
        auto saved = persistence.readProjectFile(file.getFile());
        if (!expect(saved.ok() && saved.value().contents.size() == 1
                        && saved.value().contents.front().noteTopologyInitialized
                        && saved.value().contents.front().notes.size() == (voiced ? 1u : 0u)
                        && saved.value().contents.front().correctionSegments.size() == 1,
                    "generated topology and existing correction must survive save and reopen"))
            return {};
        return persistence.toValueTree(saved.value()).getChildWithName("Contents");
    };
    bool passed = true;
    for (const bool voiced : {true, false}) {
        const auto gui = run(false, voiced);
        const auto api = run(true, voiced);
        passed = expect(gui.isValid() && api.isValid() && gui.isEquivalentTo(api),
                        "menu and Control must persist the same content") && passed;
    }
    processor.setContentEditCompletedCallback({});
    return passed;
}

#endif

bool testSelectedParameterSubmitPreservesCorrectionEdges()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return false;
    const auto key = repository->createClip();
    auto* clip = repository->findClip(key);
    if (clip == nullptr)
        return false;

    const OpenTune::F0Timeline timeline(1, 1.0, 216);
    std::vector<OpenTune::Note> notes;
    const std::vector<std::pair<int, int>> noteFrames{{32, 64}, {64, 96}, {96, 120},
                                                       {120, 152}, {152, 184}};
    for (std::size_t i = 0; i < noteFrames.size(); ++i) {
        OpenTune::Note note;
        note.startTime = timeline.timeAtFrame(noteFrames[i].first);
        note.endTime = timeline.timeAtFrame(noteFrames[i].second);
        note.pitch = note.originalPitch = 220.0f;
        note.pitchOffset = static_cast<float>(i * 2);
        note.retuneSpeed = 0.2f;
        notes.push_back(note);
    }

    OpenTune::PitchCorrectionSegment left(92, 101, {}, OpenTune::PitchCorrectionSegment::Source::HandDraw);
    OpenTune::PitchCorrectionSegment center(106, 111, {}, OpenTune::PitchCorrectionSegment::Source::HandDraw);
    OpenTune::PitchCorrectionSegment right(116, 124, {}, OpenTune::PitchCorrectionSegment::Source::LineAnchor);
    for (auto* segment : {&left, &center, &right}) {
        for (int frame = segment->startFrame; frame < segment->endFrame; ++frame) {
            segment->f0Data.push_back(400.0f + static_cast<float>(frame));
            segment->baseF0Data.push_back(600.0f + static_cast<float>(frame));
        }
        segment->parameterSnapshot = {0.37f, 17.0f, 8.5f, 1.4f};
    }
    auto curveSnapshot = std::make_shared<const OpenTune::PitchCurveSnapshot>(
        std::vector<float>(216, 220.0f), std::vector<float>(216, 1.0f),
        std::vector<OpenTune::PitchCorrectionSegment>{left, center, right}, 1, 1.0);
    clip->applyPitchCurve(OpenTune::PitchCurve::fromSnapshot(curveSnapshot));
    clip->applyNotes(notes);

    const auto frameState = [](const OpenTune::EditableContentSnapshot& snapshot, int frame) {
        struct State {
            bool covered = false;
            float f0 = 0.0f;
            float base = 0.0f;
            OpenTune::PitchCorrectionSegment::Source source = OpenTune::PitchCorrectionSegment::Source::None;
        } state;
        for (const auto& segment : snapshot.pitchCurve->getCorrectionSegments()) {
            if (frame < segment.startFrame || frame >= segment.endFrame)
                continue;
            const auto offset = static_cast<std::size_t>(frame - segment.startFrame);
            state.covered = true;
            state.f0 = segment.f0Data[offset];
            state.base = segment.baseF0Data[offset];
            state.source = segment.source;
            break;
        }
        return state;
    };
    const auto before = processor.getContentSnapshot(key);
    if (before == nullptr)
        return false;
    const auto leftBefore = frameState(*before, 96);
    const auto rightBefore = frameState(*before, 119);
    const auto edit = processor.editSelectedNoteParameter(
        key, {0, 1, 3, 4}, before->notesRevision,
        OpenTune::AudioEditingScheme::ParameterId::RetuneSpeed,
        0.8f, 0.8f, 17.0f, 8.5f, "Edit note");
    if (edit.status != OpenTune::AudioEditingScheme::ParameterEditStatus::Applied || !edit.changed
        || processor.getUndoManager().size() != 1)
        return false;

    const auto hasNoteBasedAt = [](const OpenTune::EditableContentSnapshot& snapshot, int frame) {
        return std::any_of(snapshot.pitchCurve->getCorrectionSegments().begin(),
                           snapshot.pitchCurve->getCorrectionSegments().end(), [frame](const auto& segment) {
            return segment.startFrame <= frame && frame < segment.endFrame
                && segment.source == OpenTune::PitchCorrectionSegment::Source::NoteBased;
        });
    };
    const auto after = processor.getContentSnapshot(key);
    if (after == nullptr)
        return false;
    const auto leftAfter = frameState(*after, 96);
    const auto rightAfter = frameState(*after, 119);
    const auto unchangedEdges = leftBefore.covered && leftAfter.covered
        && leftBefore.f0 == 496.0f && leftAfter.f0 == 496.0f
        && leftBefore.base == 696.0f && leftAfter.base == 696.0f
        && leftBefore.source == OpenTune::PitchCorrectionSegment::Source::HandDraw
        && leftAfter.source == leftBefore.source
        && rightBefore.covered && rightAfter.covered
        && rightBefore.f0 == 519.0f && rightAfter.f0 == 519.0f
        && rightBefore.base == 719.0f && rightAfter.base == 719.0f
        && rightBefore.source == OpenTune::PitchCorrectionSegment::Source::LineAnchor
        && rightAfter.source == rightBefore.source;
    if (!expect(unchangedEdges && hasNoteBasedAt(*after, 40) && hasNoteBasedAt(*after, 130),
                "processor parameter commit must preserve C edge frames and write both selected bodies"))
        return false;

    const auto segmentListsEqual = [](const std::vector<OpenTune::PitchCorrectionSegment>& left,
                                      const std::vector<OpenTune::PitchCorrectionSegment>& right) {
        if (left.size() != right.size())
            return false;
        for (std::size_t i = 0; i < left.size(); ++i) {
            const auto& a = left[i];
            const auto& b = right[i];
            if (a.startFrame != b.startFrame || a.endFrame != b.endFrame
                || a.f0Data != b.f0Data || a.baseF0Data != b.baseF0Data
                || a.source != b.source
                || a.parameterSnapshot.retuneSpeed != b.parameterSnapshot.retuneSpeed
                || a.parameterSnapshot.vibratoDepth != b.parameterSnapshot.vibratoDepth
                || a.parameterSnapshot.vibratoRate != b.parameterSnapshot.vibratoRate
                || a.parameterSnapshot.pitchDriftScale != b.parameterSnapshot.pitchDriftScale)
                return false;
        }
        return true;
    };
    auto& history = processor.getUndoManager();
    if (history.undo() == nullptr)
        return false;
    auto undone = processor.getContentSnapshot(key);
    if (undone == nullptr || !segmentListsEqual(undone->pitchCurve->getCorrectionSegments(),
                                                before->pitchCurve->getCorrectionSegments()))
        return expect(false, "processor parameter undo must restore the complete curve segment list");
    if (history.redo() == nullptr)
        return false;
    auto redone = processor.getContentSnapshot(key);
    return expect(redone != nullptr && unchangedEdges
                      && hasNoteBasedAt(*redone, 40) && hasNoteBasedAt(*redone, 130)
                      && segmentListsEqual(redone->pitchCurve->getCorrectionSegments(),
                                           after->pitchCurve->getCorrectionSegments()),
                  "processor parameter redo must preserve context and restore both writes");
}

bool testProtectedNeighborUsesRealSecondBoundary()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return false;
    const auto key = repository->createClip();
    auto* clip = repository->findClip(key);
    if (clip == nullptr)
        return false;

    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(10);
    curve->setSampleRate(1000.0);
    curve->setOriginalF0(std::vector<float>(150, 220.0f));
    OpenTune::Note neighbor;
    neighbor.startTime = 0.955;
    neighbor.endTime = 1.2;
    neighbor.pitch = neighbor.originalPitch = 220.0f;
    clip->applyPitchCurve(std::move(curve));
    clip->applyNotes({neighbor});

    const auto before = processor.getContentSnapshot(key);
    const std::vector<OpenTune::ContentEditRangeFrames> writes{{0, 96}};
    const auto plan = processor.getContentCommands()->planRegenerate(
        *before, writes, OpenTune::NoteGeneratorParams{}, std::nullopt);
    if (!expect(plan.has_value(), "protected-boundary regenerate plan must produce notes"))
        return false;
    const auto generatedAtBoundary = std::find_if(plan->notes.begin(), plan->notes.end(), [](const auto& note) {
        return note.endTime == 0.955;
    });
    if (!expect(generatedAtBoundary != plan->notes.end()
                    && std::find_if(plan->notes.begin(), plan->notes.end(), [&neighbor](const auto& note) {
                           return note.startTime == neighbor.startTime && note.endTime == neighbor.endTime;
                       }) != plan->notes.end(),
                "DSP plan must clip the generated note to the protected neighbor's exact second"))
        return false;

    const auto edit = processor.getContentCommands()->commitNotesAndSegmentsUndoableInRanges(
        key, plan->notes, plan->segments, plan->writes, plan->noteRanges, "AUTO correction");
    if (edit.snapshot == nullptr)
        return false;
    if (!expect(std::any_of(edit.snapshot->notes.begin(), edit.snapshot->notes.end(), [](const auto& note) {
                       return note.endTime == 0.955;
                   })
                       && std::any_of(edit.snapshot->notes.begin(), edit.snapshot->notes.end(), [&neighbor](const auto& note) {
                              return note.startTime == neighbor.startTime && note.endTime == neighbor.endTime;
                          }),
                  "stored regenerate topology must match the DSP plan at the real-second boundary"))
        return false;

    const auto shortKey = repository->createClip();
    auto* shortClip = repository->findClip(shortKey);
    if (shortClip == nullptr)
        return false;
    auto shortCurve = std::make_shared<OpenTune::PitchCurve>();
    shortCurve->setHopSize(10);
    shortCurve->setSampleRate(1000.0);
    shortCurve->setOriginalF0(std::vector<float>(150, 220.0f));
    OpenTune::Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.204;
    shortNote.pitch = shortNote.originalPitch = 220.0f;
    shortClip->applyPitchCurve(std::move(shortCurve));
    shortClip->applyNotes({shortNote});
    const auto shortSnapshot = processor.getContentSnapshot(shortKey);
    const std::vector<OpenTune::ContentEditRangeFrames> shortWrites{{21, 96}};
    const auto shortPlan = processor.getContentCommands()->planRegenerate(
        *shortSnapshot, shortWrites, OpenTune::NoteGeneratorParams{}, std::nullopt);
    if (!expect(shortPlan.has_value()
                    && std::find_if(shortPlan->notes.begin(), shortPlan->notes.end(), [&shortNote](const auto& note) {
                           return note.startTime == shortNote.startTime && note.endTime == shortNote.endTime;
                       }) != shortPlan->notes.end()
                    && std::none_of(shortPlan->noteRanges.begin(), shortPlan->noteRanges.end(), [&shortNote](const auto& range) {
                           return range.startSeconds <= shortNote.startTime
                               && range.endSeconds >= shortNote.endTime;
                       }),
                "AUTO must preserve a frame-empty unselected note inside a later write range"))
        return false;

    const auto multiKey = repository->createClip();
    auto* multiClip = repository->findClip(multiKey);
    if (multiClip == nullptr)
        return false;
    auto multiCurve = std::make_shared<OpenTune::PitchCurve>();
    multiCurve->setHopSize(10);
    multiCurve->setSampleRate(1000.0);
    multiCurve->setOriginalF0(std::vector<float>(150, 220.0f));
    multiClip->applyPitchCurve(std::move(multiCurve));
    multiClip->applyNotes({neighbor});
    const auto multiSnapshot = processor.getContentSnapshot(multiKey);
    const std::vector<OpenTune::ContentEditRangeFrames> multiWrites{{0, 96}, {100, 140}};
    const auto multiPlan = processor.getContentCommands()->planRegenerate(
        *multiSnapshot, multiWrites, OpenTune::NoteGeneratorParams{}, std::nullopt);
    if (!expect(multiPlan.has_value() && multiPlan->writes.size() == 2
                    && std::any_of(multiPlan->notes.begin(), multiPlan->notes.end(), [](const auto& note) {
                           return note.startTime == 0.0 && note.endTime == 0.96;
                       })
                    && std::none_of(multiPlan->notes.begin(), multiPlan->notes.end(), [](const auto& note) {
                           return note.endTime == 0.955;
                       })
                    && std::none_of(multiPlan->notes.begin(), multiPlan->notes.end(), [&neighbor](const auto& note) {
                           return note.startTime == neighbor.startTime && note.endTime == neighbor.endTime;
                       }),
                "a later successful write must remove the old note before all-window boundary clipping"))
        return false;
    const auto multiEdit = processor.getContentCommands()->commitNotesAndSegmentsUndoableInRanges(
        multiKey, multiPlan->notes, multiPlan->segments, multiPlan->writes,
        multiPlan->noteRanges, "AUTO correction");
    return expect(multiEdit.snapshot != nullptr
                      && std::any_of(multiEdit.snapshot->notes.begin(), multiEdit.snapshot->notes.end(), [](const auto& note) {
                             return note.startTime == 0.0 && note.endTime == 0.96;
                         })
                      && std::none_of(multiEdit.snapshot->notes.begin(), multiEdit.snapshot->notes.end(), [](const auto& note) {
                             return note.endTime == 0.955;
                         })
                      && std::none_of(multiEdit.snapshot->notes.begin(), multiEdit.snapshot->notes.end(), [&neighbor](const auto& note) {
                             return note.startTime == neighbor.startTime && note.endTime == neighbor.endTime;
                         }),
                  "multi-window stored topology must match the complete DSP plan");
}

bool testSnapWithMissingCurveQueuesWriteRange()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return false;
    const auto key = repository->createClip();
    auto* clip = repository->findClip(key);
    if (clip == nullptr)
        return false;

    constexpr int sampleCount = 44100;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(2, sampleCount);
    clip->applyImportedSource({111, {}, 0.0, 1.0}, {audio, 44100.0, 0}, 0);
    clip->applyAudioBuffer(audio, 44100.0);

    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(10);
    curve->setSampleRate(1000.0);
    curve->setOriginalF0(std::vector<float>(100, 220.0f));
    curve->setManualCorrectionRange(20, 25, std::vector<float>(5, 330.0f),
                                    OpenTune::PitchCorrectionSegment::Source::HandDraw);
    OpenTune::Note note;
    note.startTime = 0.2;
    note.endTime = 0.5;
    note.pitch = 440.0f;
    note.originalPitch = 220.0f;
    clip->applyPitchCurve(std::move(curve));
    clip->applyNotes({note});

    auto before = processor.getContentSnapshot(key);
    if (before == nullptr || before->pitchCurve == nullptr)
        return false;
    auto* renderService = processor.getContentRenderService();
    if (renderService == nullptr)
        return false;
    renderService->pauseRenderWorker();
    auto renderCache = renderService->getOrCreateRenderCache(key);
    renderService->publishPlaybackSource(
        key, OpenTune::makePlaybackReadSource(
                 key, before, before->nativeSource, before->audioBuffer, before->audioSampleRate,
                 before->firstCanonicalSample, renderCache, renderService->getTimeStretchCache()));
    renderCache->reconcileFullPlanAndRequest(
        {{0, sampleCount}}, {{0, sampleCount}}, before->contentRevision);
    const auto initialJobs = renderCache->getPendingJobs();
    if (initialJobs.size() != 1)
        return false;
    for (const auto& job : initialJobs)
        if (!renderCache->claimPendingJob(job)
            || renderCache->completeChunkRenderWithAudio(
                   job.startSample, job.endSampleExclusive,
                   std::vector<float>(static_cast<std::size_t>(job.endSampleExclusive - job.startSample), 0.0f),
                   job.targetRevision) != OpenTune::RenderCache::ChunkRenderResult::Published)
            return false;

    before = processor.getContentSnapshot(key);
    const auto snapPlan = processor.getContentCommands()->planAutoSnap(
        *before, std::nullopt,
        OpenTune::ScaleSnapConfig{0, OpenTune::ScaleMode::Major}, OpenTune::NoteGeneratorParams{});
    if (!expect(snapPlan.status == OpenTune::ContentAutoSnapPlan::Status::Commit
                    && snapPlan.correction.writes.size() == 1
                    && snapPlan.correction.writes[0].startFrame == 20
                    && snapPlan.correction.writes[0].endFrameExclusive == 50
                    && snapPlan.correction.noteRanges.empty()
                    && snapPlan.notes[0].pitchOffset == 0.0f,
                "already snapped note with a correction gap must plan a W-only SNAP"))
        return false;

    const auto edit = processor.getContentCommands()->commitNotesAndSegmentsUndoableInRanges(
        key, snapPlan.correction.notes, snapPlan.correction.segments,
        snapPlan.correction.writes, snapPlan.correction.noteRanges, "Pitch snap");
    const auto pending = renderCache->getPendingJobs();
    return expect(edit.snapshot != nullptr && edit.undoAction != nullptr
                      && pending.size() == 1
                      && pending[0].startSample == 0
                      && pending[0].endSampleExclusive == sampleCount
                      && pending[0].targetRevision > initialJobs[0].targetRevision,
                  "W-only SNAP commit must queue its cache chunk at the new content revision");
}

bool testDeleteSubFrameNoteInBatch()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return false;
    const auto key = repository->createClip();
    auto* clip = repository->findClip(key);
    if (clip == nullptr)
        return false;

    constexpr int hopSize = 160;
    constexpr double sampleRate = 16000.0;
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(hopSize);
    curve->setSampleRate(sampleRate);
    curve->setOriginalF0(std::vector<float>(100, 220.0f));
    curve->setManualCorrectionRange(10, 20, std::vector<float>(10, 246.94f),
                                    OpenTune::PitchCorrectionSegment::Source::HandDraw);
    // 帧空音符借帧会清掉的邻帧手绘：批删不得触碰第 20 帧。
    curve->setManualCorrectionRange(20, 21, {350.0f},
                                    OpenTune::PitchCorrectionSegment::Source::HandDraw);
    const OpenTune::F0Timeline timeline(hopSize, sampleRate, 100);
    OpenTune::Note ordinary;
    ordinary.startTime = timeline.timeAtFrame(10);
    ordinary.endTime = timeline.timeAtFrame(20);
    ordinary.pitch = ordinary.originalPitch = 220.0f;
    OpenTune::Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.204;
    shortNote.pitch = shortNote.originalPitch = 220.0f;
    clip->applyOriginalF0(std::move(curve));
    clip->applyNotes({ordinary, shortNote});

    const auto before = processor.getContentSnapshot(key);
    if (before == nullptr || timeline.exclusiveFrameAt(shortNote.startTime) != 21
        || timeline.exclusiveFrameAt(shortNote.endTime) != 21)
        return false;
    const auto deleted = processor.deleteSelectedPianoRollNotes(
        key, {0, 1}, before->notesRevision, "Delete notes");
    if (deleted.status != OpenTune::SelectedNoteDeleteStatus::Applied)
        return false;
    auto after = processor.getContentSnapshot(key);
    if (after == nullptr || !after->notes.empty())
        return expect(false, "batch delete must remove the selected frame-empty note");
    if (!expect(nearF(correctionAtFrame(*after, 20), 350.0f)
                    && correctionAtFrame(*after, 10) < 0.0f
                    && correctionAtFrame(*after, 19) < 0.0f,
                "batch delete must clear the ordinary note frames and keep the neighbor frame"))
        return false;

    auto& history = processor.getUndoManager();
    if (history.undo() == nullptr)
        return false;
    after = processor.getContentSnapshot(key);
    if (after == nullptr || after->notes.size() != 2
        || after->notes[0].startTime != ordinary.startTime
        || after->notes[1].startTime != shortNote.startTime)
        return expect(false, "undo must restore both the ordinary and frame-empty notes");
    if (!expect(nearF(correctionAtFrame(*after, 19), 246.94f)
                    && nearF(correctionAtFrame(*after, 20), 350.0f),
                "undo must restore the ordinary note's stroke and the neighbor frame"))
        return false;
    if (history.redo() == nullptr)
        return false;
    after = processor.getContentSnapshot(key);
    return expect(after != nullptr && after->notes.empty()
                      && nearF(correctionAtFrame(*after, 20), 350.0f),
                  "redo must remove both selected notes and keep the neighbor frame");
}

bool testNoteDraftScopedTransactions()
{
    using Status = OpenTune::OpenTuneAudioProcessor::NoteDraftCommitStatus;
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto& repository = *processor.getStandaloneContentRepository();
    auto& history = processor.getUndoManager();
    const auto key = repository.createClip();
    const auto insertKey = repository.createClip();
    const auto otherKey = repository.createClip();
    const auto noteAt = [](double start, double end, float pitch) {
        OpenTune::Note note;
        note.startTime = start;
        note.endTime = end;
        note.pitch = pitch;
        note.originalPitch = pitch;
        return note;
    };
    const std::vector<OpenTune::Note> original{
        noteAt(0.125, 0.375, 220.0f),
        noteAt(0.625, 0.875, 330.0f),
        noteAt(1.125, 1.375, 440.0f)
    };
    repository.findClip(key)->applyNotes(original);
    repository.findClip(otherKey)->applyNotes({noteAt(2.125, 2.375, 550.0f)});
    const auto initial = processor.getContentSnapshot(key);

    // Scoped modification: one transaction, one undo entry, untouched neighbors.
    auto changed = original;
    changed[1].pitch = 660.0f;
    changed[1].endTime = 0.9375;
    auto result = processor.commitNoteDraft(key, initial->notesRevision, changed, "Change draft");
    if (!expect(result.status == Status::Applied && history.size() == 1
                    && result.contentSnapshot->notes[1].pitch == 660.0f
                    && result.contentSnapshot->notes[1].endTime == 0.9375
                    && result.contentSnapshot->notes.front().startTime == original.front().startTime
                    && result.contentSnapshot->notes.back().endTime == original.back().endTime,
                "draft modification must commit one scoped transaction"))
        return false;

    // A stale revision returns the current content and commits nothing.
    const auto changedSnapshot = result.contentSnapshot;
    auto staleWorking = original;
    staleWorking[0].pitch = 880.0f;
    result = processor.commitNoteDraft(key, initial->notesRevision, staleWorking, "Stale draft");
    if (!expect(result.status == Status::StaleRevision && history.size() == 1
                    && result.contentSnapshot->notesRevision == changedSnapshot->notesRevision
                    && result.contentSnapshot->notes[0].pitch == original[0].pitch
                    && result.contentSnapshot->notes[1].pitch == 660.0f,
                "stale draft must return current content and preserve committed notes"))
        return false;

    // Draft insertion and deletion run on their own two-note content as one
    // transaction each, with reversible history.
    const std::vector<OpenTune::Note> insertOriginal{
        noteAt(0.125, 0.375, 220.0f),
        noteAt(0.625, 0.875, 330.0f)
    };
    repository.findClip(insertKey)->applyNotes(insertOriginal);
    const auto insertInitial = processor.getContentSnapshot(insertKey);
    const int historyBeforeInsert = history.size();
    auto inserted = insertInitial->notes;
    inserted.push_back(noteAt(1.125, 1.375, 440.0f));
    result = processor.commitNoteDraft(insertKey, insertInitial->notesRevision, inserted, "Insert draft note");
    if (!expect(result.status == Status::Applied
                    && result.contentSnapshot->notes.size() == 3
                    && history.size() == historyBeforeInsert + 1
                    && history.cursor() == historyBeforeInsert + 1,
                "draft insertion must commit as one transaction"))
        return false;

    history.undo();
    if (!expect(processor.getContentSnapshot(insertKey)->notes.size() == 2
                    && history.cursor() == historyBeforeInsert,
                "draft insertion undo must remove the inserted note"))
        return false;
    history.redo();
    const auto afterInsert = processor.getContentSnapshot(insertKey);
    if (!expect(afterInsert->notes.size() == 3
                    && afterInsert->notes.back().pitch == 440.0f
                    && history.cursor() == historyBeforeInsert + 1,
                "draft insertion redo must restore the inserted note"))
        return false;

    auto deleted = afterInsert->notes;
    deleted.erase(deleted.begin() + 1);
    result = processor.commitNoteDraft(insertKey, afterInsert->notesRevision, deleted, "Delete draft note");
    if (!expect(result.status == Status::Applied
                    && result.contentSnapshot->notes.size() == 2
                    && result.contentSnapshot->notes[1].pitch == 440.0f
                    && history.size() == historyBeforeInsert + 2
                    && history.cursor() == historyBeforeInsert + 2,
                "draft deletion must commit the remaining notes as one transaction"))
        return false;
    history.undo();
    const auto afterDeleteUndo = processor.getContentSnapshot(insertKey);
    if (!expect(afterDeleteUndo->notes.size() == 3
                    && afterDeleteUndo->notes[1].pitch == 330.0f
                    && history.cursor() == historyBeforeInsert + 1,
                "draft deletion undo must restore the removed note"))
        return false;
    history.redo();
    const auto afterDelete = processor.getContentSnapshot(insertKey);
    if (!expect(afterDelete->notes.size() == 2 && afterDelete->notes[1].pitch == 440.0f,
                "draft deletion redo must retain the remaining notes"))
        return false;

    // A second content key owns an independent transaction; undo stays per key.
    const auto otherBefore = processor.getContentSnapshot(otherKey);
    auto otherWorking = otherBefore->notes;
    otherWorking[0].pitch = 770.0f;
    result = processor.commitNoteDraft(otherKey, otherBefore->notesRevision, otherWorking, "Other content");
    if (!expect(result.status == Status::Applied && history.size() == historyBeforeInsert + 3,
                "second content must have an independent transaction"))
        return false;
    history.undo();
    history.undo();
    if (!expect(processor.getContentSnapshot(otherKey)->notes[0].pitch == 550.0f
                    && processor.getContentSnapshot(insertKey)->notes.size() == 3
                    && processor.getContentSnapshot(insertKey)->notes[1].pitch == 330.0f
                    && processor.getContentSnapshot(key)->notes[1].pitch == 660.0f
                    && history.cursor() == historyBeforeInsert + 1,
                "undo must retain each transaction's original content key"))
        return false;
    const auto undone = processor.getContentSnapshot(insertKey);
    result = processor.commitNoteDraft(insertKey, undone->notesRevision, undone->notes, "Unchanged after undo");
    if (!expect(result.status == Status::NoChange
                    && history.cursor() == historyBeforeInsert + 1
                    && history.size() == historyBeforeInsert + 3,
                "NoChange after undo must preserve the redo branch"))
        return false;
    history.redo();
    history.redo();
    return expect(processor.getContentSnapshot(key)->notes[1].pitch == 660.0f
                      && processor.getContentSnapshot(otherKey)->notes[0].pitch == 770.0f
                      && processor.getContentSnapshot(insertKey)->notes.size() == 2
                      && processor.getContentSnapshot(insertKey)->notes[1].pitch == 440.0f,
                  "redo must restore each original content independently");
}

bool testNoteBasedCorrectionDraftTransaction()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto& repository = *processor.getStandaloneContentRepository();
    auto& history = processor.getUndoManager();
    const auto key = repository.createClip();
    auto* clip = repository.findClip(key);
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(256);
    curve->setSampleRate(44100.0);
    curve->setOriginalF0(std::vector<float>(128, 220.0f));
    clip->applyPitchCurve(std::move(curve));
    clip->applyNotes({[](double start, double end, float pitch) {
        OpenTune::Note note;
        note.startTime = start;
        note.endTime = end;
        note.pitch = pitch;
        note.originalPitch = pitch;
        return note;
    }(0.125, 0.375, 220.0f)});
    const auto baseline = processor.getContentSnapshot(key);
    auto working = baseline->notes;
    working[0].pitchOffset = 3.0f;

    // A newer note edit supersedes the stale correction draft: the newer edit
    // and its history entry survive untouched.
    auto external = baseline->notes;
    external[0].pitch = 330.0f;
    const auto newer = processor.commitNoteDraft(key, baseline->notesRevision, external, "External edit");
    const auto* expectedUndo = history.peekUndo();
    const OpenTune::NoteGeneratorParams params;
    const OpenTune::EditScope scope{
        std::vector<OpenTune::ContentEditRangeFrames>{{0, 128}},
        std::vector<OpenTune::NoteRangeSeconds>{{0.125, 0.375}}};
    const auto stale = processor.commitNoteBasedCorrectionDraft(
        key, baseline->notesRevision, working, scope, params, "Old pitch draft");
    if (!expect(stale.status == OpenTune::OpenTuneAudioProcessor::NoteDraftCommitStatus::StaleRevision
                    && stale.contentSnapshot->notes[0].pitch == 330.0f
                    && stale.contentSnapshot->pitchRevision == newer.contentSnapshot->pitchRevision
                    && history.peekUndo() == expectedUndo && history.size() == 1,
                "a full correction draft must preserve the newer edit and its history"))
        return false;

    history.undo();
    const auto undone = processor.getContentSnapshot(key);
    const auto* expectedRedo = history.peekRedo();
    const auto unchanged = processor.commitNoteBasedCorrectionDraft(
        key, undone->notesRevision, undone->notes, scope, params, "Unchanged pitch draft");
    if (!expect(unchanged.status == OpenTune::OpenTuneAudioProcessor::NoteDraftCommitStatus::NoChange
                    && history.cursor() == 0 && history.peekRedo() == expectedRedo,
                "an unchanged correction draft must preserve redo"))
        return false;

    const auto applied = processor.commitNoteBasedCorrectionDraft(
        key, undone->notesRevision, working, scope, params, "Pitch draft");
    if (!expect(applied.status == OpenTune::OpenTuneAudioProcessor::NoteDraftCommitStatus::Applied && history.size() == 1
                    && applied.contentSnapshot->notes[0].pitchOffset == 3.0f
                    && !applied.contentSnapshot->pitchCurve->getCorrectionSegments().empty(),
                "a current correction draft must commit notes and segments in one action"))
        return false;
    history.undo();
    const auto restored = processor.getContentSnapshot(key);
    if (!expect(restored->notes[0].pitchOffset == 0.0f
                    && restored->pitchCurve->getCorrectionSegments().empty(),
                "correction undo must restore notes and segments together"))
        return false;
    history.redo();
    return expect(processor.getContentSnapshot(key)->notes[0].pitchOffset == 3.0f,
                  "correction redo must restore the committed draft");
}

juce::MouseEvent toolHandlerMouseEvent(juce::Component& surface,
                                      juce::Point<int> position,
                                      juce::Point<int> mouseDownPosition,
                                      juce::Time eventTime,
                                      bool dragged)
{
    return { juce::Desktop::getInstance().getMainMouseSource(), position.toFloat(),
             juce::ModifierKeys::leftButtonModifier, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
             &surface, &surface, eventTime, mouseDownPosition.toFloat(), eventTime, 1, dragged };
}

// 真实鼠标手势事务：按下（帧 7）/两次反向拖动（帧 5、帧 3）/独立释放点（帧 1）
// 经生产 mouseDown/mouseDrag/mouseUp 路径提交；工具漏记任一点即失败。
// 纯曲线提交不触碰音符域：倒序存储的两个音符保持顺序、revision 与拓扑初始化
// 标记在手绘、撤销、重做全程不变。
bool testManualCorrectionTransactionRebuild()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto& repository = *processor.getStandaloneContentRepository();
    auto& history = processor.getUndoManager();
    const auto key = repository.createClip();

    constexpr int hopSize = 256;
    constexpr double sampleRate = 44100.0;
    const std::vector<float> originalF0(9, 100.0f);
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(hopSize);
    curve->setSampleRate(sampleRate);
    curve->setOriginalF0(originalF0);
    curve->setManualCorrectionRange(0, 1, {150.0f}, OpenTune::PitchCorrectionSegment::Source::HandDraw);

    const OpenTune::F0Timeline timeline(hopSize, sampleRate, static_cast<int>(originalF0.size()));
    const double duration = timeline.timeAtFrame(timeline.endFrameExclusive());
    const OpenTune::ContentTimelineProjection projection{0.0, duration, 0.0, duration};
    const auto timeGrid = OpenTune::TimeGridSnapshot::makeIdentity(duration);
    OpenTune::ViewMapper mapper{0.0, sampleRate, 100, 2500, 720, 12.0f, 0.0f, 108.0f};
    constexpr int contentOriginY = 30;
    const auto pointAtFrameAndMidi = [&](int frame, int midi) {
        return juce::Point<int>{mapper.timeToX(timeline.timeAtFrame(frame)),
                                contentOriginY + static_cast<int>(mapper.midiToY(static_cast<float>(midi)))};
    };
    const auto pitchAt = [&](juce::Point<int> point) {
        return mapper.yToFreq(static_cast<float>(point.y - contentOriginY));
    };

    const auto mouseDownPosition = pointAtFrameAndMidi(7, 60);
    // 倒序存储：第一个音符起点更晚；拓扑初始化标记保持未提交状态。
    OpenTune::Note laterNote;
    laterNote.startTime = 0.03;
    laterNote.endTime = duration;
    laterNote.pitch = pitchAt(mouseDownPosition);
    laterNote.originalPitch = laterNote.pitch;
    OpenTune::Note earlierNote;
    earlierNote.startTime = 0.0;
    earlierNote.endTime = 0.03;
    earlierNote.pitch = 220.0f;
    earlierNote.originalPitch = 220.0f;
    const std::vector<OpenTune::Note> notes{laterNote, earlierNote};
    auto* clip = repository.findClip(key);
    clip->applyPitchCurve(std::move(curve));
    clip->applyNotes(notes, false);

    OpenTune::InteractionState state;
    double dirtyStartTime = -1.0;
    double dirtyEndTime = -1.0;
    OpenTune::PianoRollToolHandler::Context context;
    context.getState = [&]() -> OpenTune::InteractionState& { return state; };
    context.clearNoteDraft = [&]() { state.noteDraft.clear(); };
    context.getViewMapper = [&]() { return mapper; };
    context.contentOriginY = contentOriginY;
    context.getCommittedNotes = [&]() -> const std::vector<OpenTune::Note>& { return notes; };
    context.getDisplayNotes = [&]() -> const std::vector<OpenTune::Note>& { return notes; };
    context.getPianoKeyWidth = []() { return 100; };
    context.getContentProjection = [&]() { return projection; };
    context.getActiveContentTimeGrid = [&]() { return timeGrid; };
    context.getEditableContentSnapshot = [&]() { return processor.getContentSnapshot(key); };
    context.getOriginalF0 = [&]() { return originalF0; };
    context.getF0Timeline = [&]() { return timeline; };
    context.getAudioEditingScheme = []() { return OpenTune::AudioEditingScheme::Scheme::NotesPrimary; };
    context.getDirtyStartTime = [&]() { return dirtyStartTime; };
    context.setDirtyStartTime = [&](double time) { dirtyStartTime = time; };
    context.getDirtyEndTime = [&]() { return dirtyEndTime; };
    context.setDirtyEndTime = [&](double time) { dirtyEndTime = time; };
    context.getHandDrawPreviewBounds = []() { return juce::Rectangle<int>{}; };
    context.getDragThreshold = []() { return 2; };
    context.grabKeyboardFocus = []() {};
    context.notifyPitchCurveEdited = [](int, int) {};
    context.editManualCorrection = [&](std::vector<OpenTune::ManualCorrectionOp> ops,
                                       juce::String description) {
        return processor.applyManualCorrection(key, std::move(ops), std::move(description));
    };

    OpenTune::PianoRollToolHandler handler(std::move(context));
    handler.setTool(OpenTune::ToolId::HandDraw);
    juce::Component surface;
    surface.setSize(2500, 720);
    const auto eventTime = juce::Time::getCurrentTime();
    const auto firstDrag = pointAtFrameAndMidi(5, 64);
    const auto secondDrag = pointAtFrameAndMidi(3, 67);
    const auto release = pointAtFrameAndMidi(1, 72);

    const auto notesUnchanged = [&](const char* message) {
        const auto snapshot = processor.getContentSnapshot(key);
        return expect(snapshot->notes.size() == 2
                          && snapshot->notes[0].startTime == 0.03
                          && snapshot->notes[1].startTime == 0.0
                          && !snapshot->noteTopologyInitialized,
                      message);
    };

    handler.mouseDown(toolHandlerMouseEvent(surface, mouseDownPosition, mouseDownPosition, eventTime, false));
    if (!expect(state.handDrawPendingDrag && !state.emptySpaceIntent.active,
                "HandDraw must begin on the existing note"))
        return false;
    handler.mouseDrag(toolHandlerMouseEvent(surface, firstDrag, mouseDownPosition, eventTime, true));
    handler.mouseDrag(toolHandlerMouseEvent(surface, secondDrag, mouseDownPosition, eventTime, true));
    const auto& preview = state.drawing.handDrawBuffer;
    if (!expect(state.drawing.isDrawingF0
                    && nearF(preview[static_cast<std::size_t>(7)], pitchAt(mouseDownPosition))
                    && nearF(preview[static_cast<std::size_t>(5)], pitchAt(firstDrag))
                    && nearF(preview[static_cast<std::size_t>(3)], pitchAt(secondDrag)),
                "HandDraw preview must contain the note press point and reverse drag samples"))
        return false;

    handler.mouseUp(toolHandlerMouseEvent(surface, release, mouseDownPosition, eventTime, true));
    auto snapshot = processor.getContentSnapshot(key);
    if (!expect(history.size() == 1
                    && nearF(correctionAtFrame(*snapshot, 7), pitchAt(mouseDownPosition))
                    && nearF(correctionAtFrame(*snapshot, 5), pitchAt(firstDrag))
                    && nearF(correctionAtFrame(*snapshot, 3), pitchAt(secondDrag))
                    && nearF(correctionAtFrame(*snapshot, 1), pitchAt(release))
                    && nearF(correctionAtFrame(*snapshot, 0), 150.0f),
                "HandDraw commit must include the note press, drag, distinct release samples, and the outside sample"))
        return false;
    if (!expect(snapshot->notesRevision == 1 && notesUnchanged("HandDraw commit must not touch the note domain"),
                "HandDraw commit must not touch the note domain"))
        return false;

    history.undo();
    snapshot = processor.getContentSnapshot(key);
    if (!expect(correctionAtFrame(*snapshot, 1) < 0.0f && correctionAtFrame(*snapshot, 7) < 0.0f
                    && nearF(correctionAtFrame(*snapshot, 0), 150.0f),
                "HandDraw undo must restore its actual sample range and preserve the outside sample"))
        return false;
    if (!expect(snapshot->notesRevision == 1 && notesUnchanged("HandDraw undo must not touch the note domain"),
                "HandDraw undo must not touch the note domain"))
        return false;

    history.redo();
    snapshot = processor.getContentSnapshot(key);
    if (!expect(nearF(correctionAtFrame(*snapshot, 1), pitchAt(release))
                    && nearF(correctionAtFrame(*snapshot, 7), pitchAt(mouseDownPosition)),
                "HandDraw redo must restore the press and release samples"))
        return false;
    return expect(snapshot->notesRevision == 1 && notesUnchanged("HandDraw redo must not touch the note domain"),
                  "HandDraw redo must not touch the note domain");
}

// 首提与撤销/重做走同一条重接路径：写区边界切分跨区手工段后，首次提交必须
// 依规划期 joinAt 重接，手工笔画保持单段。
bool testPlanNoteCorrectionKeepsManualSegmentWhole()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return false;
    const auto key = repository->createClip();
    auto* clip = repository->findClip(key);
    if (clip == nullptr)
        return false;

    constexpr int hopSize = 256;
    constexpr double sampleRate = 44100.0;
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(hopSize);
    curve->setSampleRate(sampleRate);
    curve->setOriginalF0(std::vector<float>(128, 220.0f));
    const std::vector<float> anchorSamples(8, 660.0f);
    curve->setManualCorrectionRange(116, 124, anchorSamples,
                                    OpenTune::PitchCorrectionSegment::Source::LineAnchor);
    clip->applyPitchCurve(std::move(curve));
    OpenTune::Note note;
    note.startTime = 0.0;
    note.endTime = static_cast<double>(hopSize) * 128.0 / sampleRate;
    note.pitch = note.originalPitch = 220.0f;
    clip->applyNotes({note});

    const auto snapshot = processor.getContentSnapshot(key);
    OpenTune::EditScope scope;
    scope.writes.push_back({120, 128});
    scope.noteRanges.push_back({note.startTime, note.endTime});
    const auto plan = processor.getContentCommands()->planNoteCorrection(
        *snapshot, snapshot->notes, scope, OpenTune::NoteGeneratorParams{});
    if (!expect(plan.has_value() && plan->joinAt.size() == 1 && plan->joinAt.front() == 120
                    && plan->writes.size() == 1,
                "note correction plan must record the write boundary that crosses the manual segment"))
        return false;

    const auto beforeAnchor = std::find_if(
        snapshot->pitchCurve->getCorrectionSegments().begin(),
        snapshot->pitchCurve->getCorrectionSegments().end(),
        [](const auto& segment) {
            return segment.source == OpenTune::PitchCorrectionSegment::Source::LineAnchor;
        });
    if (!expect(beforeAnchor != snapshot->pitchCurve->getCorrectionSegments().end()
                    && beforeAnchor->startFrame == 116 && beforeAnchor->endFrame == 124,
                "fixture must contain the whole line anchor segment"))
        return false;

    const auto edit = processor.getContentCommands()->commitNotesAndSegmentsUndoableInRanges(
        key, plan->notes, plan->segments, plan->writes, plan->noteRanges, "Note recalc", plan->joinAt);
    if (!expect(edit.snapshot != nullptr && edit.undoAction != nullptr,
                "first commit with a crossed manual segment must apply"))
        return false;

    const auto countAnchors = [](const OpenTune::EditableContentSnapshot& snap) {
        std::vector<const OpenTune::PitchCorrectionSegment*> anchors;
        for (const auto& segment : snap.pitchCurve->getCorrectionSegments())
            if (segment.source == OpenTune::PitchCorrectionSegment::Source::LineAnchor)
                anchors.push_back(&segment);
        return anchors;
    };
    const auto sameAnchor = [&](const OpenTune::PitchCorrectionSegment* anchor) {
        return anchor->startFrame == 116 && anchor->endFrame == 124
            && anchor->f0Data == beforeAnchor->f0Data
            && anchor->baseF0Data == beforeAnchor->baseF0Data
            && anchor->parameterSnapshot.retuneSpeed == beforeAnchor->parameterSnapshot.retuneSpeed
            && anchor->parameterSnapshot.vibratoDepth == beforeAnchor->parameterSnapshot.vibratoDepth
            && anchor->parameterSnapshot.vibratoRate == beforeAnchor->parameterSnapshot.vibratoRate
            && anchor->parameterSnapshot.pitchDriftScale == beforeAnchor->parameterSnapshot.pitchDriftScale;
    };
    const auto committedAnchors = countAnchors(*edit.snapshot);
    if (!expect(committedAnchors.size() == 1 && sameAnchor(committedAnchors.front()),
                "first commit must keep the crossed manual stroke as one whole segment"))
        return false;

    auto& history = processor.getUndoManager();
    if (!expect(history.undo() != nullptr, "anchor undo must apply"))
        return false;
    const auto undoneAnchors = countAnchors(*processor.getContentSnapshot(key));
    if (!expect(undoneAnchors.size() == 1 && sameAnchor(undoneAnchors.front()),
                "undo must rejoin the manual stroke as one whole segment"))
        return false;
    if (!expect(history.redo() != nullptr, "anchor redo must apply"))
        return false;
    const auto redoneAnchors = countAnchors(*processor.getContentSnapshot(key));
    return expect(redoneAnchors.size() == 1 && sameAnchor(redoneAnchors.front()),
                  "redo must keep the manual stroke as one whole segment");
}

// SNAP 显式参数覆盖音符存储值：修正段 parameterSnapshot、音符域与轻量 DSP
// 轨道取同一组有效参数；参数变化本身纳入重算判定。
bool testSnapExplicitParamsReachSegments()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return false;
    const auto key = repository->createClip();
    auto* clip = repository->findClip(key);
    if (clip == nullptr)
        return false;

    constexpr int hopSize = 256;
    constexpr double sampleRate = 44100.0;
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(hopSize);
    curve->setSampleRate(sampleRate);
    curve->setOriginalF0(std::vector<float>(128, 220.0f));
    clip->applyPitchCurve(std::move(curve));
    OpenTune::Note note;
    note.startTime = 0.125;
    note.endTime = 0.375;
    note.pitch = note.originalPitch = 220.0f;
    note.retuneSpeed = 0.8f;
    clip->applyNotes({note});

    const auto snapshot = processor.getContentSnapshot(key);
    OpenTune::NoteGeneratorParams params;
    params.retuneSpeed = 1.0f;
    const auto plan = processor.getContentCommands()->planAutoSnap(
        *snapshot, std::vector<std::size_t>{0}, OpenTune::ScaleSnapConfig{}, params);
    if (!expect(plan.status == OpenTune::ContentAutoSnapPlan::Status::Commit
                    && plan.notes.size() == 1 && plan.notes[0].retuneSpeed == 1.0f
                    && plan.correction.writes.size() == 1
                    && plan.correction.noteRanges.size() == 1
                    && plan.correction.noteRanges[0].startSeconds == 0.125
                    && plan.correction.noteRanges[0].endSeconds == 0.375,
                "an explicit snap param change must plan a commit that reaches the note domain"))
        return false;
    for (const auto& segment : plan.correction.segments)
        if (segment.source == OpenTune::PitchCorrectionSegment::Source::NoteBased)
            if (!expect(segment.parameterSnapshot.retuneSpeed == 1.0f,
                        "planned segments must carry the requested retune speed"))
                return false;

    const auto edit = processor.getContentCommands()->commitNotesAndSegmentsUndoableInRanges(
        key, plan.correction.notes, plan.correction.segments,
        plan.correction.writes, plan.correction.noteRanges, "Pitch snap", plan.correction.joinAt);
    if (!expect(edit.snapshot != nullptr && edit.undoAction != nullptr,
                "explicit-param snap must commit"))
        return false;
    const auto committed = processor.getContentSnapshot(key);
    if (!expect(committed->notes.size() == 1 && committed->notes[0].retuneSpeed == 1.0f,
                "committed notes must store the requested retune speed"))
        return false;
    for (const auto& segment : committed->pitchCurve->getCorrectionSegments())
        if (segment.source == OpenTune::PitchCorrectionSegment::Source::NoteBased)
            if (!expect(segment.parameterSnapshot.retuneSpeed == 1.0f,
                        "committed segments must carry the requested retune speed"))
                return false;

    // 轻量 DSP 与修正段一致：提交后的音符域下逐帧轨道在音符体内全部锁定。
    const OpenTune::F0Timeline timeline(hopSize, sampleRate, 128);
    const int noteStart = timeline.exclusiveFrameAt(committed->notes[0].startTime);
    const int noteEnd = timeline.exclusiveFrameAt(committed->notes[0].endTime);
    const auto track = OpenTune::buildSnapModeTrack(
        committed->notes, static_cast<double>(hopSize) / sampleRate, 0, 128);
    for (int frame = noteStart; frame < noteEnd; ++frame)
        if (!expect(track[static_cast<std::size_t>(frame)],
                    "the lightweight DSP track must lock every frame of the 100% note"))
            return false;
    return true;
}

// 无帧体短音删除走 notes-only 拓扑提交：邻帧共享帧内的手绘来源不受影响。
bool testShortNoteDeleteKeepsNeighborFrames()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return false;
    const auto key = repository->createClip();
    auto* clip = repository->findClip(key);
    if (clip == nullptr)
        return false;

    constexpr int hopSize = 441;
    constexpr double sampleRate = 44100.0;
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(hopSize);
    curve->setSampleRate(sampleRate);
    curve->setOriginalF0(std::vector<float>(100, 220.0f));
    curve->setManualCorrectionRange(20, 21, {350.0f},
                                    OpenTune::PitchCorrectionSegment::Source::HandDraw);
    clip->applyPitchCurve(std::move(curve));
    OpenTune::Note neighbor;
    neighbor.startTime = 0.1;
    neighbor.endTime = 0.201;
    neighbor.pitch = neighbor.originalPitch = 220.0f;
    OpenTune::Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.204;
    shortNote.pitch = shortNote.originalPitch = 220.0f;
    clip->applyNotes({neighbor, shortNote});

    const OpenTune::F0Timeline timeline(hopSize, sampleRate, 100);
    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && timeline.exclusiveFrameAt(shortNote.startTime) == 21
                    && timeline.exclusiveFrameAt(shortNote.endTime) == 21,
                "the short note must have no exclusive frame body"))
        return false;

    const auto deleted = processor.deleteSelectedPianoRollNotes(
        key, {1}, before->notesRevision, "Delete short note");
    if (!expect(deleted.status == OpenTune::SelectedNoteDeleteStatus::Applied
                    && !deleted.pitchCurveEdited,
                "deleting a frame-empty note must commit as a topology patch"))
        return false;
    const auto after = processor.getContentSnapshot(key);
    if (!expect(after != nullptr && after->notes.size() == 1
                    && nearF(correctionAtFrame(*after, 20), 350.0f),
                "the short note delete must leave the shared frame's hand-drawn source in place"))
        return false;

    auto& history = processor.getUndoManager();
    if (!expect(history.undo() != nullptr && history.redo() != nullptr,
                "short note delete undo/redo must apply"))
        return false;
    const auto redone = processor.getContentSnapshot(key);
    return expect(redone != nullptr && redone->notes.size() == 1
                      && nearF(correctionAtFrame(*redone, 20), 350.0f),
                  "short note delete redo must keep the shared frame's hand-drawn source");
}

// 重生成窗口内部的无帧体保留音按绝对秒处理：规划器产出与提交拓扑一致，
// 所有者归一化不改变音符表。
bool testRegenerateKeepsInteriorShortNote()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return false;
    const auto key = repository->createClip();
    auto* clip = repository->findClip(key);
    if (clip == nullptr)
        return false;

    constexpr int hopSize = 441;
    constexpr double sampleRate = 44100.0;
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setHopSize(hopSize);
    curve->setSampleRate(sampleRate);
    curve->setOriginalF0(std::vector<float>(100, 220.0f));
    clip->applyPitchCurve(std::move(curve));
    OpenTune::Note outside;
    outside.startTime = 0.6;
    outside.endTime = 0.8;
    outside.pitch = outside.originalPitch = 220.0f;
    OpenTune::Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.204;
    shortNote.pitch = shortNote.originalPitch = 220.0f;
    clip->applyNotes({outside, shortNote});

    const auto snapshot = processor.getContentSnapshot(key);
    const auto plan = processor.getContentCommands()->planRegenerate(
        *snapshot, std::vector<OpenTune::ContentEditRangeFrames>{{10, 50}},
        OpenTune::NoteGeneratorParams{}, std::nullopt);
    if (!expect(plan.has_value() && !plan->writes.empty(),
                "window regeneration must plan writes"))
        return false;

    const bool shortNoteKept = std::any_of(plan->notes.begin(), plan->notes.end(),
                                           [](const auto& note) {
                                               return note.startTime == 0.201 && note.endTime == 0.204;
                                           });
    if (!expect(shortNoteKept, "the interior frame-empty note must survive regeneration"))
        return false;
    for (std::size_t i = 0; i < plan->notes.size(); ++i)
        for (std::size_t j = i + 1; j < plan->notes.size(); ++j)
            if (!expect(plan->notes[i].startTime >= plan->notes[j].endTime
                            || plan->notes[j].startTime >= plan->notes[i].endTime,
                        "the planned note table must be free of overlaps"))
                return false;

    const auto edit = processor.getContentCommands()->commitNotesAndSegmentsUndoableInRanges(
        key, plan->notes, plan->segments, plan->writes, plan->noteRanges, "Regenerate", plan->joinAt);
    if (!expect(edit.snapshot != nullptr && edit.undoAction != nullptr,
                "window regeneration must commit"))
        return false;
    const auto committed = processor.getContentSnapshot(key);
    if (!expect(committed->notes.size() == plan->notes.size(),
                "the commit must store exactly the planned notes"))
        return false;
    for (std::size_t i = 0; i < plan->notes.size(); ++i)
        if (!expect(committed->notes[i].startTime == plan->notes[i].startTime
                        && committed->notes[i].endTime == plan->notes[i].endTime,
                    "the owner normalization must not alter the planned topology"))
            return false;
    const bool shortNoteCommitted = std::any_of(committed->notes.begin(), committed->notes.end(),
                                                [](const auto& note) {
                                                    return note.startTime == 0.201 && note.endTime == 0.204;
                                                });
    return expect(shortNoteCommitted, "the committed content must retain the interior short note");
}

#if defined(OPENTUNE_ENABLE_CONTROL_API)
bool testControlAutoTunePreservesUnrequestedCorrectionGap()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return false;

    const auto key = repository->createClip();
    auto* content = repository->findClip(key);
    if (content == nullptr)
        return false;

    constexpr int sampleCount = 1058304;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(2, sampleCount);
    for (int channel = 0; channel < audio->getNumChannels(); ++channel)
    {
        auto* samples = audio->getWritePointer(channel);
        for (int sample = 0; sample < sampleCount; ++sample)
            samples[sample] = (sample & 1) == 0 ? 0.012f : -0.012f;
        std::fill_n(samples + 348390, 8820, 0.0f);
        std::fill_n(samples + 701190, 8820, 0.0f);
    }
    content->applyImportedSource(
        {111, {}, 0.0, static_cast<double>(sampleCount) / OpenTune::RenderCache::kSampleRate},
        {audio, OpenTune::RenderCache::kSampleRate, 0}, 0);
    content->applyAudioBuffer(audio, OpenTune::RenderCache::kSampleRate);
    content->applySilentGaps(OpenTune::SilentGapDetector::detectAllGapsAdaptive(*audio));
    if (!expect(content->content().analysis.silentGaps.size() == 2,
                "multi-range AUTO fixture must detect its two split gaps"))
        return false;

    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setSampleRate(16000.0);
    curve->setHopSize(160);
    curve->setOriginalF0(std::vector<float>(2400, 220.0f));
    curve->setManualCorrectionRange(
        1000, 1010, std::vector<float>(10, 330.0f), OpenTune::PitchCorrectionSegment::Source::HandDraw);
    content->applyOriginalF0(std::move(curve));

    const auto makeNote = [](double start, double end, float pitch) {
        OpenTune::Note note;
        note.startTime = start;
        note.endTime = end;
        note.pitch = pitch;
        note.originalPitch = pitch;
        return note;
    };
    content->applyNotes({makeNote(0.02, 0.18, 330.0f), makeNote(10.0, 10.1, 220.0f),
                         makeNote(20.02, 20.18, 330.0f)});

    const auto correctionAt = [](const std::vector<OpenTune::PitchCorrectionSegment>& segments,
                                 int frame) {
        for (const auto& segment : segments)
            if (frame >= segment.startFrame && frame < segment.endFrame)
                return segment.f0Data[static_cast<std::size_t>(frame - segment.startFrame)];
        return -1.0f;
    };
    const auto hasNoteInRange = [](const std::vector<OpenTune::Note>& notes, double start, double end) {
        return std::any_of(notes.begin(), notes.end(), [start, end](const OpenTune::Note& note) {
            return note.endTime > start && note.startTime < end;
        });
    };
    const auto hasOriginalSelectedPitch = [](const std::vector<OpenTune::Note>& notes) {
        return std::any_of(notes.begin(), notes.end(), [](const OpenTune::Note& note) {
            return std::abs(note.pitch - 330.0f) <= 0.001f;
        });
    };
    auto before = processor.getContentSnapshot(key);
    if (before == nullptr || before->pitchCurve == nullptr
        || std::abs(correctionAt(before->pitchCurve->getCorrectionSegments(), 1005) - 330.0f) > 0.001f)
        return false;

    auto* renderService = processor.getContentRenderService();
    if (renderService == nullptr)
        return false;
    renderService->pauseRenderWorker();
    auto renderCache = renderService->getOrCreateRenderCache(key);
    renderService->publishPlaybackSource(
        key, OpenTune::makePlaybackReadSource(
                 key, before, before->nativeSource, before->audioBuffer, before->audioSampleRate,
                 before->firstCanonicalSample, renderCache, renderService->getTimeStretchCache()));

    const auto plannedChunks = OpenTune::RenderChunkPlanner::selectChunksIntersectingRange(
        sampleCount, before->silentGaps, {}, 0, sampleCount,
        OpenTune::RenderChunkPlanner::kRenderHopSize);
    std::vector<OpenTune::RenderCache::PlannedChunk> fullPlan;
    fullPlan.reserve(plannedChunks.size());
    for (const auto& range : plannedChunks)
        fullPlan.push_back({range.startSample, range.endSampleExclusive});
    renderCache->reconcileFullPlanAndRequest(fullPlan, {{0, sampleCount}}, before->contentRevision);

    auto initialJobs = renderCache->getPendingJobs();
    if (!expect(initialJobs.size() == 3
                    && initialJobs.front().startSample == 0
                    && initialJobs.back().endSampleExclusive == sampleCount
                    && initialJobs[0].endSampleExclusive == initialJobs[1].startSample
                    && initialJobs[1].endSampleExclusive == initialJobs[2].startSample,
                "multi-range AUTO fixture must plan three contiguous cache chunks"))
        return false;
    for (const auto& job : initialJobs)
        if (!renderCache->claimPendingJob(job)
            || renderCache->completeChunkRenderWithAudio(
                   job.startSample, job.endSampleExclusive,
                   std::vector<float>(static_cast<std::size_t>(job.endSampleExclusive - job.startSample), 0.0f),
                   job.targetRevision) != OpenTune::RenderCache::ChunkRenderResult::Published)
            return expect(false, "multi-range AUTO fixture must settle its initial cache chunks");
    if (!expect(renderCache->isCanonicalSettled(), "multi-range AUTO fixture cache must start settled"))
        return false;

    if (!expect(renderCache->getPendingJobs().empty(), "initial render jobs must be settled before hand draw"))
        return false;
    OpenTune::ManualCorrectionOp handDraw;
    handDraw.startFrame = 1200;
    handDraw.endFrameExclusive = 1201;
    handDraw.f0Data = {330.0f};
    if (processor.applyManualCorrection(key, {handDraw}, "Hand draw").status
        != OpenTune::ManualCorrectionEditStatus::Applied)
        return false;
    const auto handDrawJobs = renderCache->getPendingJobs();
    if (!expect(handDrawJobs.size() == 1
                    && handDrawJobs[0].startSample == initialJobs[1].startSample
                    && handDrawJobs[0].endSampleExclusive == initialJobs[1].endSampleExclusive,
                "hand-draw W with empty N must invalidate only its middle chunk"))
        return false;
    for (const auto& job : handDrawJobs)
        if (!renderCache->claimPendingJob(job)
            || renderCache->completeChunkRenderWithAudio(
                   job.startSample, job.endSampleExclusive,
                   std::vector<float>(static_cast<std::size_t>(job.endSampleExclusive - job.startSample), 0.0f),
                   job.targetRevision) != OpenTune::RenderCache::ChunkRenderResult::Published)
            return false;
    processor.getUndoManager().clear();
    before = processor.getContentSnapshot(key);
    if (before == nullptr)
        return false;

    const auto pendingAtRequestedEdges = [&renderCache, &initialJobs](
        const std::vector<OpenTune::RenderCache::PendingJob>& pending,
        uint64_t firstPreviousRevision, uint64_t lastPreviousRevision) {
        const auto stats = renderCache->getChunkStats();
        return pending.size() == 2
            && pending[0].startSample == initialJobs[0].startSample
            && pending[0].endSampleExclusive == initialJobs[0].endSampleExclusive
            && pending[1].startSample == initialJobs[2].startSample
            && pending[1].endSampleExclusive == initialJobs[2].endSampleExclusive
            && pending[0].targetRevision > firstPreviousRevision
            && pending[1].targetRevision > lastPreviousRevision
            && stats.pending == 2 && stats.idle == 1 && stats.running == 0
            && stats.total() == static_cast<int>(initialJobs.size());
    };
    const auto completePendingJobs = [&renderCache]() {
        const auto jobs = renderCache->getPendingJobs();
        for (const auto& job : jobs)
            if (!renderCache->claimPendingJob(job)
                || renderCache->completeChunkRenderWithAudio(
                       job.startSample, job.endSampleExclusive,
                       std::vector<float>(static_cast<std::size_t>(job.endSampleExclusive - job.startSample), 0.0f),
                       job.targetRevision) != OpenTune::RenderCache::ChunkRenderResult::Published)
                return false;
        return renderCache->getPendingJobs().empty();
    };

    ArrangementUndoBridge bridge(processor);
    OpenTune::ControlInstanceFacts facts;
    facts.instanceId = "0123456789abcdef0123456789abcdef";
    auto history = std::make_shared<OpenTune::ControlHistory>();
    OpenTune::ControlOpContext context(processor, &bridge, facts, nullptr, {}, history);
    const auto contentId = OpenTune::controlContentId(context, key);
    const auto revision = OpenTune::controlContentVersions(context, contentId, *before).revision();

    auto params = OpenTune::JsonValue::object();
    params.appendMember("contentId", OpenTune::JsonValue::string(contentId));
    params.appendMember("mode", OpenTune::JsonValue::string("regenerate"));
    params.appendMember("expectedRevision", OpenTune::JsonValue::string(revision));
    auto tuneKey = OpenTune::JsonValue::object();
    tuneKey.appendMember("root", OpenTune::JsonValue::integer(0));
    tuneKey.appendMember("scale", OpenTune::JsonValue::string("major"));
    params.appendMember("key", std::move(tuneKey));
    auto ranges = OpenTune::JsonValue::array();
    const auto appendRange = [&ranges](const char* startText, double start,
                                       const char* endText, double end) {
        auto range = OpenTune::JsonValue::object();
        range.appendMember("startContentSec", OpenTune::JsonValue::number(startText, start));
        range.appendMember("endContentSec", OpenTune::JsonValue::number(endText, end));
        ranges.append(std::move(range));
    };
    appendRange("20", 20.0, "20.2", 20.2);
    appendRange("0", 0.0, "0.2", 0.2);
    params.appendMember("ranges", std::move(ranges));

    OpenTune::ControlMethodTable methods;
    OpenTune::registerContentTuneOps(methods);
    OpenTune::JsonValue response;
    if (!runControlMethod(methods, "content.autoTune", context, params, response)
        || processor.getUndoManager().size() != 1)
        return false;

    const auto commitJobs = renderCache->getPendingJobs();
    if (!expect(pendingAtRequestedEdges(commitJobs, initialJobs[0].targetRevision,
                                                        initialJobs[2].targetRevision),
                "multi-range AUTO commit must enqueue fresh edge jobs at a newer revision"))
        return false;
    const auto after = processor.getContentSnapshot(key);
    if (!expect(after != nullptr && after->pitchCurve != nullptr
                    && hasNoteInRange(after->notes, 0.0, 0.2)
                    && hasNoteInRange(after->notes, 20.0, 20.2)
                    && !hasOriginalSelectedPitch(after->notes)
                    && std::abs(correctionAt(after->pitchCurve->getCorrectionSegments(), 1005) - 330.0f)
                           <= 0.001f,
                "multi-range AUTO must edit selected notes and preserve the gap correction"))
        return false;

    auto& editHistory = processor.getUndoManager();
    if (!completePendingJobs() || !renderCache->isCanonicalSettled()
        || !expect(editHistory.undo() != nullptr, "multi-range AUTO must be undoable"))
        return false;
    const auto undoJobs = renderCache->getPendingJobs();
    if (!expect(pendingAtRequestedEdges(undoJobs, commitJobs[0].targetRevision,
                                                        commitJobs[1].targetRevision),
                "multi-range AUTO undo must enqueue fresh edge jobs at a newer revision"))
        return false;
    const auto undone = processor.getContentSnapshot(key);
    if (!expect(undone != nullptr && undone->pitchCurve != nullptr && undone->notes.size() == 3
                    && hasNoteInRange(undone->notes, 0.0, 0.2)
                    && hasNoteInRange(undone->notes, 20.0, 20.2)
                    && hasOriginalSelectedPitch(undone->notes)
                    && std::abs(correctionAt(undone->pitchCurve->getCorrectionSegments(), 1005) - 330.0f)
                           <= 0.001f,
                "multi-range AUTO undo must restore requested notes and preserve the gap correction"))
        return false;

    if (!completePendingJobs() || !renderCache->isCanonicalSettled()
        || !expect(editHistory.redo() != nullptr, "multi-range AUTO must be redoable"))
        return false;
    const auto redoJobs = renderCache->getPendingJobs();
    if (!expect(pendingAtRequestedEdges(redoJobs, undoJobs[0].targetRevision,
                                                        undoJobs[1].targetRevision),
                "multi-range AUTO redo must enqueue fresh edge jobs at a newer revision"))
        return false;
    const auto redone = processor.getContentSnapshot(key);
    return expect(redone != nullptr && redone->pitchCurve != nullptr
                      && hasNoteInRange(redone->notes, 0.0, 0.2)
                      && hasNoteInRange(redone->notes, 20.0, 20.2)
                      && !hasOriginalSelectedPitch(redone->notes)
                      && std::abs(correctionAt(redone->pitchCurve->getCorrectionSegments(), 1005) - 330.0f)
                             <= 0.001f,
                  "multi-range AUTO redo must restore requested edits and preserve the gap correction");
}

bool runTrackSet(const OpenTune::ControlMethod& method, OpenTune::ControlOpContext& context,
                 const char* field, const char* value, OpenTune::JsonValue& response)
{
    const std::string requestText = std::string("{\"tracks\":[{\"trackId\":0,\"") + field + "\":" + value + "}]}";
    const auto request = OpenTune::parseJson(requestText);
    if (!request.ok)
        return false;

    std::shared_ptr<const void> parsed;
    std::string why;
    if (!method.parse(request.value, parsed, why))
        return false;
    const auto result = method.run(context, parsed.get());
    if (!result.ok())
        return false;
    response = result.value();
    return true;
}

const OpenTune::JsonValue* clampedWarningData(const OpenTune::JsonValue& response)
{
    const auto* warnings = response.find("warnings");
    if (warnings == nullptr || !warnings->isArray() || warnings->size() != 1)
        return nullptr;
    const auto& warning = warnings->at(0);
    const auto* code = warning.find("code");
    return code != nullptr && code->isString() && code->text() == "CLAMPED" ? warning.find("data") : nullptr;
}

bool hasNoWarnings(const OpenTune::JsonValue& response)
{
    const auto* warnings = response.find("warnings");
    return warnings != nullptr && warnings->isArray() && warnings->size() == 0;
}

bool hasLinearClamp(const OpenTune::JsonValue& response, double requested, double applied)
{
    const auto* data = clampedWarningData(response);
    if (data == nullptr)
        return false;
    const auto* field = data->find("field");
    const auto* request = data->find("requested");
    const auto* actual = data->find("applied");
    return field != nullptr && field->isString() && field->text() == "volumeLinear"
        && request != nullptr && request->isNumber() && request->asDouble() == requested
        && actual != nullptr && actual->isNumber() && actual->asDouble() == applied;
}

bool testTrackSetVolumeWarnings()
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    OpenTune::OpenTuneAudioProcessor processor;
    auto* arrangement = processor.getStandaloneArrangement();
    if (arrangement == nullptr)
        return false;
    TrackMixBridge bridge(*arrangement);
    OpenTune::ControlInstanceFacts facts;
    facts.instanceId = "0123456789abcdef0123456789abcdef";
    OpenTune::ControlOpContext context(processor, &bridge, facts);
    OpenTune::ControlMethodTable methods;
    OpenTune::registerTrackOps(methods);
    const auto* method = methods.find("track.set");
    if (method == nullptr)
        return false;

    OpenTune::JsonValue response;
    if (!runTrackSet(*method, context, "volumeLinear", "4", response)
        || !hasNoWarnings(response) || !bridge.lastVolume() || *bridge.lastVolume() != 4.0)
        return false;

    if (!runTrackSet(*method, context, "volumeLinear", "4.0000001", response)
        || !hasLinearClamp(response, 4.0, 4.0) || !bridge.lastVolume() || *bridge.lastVolume() != 4.0000001)
        return false;

    const double inRangeRoundedToFour = std::nextafter(4.0, 0.0);
    if (!runTrackSet(*method, context, "volumeLinear", "3.9999999999999996", response)
        || !hasNoWarnings(response) || !bridge.lastVolume() || *bridge.lastVolume() != inRangeRoundedToFour
        || arrangement->getTrackVolume(0) != 4.0f)
        return false;

    if (!runTrackSet(*method, context, "volumeLinear", "5", response)
        || !hasLinearClamp(response, 5.0, 4.0))
        return false;

    if (!runTrackSet(*method, context, "volumeDb", "20", response))
        return false;
    const auto* dbData = clampedWarningData(response);
    if (dbData == nullptr)
        return false;
    const auto* dbField = dbData->find("field");
    const auto* dbRequested = dbData->find("requested");
    const auto* dbApplied = dbData->find("applied");
    if (dbField == nullptr || !dbField->isString() || dbField->text() != "volumeDb"
        || dbRequested == nullptr || !dbRequested->isNumber() || dbRequested->asDouble() != 20.0
        || dbApplied == nullptr || !dbApplied->isNumber()
        || std::abs(dbApplied->asDouble() - 20.0 * std::log10(4.0)) > 1.0e-6)
        return false;

    const double largestFinite = std::numeric_limits<double>::max();
    return runTrackSet(*method, context, "volumeLinear", "1.7976931348623157e308", response)
        && hasLinearClamp(response, 9.0e15, 4.0)
        && bridge.lastVolume() && *bridge.lastVolume() == largestFinite
        && arrangement->getTrackVolume(0) == 4.0f;
}
#endif

} // namespace

int main()
{
    bool passed = testAppliedMovePublishesOnce()
        && testRejectedMoveIsAtomic()
        && testUnchangedMoveDoesNotPublish()
        && testTrackVolumeUsesSharedBounds()
        && testPlaybackBorrowRetainsOldViewAndCollectsLatest()
        && testSelectionSnapshotFollowsTrackIdentityAfterDelete()
        && testTrackDeletionReconcilesPlacementHistory()
        && testDeletedMoveSourceClipsGainHistory()
        && testMoveHistorySurvivesSweepAcrossUndoRedoCursor()
        && testDeleteRevivalRetainsPriorGainHistory()
        && testSplitMergeHistorySurvivesBothReplayDirections()
        && testDeleteSubFrameNoteInBatch()
        && testSnapWithMissingCurveQueuesWriteRange()
        && testSelectedParameterSubmitPreservesCorrectionEdges()
        && testProtectedNeighborUsesRealSecondBoundary()
        && testNoteDraftScopedTransactions()
        && testNoteBasedCorrectionDraftTransaction()
        && testManualCorrectionTransactionRebuild()
        && testPlanNoteCorrectionKeepsManualSegmentWhole()
        && testSnapExplicitParamsReachSegments()
        && testShortNoteDeleteKeepsNeighborFrames()
        && testRegenerateKeepsInteriorShortNote();
#if defined(OPENTUNE_ENABLE_CONTROL_API)
    passed = passed && expect(testTrackSetVolumeWarnings(), "Control track volume regression failed");
    passed = passed && expect(testControlDeleteUndoSurvivesSweep(), "Control delete/undo regression failed");
    passed = passed && expect(testNotesOnlyMenuAndControlParity(), "Regenerate Notes menu and Control parity failed");
    passed = passed && expect(testControlAutoTunePreservesUnrequestedCorrectionGap(),
                              "Control multi-range AUTO correction regression failed");
#endif
    if (!passed)
        std::cerr << "StandaloneArrangementMoveTests failed\n";
    return passed ? 0 : 1;
}
