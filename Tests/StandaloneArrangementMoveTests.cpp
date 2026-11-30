#include "../Source/StandaloneArrangement.h"
#include "../Source/PluginProcessor.h"
#include "../Source/Utils/PlacementActions.h"
#include "../Source/Utils/UndoManager.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <memory>
#include <vector>

#include <juce_gui_basics/juce_gui_basics.h>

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

    const auto result = OpenTune::performPlacementEdit(processor, {*plan});
    if (result.undoEntryId == 0 || result.innerNames.size() != 1)
        return expect(false, failureMessage);
    return true;
}

bool commitMoveBatch(OpenTune::OpenTuneAudioProcessor& processor,
                     const std::vector<OpenTune::MultiMovePlacementAction::Entry>& entries,
                     OpenTune::PlacementKey primaryAfter, const char* failureMessage)
{
    if (OpenTune::performPlacementMove(processor, entries, primaryAfter).undoEntryId == 0)
        return expect(false, failureMessage);
    return true;
}

bool commitDeleteBatch(OpenTune::OpenTuneAudioProcessor& processor,
                       const std::vector<OpenTune::PlacementKey>& placements,
                       const char* failureMessage)
{
    std::vector<OpenTune::DeleteOutcome> outcomes;
    const auto result = OpenTune::performPlacementDelete(processor, placements, outcomes);
    if (result.undoEntryId == 0 || outcomes.size() != placements.size())
        return expect(false, failureMessage);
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

// 显轨在产品命令内部：移动到隐藏轨时可见轨数增长到目标轨 + 1，返回值列出新显示的轨号。
bool testMoveRevealsTheTargetTrack()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    auto* arrangement = processor.getStandaloneArrangement();
    if (!expect(arrangement != nullptr, "reveal fixture arrangement unavailable"))
        return false;
    arrangement->setVisibleTrackCount(2);

    StandaloneArrangement::Placement placement;
    if (!expect(insertTestPlacement(processor, 0, 1.0, placement),
                "reveal fixture could not insert a clip"))
        return false;

    const auto move = OpenTune::performPlacementMove(
        processor, {{0, 4, placement.placementId, placement.timelineStartSeconds, placement.timelineStartSeconds}},
        {4, placement.placementId});
    if (!expect(move.undoEntryId != 0, "moving a clip to a hidden track must be applied"))
        return false;
    if (!expect(arrangement->getVisibleTrackCount() == 5,
                "a move must show the target track and every track before it"))
        return false;
    if (!expect(move.revealedTracks == std::vector<int>{2, 3, 4},
                "a move must report the tracks it showed"))
        return false;

    // 目标轨已经显示：什么也不揭示。
    const auto again = OpenTune::performPlacementMove(
        processor, {{4, 1, placement.placementId, placement.timelineStartSeconds, placement.timelineStartSeconds}},
        {1, placement.placementId});
    if (!expect(again.undoEntryId != 0, "moving a clip to a shown track must be applied"))
        return false;
    return expect(again.revealedTracks.empty(), "a move within the shown tracks must reveal nothing");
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
    OpenTune::SplitOutcome splitOutcome;
    if (!expect(OpenTune::performPlacementSplit(processor, 0, original.placementId,
                                                OpenTune::planPlacementSplit(original, *snapshot, 2.0),
                                                splitOutcome).undoEntryId != 0,
                "could not split the original placement"))
        return false;

    StandaloneArrangement::Placement leading, trailing;
    if (!expect(arrangement->getPlacementById(0, splitOutcome.leadingPlacementId, leading)
                    && arrangement->getPlacementById(0, splitOutcome.trailingPlacementId, trailing),
                "split must create both child placements"))
        return false;
    OpenTune::MergeOutcome mergeOutcome;
    if (!expect(OpenTune::performPlacementMerge(processor, OpenTune::planPlacementMerge(
                    0, leading, *processor.getContentSnapshot(leading.contentKey),
                    0, trailing, *processor.getContentSnapshot(trailing.contentKey)),
                                                mergeOutcome).undoEntryId != 0,
                "could not merge the split placements"))
        return false;
    const auto mergedId = mergeOutcome.mergedPlacementId;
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

} // namespace

int main()
{
    bool passed = testAppliedMovePublishesOnce()
        && testRejectedMoveIsAtomic()
        && testUnchangedMoveDoesNotPublish()
        && testMoveRevealsTheTargetTrack()
        && testTrackVolumeUsesSharedBounds()
        && testPlaybackBorrowRetainsOldViewAndCollectsLatest()
        && testSelectionSnapshotFollowsTrackIdentityAfterDelete()
        && testTrackDeletionReconcilesPlacementHistory()
        && testDeletedMoveSourceClipsGainHistory()
        && testMoveHistorySurvivesSweepAcrossUndoRedoCursor()
        && testDeleteRevivalRetainsPriorGainHistory()
        && testSplitMergeHistorySurvivesBothReplayDirections();
    if (!passed)
        std::cerr << "StandaloneArrangementMoveTests failed\n";
    return passed ? 0 : 1;
}
