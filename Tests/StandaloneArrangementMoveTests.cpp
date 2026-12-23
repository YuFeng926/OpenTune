#include "../Source/StandaloneArrangement.h"
#include "../Source/Standalone/StandaloneMediaOperations.h"
#include "../Source/Standalone/UI/ImportErrorMessage.h"
#include "../Source/PluginProcessor.h"
#include "../Source/DSP/ReferenceFeatures.h"
#include "../Source/Utils/PlacementActions.h"
#include "../Source/Utils/ProjectPersistence.h"
#include "../Source/Utils/ProjectSession.h"
#include "../Source/Utils/UndoManager.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <memory>
#include <vector>

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "TestAssert.h"
#include "ProcessorFixture.h"

namespace OpenTune {
struct PluginProcessorARALifecycleTestAccess {
    static F0ExtractionService& extraction(OpenTuneAudioProcessor& processor)
    {
        return *processor.f0ExtractionService_;
    }
};
} // namespace OpenTune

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
    return OpenTune::TestSupport::nearlyEqual(lhs, rhs, 1.0e-9);
}

bool expect(bool condition, const char* message)
{
    if (!condition)
        std::cerr << message << '\n';
    return condition;
}

using OpenTune::TestSupport::ProcessorFixture;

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
    ProcessorFixture fixture(4);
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

// 增益/淡入淡出/静音/独奏/音量只发布混音快照，复用同一几何；播放在这些编辑后逐值不变。
bool testMixChangesReusePlaybackGeometry()
{
    ProcessorFixture fixture(2);
    auto& processor = fixture.processor;
    auto* arrangement = processor.getStandaloneArrangement();
    if (!expect(arrangement != nullptr, "mix snapshot fixture arrangement unavailable"))
        return false;

    juce::AudioBuffer<float> source(1, 44100);
    juce::FloatVectorOperations::fill(source.getWritePointer(0), 0.2f, source.getNumSamples());
    OpenTune::OpenTuneAudioProcessor::PreparedImport prepared;
    if (!expect(OpenTune::OpenTuneAudioProcessor::prepareImport(std::move(source), 44100.0, "mix.wav", {}, prepared),
                "mix snapshot fixture prepareImport failed"))
        return false;
    const auto imported = processor.commitPreparedImportAsPlacement(std::move(prepared), {0, 0.0}, false);
    if (!expect(imported.isValid(), "mix snapshot fixture commit failed"))
        return false;
    processor.refreshStandalonePlaybackSnapshot();

    const auto initial = arrangement->loadPlaybackSnapshot();
    if (!expect(initial && initial->geometry && initial->geometry->tracks[0].size() == 1
                    && initial->tracks[0].placements.size() == 1
                    && initial->geometry->tracks[0][0].hasPlayableView(),
                "mix snapshot fixture must publish one playable geometry placement"))
        return false;
    const auto* geometryBefore = initial->geometry.get();
    const auto initialEpoch = initial->epoch;

    bool ok = true;
    ok = check(arrangement->setPlacementGain(0, imported.placementId, 0.5f), "placement gain change") && ok;
    {
        const auto snapshot = arrangement->loadPlaybackSnapshot();
        ok = check(snapshot->epoch == initialEpoch + 1 && snapshot->geometry.get() == geometryBefore
                       && snapshot->tracks[0].placements[0].gain == 0.5f,
                   "gain change publishes mix only and reuses geometry") && ok;
    }
    ok = check(arrangement->setPlacementFade(0, imported.placementId, 0.01, 0.02), "placement fade change") && ok;
    {
        const auto snapshot = arrangement->loadPlaybackSnapshot();
        ok = check(snapshot->epoch == initialEpoch + 2 && snapshot->geometry.get() == geometryBefore
                       && near(snapshot->tracks[0].placements[0].fadeInDuration, 0.01)
                       && near(snapshot->tracks[0].placements[0].fadeOutDuration, 0.02),
                   "fade change publishes mix only and reuses geometry") && ok;
    }
    ok = check(arrangement->setTrackVolume(0, 0.5f), "track volume change") && ok;
    {
        const auto snapshot = arrangement->loadPlaybackSnapshot();
        ok = check(snapshot->epoch == initialEpoch + 3 && snapshot->geometry.get() == geometryBefore
                       && snapshot->tracks[0].volume == 0.5f,
                   "track volume publishes mix only and reuses geometry") && ok;
    }
    ok = check(arrangement->setTrackMuted(0, true), "track mute change") && ok;
    {
        const auto snapshot = arrangement->loadPlaybackSnapshot();
        ok = check(snapshot->epoch == initialEpoch + 4 && snapshot->geometry.get() == geometryBefore
                       && snapshot->tracks[0].isMuted,
                   "mute publishes mix only and reuses geometry") && ok;
    }
    ok = check(arrangement->setTrackSolo(0, true) && arrangement->setTrackSolo(0, false)
                   && arrangement->setTrackMuted(0, false),
               "restore unmuted unsoloed mix") && ok;

    // 播放结果逐值不变：恒定源 0.2 × 轨道音量 0.5 × 放置增益 0.5 = 0.05。
    processor.setPosition(0.0);
    processor.play();
    juce::AudioBuffer<float> audio(2, 512);
    juce::MidiBuffer midi;
    for (int block = 0; block < 20; ++block) {
        audio.clear();
        processor.processBlock(audio, midi);
    }
    ok = check(std::abs(audio.getSample(0, 511) - 0.05f) < 1e-6f,
               "mix-only edits keep playback output equal") && ok;

    // 几何变化（移动）才重建几何快照。
    ok = check(arrangement->applyPlacementMoves({{0, 0, imported.placementId, 0.5}})
                   == StandaloneArrangement::PlacementMoveResult::Applied,
               "move placement") && ok;
    {
        const auto snapshot = arrangement->loadPlaybackSnapshot();
        ok = check(snapshot->geometry.get() != geometryBefore && snapshot->geometry->tracks[0].size() == 1
                       && near(snapshot->geometry->tracks[0][0].timelineStartSeconds, 0.5),
                   "position change rebuilds geometry") && ok;
    }
    return ok;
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
    ProcessorFixture fixture(4);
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
    ProcessorFixture fixture(4);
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
    ProcessorFixture fixture(4);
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
    ProcessorFixture fixture(4);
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
    ProcessorFixture fixture(4);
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
    // 规划确定 F0 帧边界（2.0 s = 1.0 s 偏移 → 帧 100），执行直接使用该边界。
    const auto splitPlan = OpenTune::planPlacementSplit(original, *snapshot, 2.0);
    if (!expect(splitPlan.issue == OpenTune::PlacementSplitIssue::None
                    && splitPlan.frameBoundary == 100
                    && near(splitPlan.timelineSeconds, 2.0),
                "split plan must carry the F0 frame boundary"))
        return false;
    OpenTune::SplitOutcome splitOutcome;
    if (!expect(OpenTune::performPlacementSplit(processor, 0, original.placementId,
                                                splitPlan, splitOutcome).undoEntryId != 0,
                "could not split the original placement"))
        return false;

    StandaloneArrangement::Placement leading, trailing;
    if (!expect(arrangement->getPlacementById(0, splitOutcome.leadingPlacementId, leading)
                    && arrangement->getPlacementById(0, splitOutcome.trailingPlacementId, trailing),
                "split must create both child placements"))
        return false;
    const auto leadingSnapshot = processor.getContentSnapshot(leading.contentKey);
    const auto trailingSnapshot = processor.getContentSnapshot(trailing.contentKey);
    const auto splitPlayback = arrangement->loadPlaybackSnapshot();
    if (!expect(leadingSnapshot && trailingSnapshot
                    && near(leading.timelineStartSeconds, 1.0) && near(leading.durationSeconds, 1.0)
                    && near(leading.clipInSeconds, 0.0) && near(leading.fadeOutDuration, 0.0)
                    && near(trailing.timelineStartSeconds, 2.0) && near(trailing.durationSeconds, 1.0)
                    && near(trailing.clipInSeconds, 0.0) && near(trailing.fadeInDuration, 0.0)
                    && near(leadingSnapshot->sourceWindow.sourceStartSeconds, 0.0)
                    && near(leadingSnapshot->sourceWindow.sourceEndSeconds, 1.0)
                    && near(trailingSnapshot->sourceWindow.sourceStartSeconds, 1.0)
                    && near(trailingSnapshot->sourceWindow.sourceEndSeconds, 2.0)
                    && leadingSnapshot->audioBuffer != nullptr
                    && leadingSnapshot->audioBuffer->getNumSamples() == 44100
                    && trailingSnapshot->audioBuffer != nullptr
                    && trailingSnapshot->audioBuffer->getNumSamples() == 44100
                    && leadingSnapshot->firstCanonicalSample == 0
                    && trailingSnapshot->firstCanonicalSample == 44100
                    && leadingSnapshot->timeGrid != nullptr && leadingSnapshot->timeGrid->isIdentity()
                    && trailingSnapshot->timeGrid != nullptr && trailingSnapshot->timeGrid->isIdentity()
                    && near(leadingSnapshot->timeGrid->totalDurationSeconds(), 1.0)
                    && near(trailingSnapshot->timeGrid->totalDurationSeconds(), 1.0)
                    && leadingSnapshot->pitchCurve != nullptr && trailingSnapshot->pitchCurve != nullptr
                    && leadingSnapshot->pitchCurve->getOriginalF0().size() == 100
                    && trailingSnapshot->pitchCurve->getOriginalF0().size() == 100
                    && near(leadingSnapshot->pitchCurve->getOriginSeconds(), 0.0)
                    && near(trailingSnapshot->pitchCurve->getOriginSeconds(), 0.0)
                    && splitPlayback && splitPlayback->geometry
                    && splitPlayback->geometry->tracks[0].size() == 2
                    && near(splitPlayback->geometry->tracks[0][0].timelineStartSeconds, 1.0)
                    && near(splitPlayback->geometry->tracks[0][0].durationSeconds, 1.0)
                    && near(splitPlayback->geometry->tracks[0][1].timelineStartSeconds, 2.0)
                    && near(splitPlayback->geometry->tracks[0][1].durationSeconds, 1.0)
                    && splitPlayback->geometry->tracks[0][0].hasPlayableView()
                    && splitPlayback->geometry->tracks[0][1].hasPlayableView(),
                "split children must carry exact boundary, position and content snapshots"))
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

// ── 写区/秒区语义（W/N）测试 ────────────────────────────────────────────────

OpenTune::Note makeCurveNote(const OpenTune::F0Timeline& timeline, int startFrame,
                             int endFrameExclusive, float pitch)
{
    OpenTune::Note note;
    note.startTime = timeline.timeAtFrame(startFrame);
    note.endTime = timeline.timeAtFrame(endFrameExclusive);
    note.pitch = pitch;
    note.originalPitch = pitch;
    return note;
}

OpenTune::ContentKey createCurveClip(OpenTune::OpenTuneAudioProcessor& processor,
                                     int hopSize, double sampleRate, int frameCount,
                                     const std::vector<float>& originalF0,
                                     std::vector<OpenTune::Note> notes,
                                     std::vector<OpenTune::PitchCorrectionSegment> segments,
                                     bool noteTopologyInitialized)
{
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return {};
    const auto contentKey = repository->createClip();
    auto* content = repository->findClip(contentKey);
    if (content == nullptr)
        return {};

    OpenTune::ContentState state;
    state.sampleRate = sampleRate;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, frameCount * hopSize);
    audio->clear();
    state.audioBuffer = std::move(audio);
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->setSampleRate(sampleRate);
    curve->setHopSize(hopSize);
    curve->setOriginalF0(originalF0);
    curve->replaceCorrectionSegments(std::move(segments));
    state.analysis.originalF0State = OpenTune::OriginalF0State::Ready;
    state.analysis.pitchCurve = std::move(curve);
    state.notes = std::move(notes);
    state.noteTopologyInitialized = noteTopologyInitialized;
    content->initializeContent(std::move(state));
    return contentKey;
}

// 逐帧读取修正曲线值（无修正的帧记为 -1）。
std::vector<float> correctionValues(const OpenTune::PitchCurveSnapshot& curve,
                                    int startFrame, int endFrameExclusive)
{
    std::vector<float> values(static_cast<std::size_t>(endFrameExclusive - startFrame), -1.0f);
    curve.forEachCorrectionF0Span(startFrame, endFrameExclusive,
                                  [&values, startFrame](int frame, const float* data, int count) {
                                      if (data == nullptr)
                                          return;
                                      for (int i = 0; i < count; ++i)
                                          values[static_cast<std::size_t>(frame - startFrame + i)] = data[i];
                                  });
    return values;
}

// 音符自身颤音参数必须进入 NoteBased 重算：段 f0Data 出现起伏，
// 段参数快照镜像主导音符的存储值（而非全局默认）。
bool testNoteCorrectionUsesStoredVibratoParameters()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 200);
    auto note = makeCurveNote(timeline, 60, 140, 220.0f);
    note.vibratoDepth = 50.0f;
    note.vibratoRate = 6.0f;
    const auto key = createCurveClip(processor, 10, 1000.0, 200, std::vector<float>(200, 220.0f),
                                     {note}, {}, true);
    if (!expect(key.isValid(), "vibrato fixture could not be created"))
        return false;
    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr && before->notes.size() == 1,
                "vibrato fixture has no curve snapshot"))
        return false;

    const auto body = OpenTune::ContentEditCommands::noteFrameRanges(
        *before->pitchCurve, before->notes, {0});
    if (!expect(body.size() == 1, "vibrato fixture note body must be one range"))
        return false;
    const std::vector<OpenTune::NoteRangeSeconds> noteRanges{
        {before->notes[0].startTime, before->notes[0].endTime}};

    auto peakToPeak = [](const OpenTune::ContentCorrectionRangesPlan& plan) {
        float max = -1.0e30f;
        float min = 1.0e30f;
        for (const auto& segment : plan.segments) {
            if (segment.source != OpenTune::PitchCorrectionSegment::Source::NoteBased)
                continue;
            for (const float value : segment.f0Data) {
                if (value <= 0.0f)
                    continue;
                max = std::max(max, value);
                min = std::min(min, value);
            }
        }
        return max > 0.0f && min > 0.0f ? max - min : 0.0f;
    };

    const auto correction = OpenTune::ContentEditCommands::planNoteCorrectionInRanges(
        *before, before->notes, *before->noteIndex, body, noteRanges, 0.15f);
    if (!expect(correction.has_value() && !correction->segments.empty(),
                "NoteBased correction must produce segments"))
        return false;
    const float vibratoSpread = peakToPeak(*correction);
    if (!expect(vibratoSpread > 0.0f, "note vibrato must enter the recomputed curve"))
        return false;
    const auto snapshotIt = std::find_if(
        correction->segments.begin(), correction->segments.end(),
        [](const OpenTune::PitchCorrectionSegment& segment) {
            return segment.source == OpenTune::PitchCorrectionSegment::Source::NoteBased;
        });
    if (!expect(snapshotIt != correction->segments.end()
                    && snapshotIt->parameterSnapshot.vibratoDepth == 50.0f,
                "segment snapshot must mirror the dominant note's stored vibrato"))
        return false;

    auto flatNotes = before->notes;
    flatNotes[0].vibratoDepth = 0.0f;
    const OpenTune::NoteIndex flatNotesIndex = OpenTune::NoteIndex::build(flatNotes);
    const auto flatCorrection = OpenTune::ContentEditCommands::planNoteCorrectionInRanges(
        *before, flatNotes, flatNotesIndex, body, noteRanges, 0.15f);
    const float flatSpread = flatCorrection ? peakToPeak(*flatCorrection) : -1.0f;
    return expect(flatSpread >= 0.0f && flatSpread < 0.1f * vibratoSpread,
                  "zero stored vibrato must leave the recomputed curve nearly flat");
}

// 段快照按帧归属跟随音符：按音符切分后每片只属于一个音符，相邻音符的参数
// 不得进入别的写区的提交段。
bool testSegmentSnapshotsFollowOwningNote()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 200);
    auto noteA = makeCurveNote(timeline, 20, 24, 220.0f);
    noteA.vibratoDepth = 0.0f;
    auto noteB = makeCurveNote(timeline, 24, 100, 220.0f);
    noteB.vibratoDepth = 70.0f;
    noteB.vibratoRate = 6.0f;
    const auto key = createCurveClip(processor, 10, 1000.0, 200, std::vector<float>(200, 220.0f),
                                     {noteA, noteB}, {}, true);
    if (!expect(key.isValid(), "owner-note fixture could not be created"))
        return false;
    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr
                    && before->notes.size() == 2,
                "owner-note fixture has no curve snapshot"))
        return false;

    auto spreadOf = [](const OpenTune::PitchCorrectionSegment& segment) {
        float max = -1.0e30f;
        float min = 1.0e30f;
        for (const float value : segment.f0Data) {
            if (value <= 0.0f)
                continue;
            max = std::max(max, value);
            min = std::min(min, value);
        }
        return max > 0.0f && min > 0.0f ? max - min : 0.0f;
    };

    // ① 只请求 A 的帧体 [20,24)：提交段快照 depth 必须是 A 的 0，数据平直。
    const auto bodiesA = OpenTune::ContentEditCommands::noteFrameRanges(
        *before->pitchCurve, before->notes, {0});
    if (!expect(bodiesA.size() == 1 && bodiesA[0].startFrame == 20
                    && bodiesA[0].endFrameExclusive == 24,
                "fixture A frame body must be [20,24)"))
        return false;
    const std::vector<OpenTune::NoteRangeSeconds> noteRanges{
        {noteA.startTime, noteA.endTime}, {noteB.startTime, noteB.endTime}};
    const auto onlyA = OpenTune::ContentEditCommands::planNoteCorrectionInRanges(
        *before, before->notes, *before->noteIndex, bodiesA, noteRanges, 0.15f);
    if (!expect(onlyA.has_value() && onlyA->segments.size() == 1,
                "A-only correction must produce one committed segment"))
        return false;
    const auto& segmentA = onlyA->segments.front();
    if (!expect(segmentA.startFrame == 20 && segmentA.endFrame == 24
                    && segmentA.parameterSnapshot.vibratoDepth == 0.0f,
                "A-only committed segment must be [20,24) with A's depth 0"))
        return false;
    if (!expect(spreadOf(segmentA) == 0.0f,
                "A-only recomputed segment must be flat with A's zero vibrato"))
        return false;

    // ② 两个不相邻写区 [20,23)、[24,27)：A 写区段的快照是 A 的 0，B 写区段的
    //    快照是 B 的 70（不是两段都 70）。
    const std::vector<OpenTune::F0FrameRange> bothWrites{{20, 23}, {24, 27}};
    const auto split = OpenTune::ContentEditCommands::planNoteCorrectionInRanges(
        *before, before->notes, *before->noteIndex, bothWrites, noteRanges, 0.15f);
    if (!expect(split.has_value() && split->segments.size() == 2,
                "two disjoint writes must commit two segments"))
        return false;
    const OpenTune::PitchCorrectionSegment* pieceA = nullptr;
    const OpenTune::PitchCorrectionSegment* pieceB = nullptr;
    for (const auto& segment : split->segments) {
        if (segment.startFrame == 20 && segment.endFrame == 23)
            pieceA = &segment;
        if (segment.startFrame == 24 && segment.endFrame == 27)
            pieceB = &segment;
    }
    if (!expect(pieceA != nullptr && pieceA->parameterSnapshot.vibratoDepth == 0.0f,
                "segment inside A's write must carry A's depth 0"))
        return false;
    if (!expect(pieceB != nullptr && pieceB->parameterSnapshot.vibratoDepth == 70.0f,
                "segment inside B's write must carry B's depth 70"))
        return false;
    if (!expect(split->curve->getCorrectionSegments().size() == 2,
                "published curve must keep exactly the two committed segments"))
        return false;
    return true;
}

bool testDisjointWritesPreserveContextFrames()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 200);
    auto noteA = makeCurveNote(timeline, 100, 120, 220.0f);
    auto noteB = makeCurveNote(timeline, 120, 160, 250.0f);
    OpenTune::PitchCorrectionSegment segmentA(
        100, 120, std::vector<float>(20, 300.0f), OpenTune::PitchCorrectionSegment::Source::NoteBased);
    OpenTune::PitchCorrectionSegment segmentB(
        120, 160, std::vector<float>(40, 400.0f), OpenTune::PitchCorrectionSegment::Source::NoteBased);
    const auto key = createCurveClip(processor, 10, 1000.0, 200, std::vector<float>(200, 220.0f),
                                     {noteA, noteB}, {segmentA, segmentB}, true);
    if (!expect(key.isValid(), "disjoint fixture could not be created"))
        return false;

    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr,
                "disjoint fixture has no curve snapshot"))
        return false;
    const auto beforeB = correctionValues(*before->pitchCurve, 120, 160);

    auto notes = before->notes;
    notes[0].retuneSpeed = 0.9f;
    const OpenTune::NoteIndex notesIndex = OpenTune::NoteIndex::build(notes);
    const auto bodies = OpenTune::ContentEditCommands::noteFrameRanges(*before->pitchCurve, notes, {0});
    const std::vector<OpenTune::NoteRangeSeconds> noteRanges{
        {notes[0].startTime, notes[0].endTime}};
    const auto correction = OpenTune::ContentEditCommands::planNoteCorrectionInRanges(
        *before, notes, notesIndex, bodies, noteRanges,
        OpenTune::PitchControlConfig::kDefaultRetuneSpeedNormalized);
    if (!expect(correction.has_value() && correction->writes.size() == 1
                    && correction->writes.front().startFrame == 100
                    && correction->writes.front().endFrameExclusive == 120,
                "edit of note A must write only note A's frames"))
        return false;
    for (const auto& segment : correction->segments)
        if (!expect(segment.startFrame >= 100 && segment.endFrame <= 120,
                    "write region must not reach note B's frames"))
            return false;

    const auto committed = processor.commitContentNotesAndSegmentsInRanges(
        key, notes, correction->segments,
        {OpenTune::F0FrameRange{correction->writes.front().startFrame,
                                          correction->writes.front().endFrameExclusive}},
        correction->noteRanges);
    if (!expect(committed != nullptr && committed->pitchCurve != nullptr,
                "edit of note A must commit"))
        return false;
    if (!expect(committed->notes.size() == 2 && committed->notes[0].retuneSpeed == 0.9f,
                "edit of note A must store the edited note"))
        return false;
    // 邻近写区（note B 的自动曲线帧）逐值不变。
    const auto afterB = correctionValues(*committed->pitchCurve, 120, 160);
    return expect(afterB == beforeB, "note B's frames must stay value identical");
}

bool testProtectedNeighborUsesRealSecondBoundary()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 240);
    // 邻居旧音符 [0.955, 1.2)：帧体起点 96 正好压在写区末端上。
    auto neighbor = makeCurveNote(timeline, 96, 120, 220.0f);
    neighbor.startTime = 0.955;
    const auto key = createCurveClip(processor, 10, 1000.0, 240, std::vector<float>(240, 220.0f),
                                     {neighbor}, {}, true);
    if (!expect(key.isValid(), "neighbor fixture could not be created"))
        return false;

    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr,
                "neighbor fixture has no curve snapshot"))
        return false;

    const auto plan = OpenTune::ContentEditCommands::planAutoTuneRanges(
        *before, {{0, 96}}, OpenTune::NoteGeneratorParams{}, std::nullopt);
    if (!expect(plan.has_value(), "regenerate over [0,96) must produce notes"))
        return false;
    if (!expect(plan->writes.size() == 1 && plan->writes.front().endFrameExclusive == 96,
                "regenerate must not widen the write region"))
        return false;
    if (!expect(!plan->noteRanges.empty(), "regenerate must report its note second ranges"))
        return false;

    const auto committed = processor.commitContentNotesAndSegmentsInRanges(
        key, plan->notes, plan->segments,
        {OpenTune::F0FrameRange{plan->writes.front().startFrame,
                                          plan->writes.front().endFrameExclusive}},
        plan->noteRanges);
    if (!expect(committed != nullptr && committed->pitchCurve != nullptr,
                "regenerate must commit"))
        return false;

    // 邻居音符整条保留。
    const auto kept = std::find_if(committed->notes.begin(), committed->notes.end(),
                                   [](const OpenTune::Note& note) {
                                       return note.startTime == 0.955 && note.endTime == 1.2;
                                   });
    if (!expect(kept != committed->notes.end(), "neighbor note must survive regenerate"))
        return false;

    // 生成音只在写区内：末端被裁到真实秒界 0.955。
    double generatedEnd = 0.0;
    std::size_t generatedCount = 0;
    for (const auto& note : committed->notes) {
        if (note.startTime == 0.955 && note.endTime == 1.2)
            continue;
        ++generatedCount;
        generatedEnd = std::max(generatedEnd, note.endTime);
        if (!expect(note.endTime <= 0.955, "generated note must end at or before 0.955 s"))
            return false;
    }
    return expect(generatedCount > 0 && generatedEnd == 0.955,
                  "generated note must be trimmed to the neighbor's second boundary");
}

bool testRegenerateKeepsInteriorShortNote()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 100);
    OpenTune::Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.204;
    shortNote.pitch = 330.0f;
    shortNote.originalPitch = 330.0f;
    const auto key = createCurveClip(processor, 10, 1000.0, 100, std::vector<float>(100, 220.0f),
                                     {shortNote}, {}, true);
    if (!expect(key.isValid(), "short-note fixture could not be created"))
        return false;

    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr,
                "short-note fixture has no curve snapshot"))
        return false;

    const auto plan = OpenTune::ContentEditCommands::planAutoTuneRanges(
        *before, {{10, 50}}, OpenTune::NoteGeneratorParams{}, std::nullopt);
    if (!expect(plan.has_value(), "regenerate over [10,50) must produce notes"))
        return false;
    // N 与短音秒区严格不相交（半开区间）：帧空短音不进 N，不会被替换。
    for (const auto& range : plan->noteRanges)
        if (!expect(range.endSeconds <= 0.201 || range.startSeconds >= 0.204,
                    "note second range must be strictly disjoint from the short note"))
            return false;

    const auto committed = processor.commitContentNotesAndSegmentsInRanges(
        key, plan->notes, plan->segments,
        {OpenTune::F0FrameRange{plan->writes.front().startFrame,
                                          plan->writes.front().endFrameExclusive}},
        plan->noteRanges);
    if (!expect(committed != nullptr, "regenerate must commit"))
        return false;
    const auto kept = std::find_if(committed->notes.begin(), committed->notes.end(),
                                   [](const OpenTune::Note& note) {
                                       return note.startTime == 0.201 && note.endTime == 0.204;
                                   });
    if (!expect(kept != committed->notes.end(),
                "frame-empty short note inside the write region must survive regenerate"))
        return false;
    // 原位且逐字段不变（含存储参数与包络增益），数量与规划一致：不丢、不重复。
    const auto& original = before->notes.front();
    const bool sameFields = kept->pitch == original.pitch
        && kept->originalPitch == original.originalPitch
        && kept->pitchOffset == original.pitchOffset
        && kept->retuneSpeed == original.retuneSpeed
        && kept->vibratoDepth == original.vibratoDepth
        && kept->vibratoRate == original.vibratoRate
        && kept->pitchDriftScale == original.pitchDriftScale
        && kept->outputGainDb == original.outputGainDb;
    if (!expect(sameFields, "the short note must keep every stored field"))
        return false;
    const auto shortNoteCount = std::count_if(
        committed->notes.begin(), committed->notes.end(), [](const OpenTune::Note& note) {
            return note.startTime == 0.201 && note.endTime == 0.204;
        });
    return expect(committed->notes.size() == plan->notes.size() && shortNoteCount == 1,
                  "regenerate must neither drop nor duplicate the short note");
}

bool testShortNoteDeleteKeepsNeighborFrames()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 100);
    OpenTune::Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.204;
    shortNote.pitch = 330.0f;
    shortNote.originalPitch = 330.0f;
    auto neighbor = makeCurveNote(timeline, 20, 40, 220.0f);
    std::vector<float> values(100);
    for (std::size_t i = 0; i < values.size(); ++i)
        values[i] = 300.0f + static_cast<float>(i);
    OpenTune::PitchCorrectionSegment segment(
        0, 100, std::move(values), OpenTune::PitchCorrectionSegment::Source::NoteBased);
    const auto key = createCurveClip(processor, 10, 1000.0, 100, std::vector<float>(100, 220.0f),
                                     {shortNote, neighbor}, {segment}, true);
    if (!expect(key.isValid(), "short-note delete fixture could not be created"))
        return false;

    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr,
                "short-note delete fixture has no curve snapshot"))
        return false;
    const auto beforeFrames = correctionValues(*before->pitchCurve, 20, 40);

    const auto result = processor.deleteSelectedPianoRollNotes(
        key, {0}, before->notesRevision, false, "Delete note");
    if (!expect(result.status == OpenTune::SelectedNoteDeleteStatus::Applied
                    && result.contentSnapshot != nullptr,
                "deleting the frame-empty short note must apply"))
        return false;
    const auto& after = *result.contentSnapshot;
    if (!expect(after.notes.size() == 1 && after.notes[0].startTime == 0.2
                    && after.notes[0].endTime == 0.4,
                "deleting the short note must keep its neighbor"))
        return false;
    const auto afterFrames = correctionValues(*after.pitchCurve, 20, 40);
    return expect(afterFrames == beforeFrames, "neighbor frames must stay value identical");
}

// ── SNAP 参数路由测试 ──────────────────────────────────────────────────────

OpenTune::NoteGeneratorParams snapParams(float retuneSpeed, float vibratoDepth, float vibratoRate)
{
    OpenTune::NoteGeneratorParams params;
    params.retuneSpeed = retuneSpeed;
    params.vibratoDepth = vibratoDepth;
    params.vibratoRate = vibratoRate;
    return params;
}

// 覆盖音符整个帧体的修正段（没有则返回 nullptr）。
const OpenTune::PitchCorrectionSegment* coveringSegment(const OpenTune::PitchCurveSnapshot& curve,
                                                        int startFrame, int endFrameExclusive)
{
    for (const auto& segment : curve.getCorrectionSegments())
        if (segment.startFrame <= startFrame && segment.endFrame >= endFrameExclusive)
            return &segment;
    return nullptr;
}

bool commitSnapPlan(OpenTune::OpenTuneAudioProcessor& processor, OpenTune::ContentKey key,
                    const OpenTune::ContentAutoSnapPlan& plan)
{
    return processor.commitContentNotesAndSegmentsInRanges(
               key, plan.notes, plan.correction.segments, plan.correction.writes,
               plan.correction.noteRanges) != nullptr;
}

// 音高未变、区间已铺满：显式请求的参数仍要进入 F0 计算并写回存储字段。
bool testSnapAppliesExplicitParametersToStoredFields()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 200);
    auto note = makeCurveNote(timeline, 20, 100, 220.0f);
    note.retuneSpeed = 0.8f;
    note.vibratoDepth = 20.0f;
    note.vibratoRate = 5.0f;
    OpenTune::PitchCorrectionSegment segment(
        0, 200, std::vector<float>(200, 220.0f), OpenTune::PitchCorrectionSegment::Source::NoteBased);
    const auto key = createCurveClip(processor, 10, 1000.0, 200, std::vector<float>(200, 220.0f),
                                     {note}, {segment}, true);
    if (!expect(key.isValid(), "snap parameter fixture could not be created"))
        return false;

    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr,
                "snap parameter fixture has no curve snapshot"))
        return false;

    const auto plan = processor.getContentCommands()->planAutoSnap(
        *before, std::nullopt, OpenTune::ScaleSnapConfig{}, snapParams(1.0f, 20.0f, 5.0f));
    if (!expect(plan.status == OpenTune::ContentAutoSnapPlan::Status::Commit,
                "a changed retuneSpeed must commit even when the pitch is already snapped"))
        return false;
    // 写区来自音符帧体（两端 exclusiveFrameAt）。
    if (!expect(plan.correction.writes.size() == 1 && plan.correction.writes[0].startFrame == 20
                    && plan.correction.writes[0].endFrameExclusive == 100,
                "snap must write exactly the target note's frame body"))
        return false;
    if (!expect(commitSnapPlan(processor, key, plan), "the snap parameter edit must commit"))
        return false;

    const auto after = processor.getContentSnapshot(key);
    if (!expect(after != nullptr && after->notes.size() == 1 && after->notes[0].retuneSpeed == 1.0f,
                "the snap must store the requested retuneSpeed on the note"))
        return false;
    const auto* covering = coveringSegment(*after->pitchCurve, 20, 100);
    return expect(covering != nullptr,
                  "the segment covering the note must be regenerated from the snapped note");
}

// 存储字段是哨兵（< 0）时保持原值；>= 0 的字段写成本次请求值。曲线由存储字段派生。
bool testSnapKeepsSentinelFields()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 200);
    auto note = makeCurveNote(timeline, 20, 100, 220.0f);
    note.retuneSpeed = -1.0f;
    note.vibratoDepth = 20.0f;
    note.vibratoRate = -1.0f;
    const auto key = createCurveClip(processor, 10, 1000.0, 200, std::vector<float>(200, 220.0f),
                                     {note}, {}, true);
    if (!expect(key.isValid(), "snap sentinel fixture could not be created"))
        return false;

    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr,
                "snap sentinel fixture has no curve snapshot"))
        return false;

    const auto plan = processor.getContentCommands()->planAutoSnap(
        *before, std::nullopt, OpenTune::ScaleSnapConfig{}, snapParams(0.3f, 0.0f, 7.5f));
    if (!expect(plan.status == OpenTune::ContentAutoSnapPlan::Status::Commit,
                "a sentinel field without a covering segment must count as a change"))
        return false;
    if (!expect(commitSnapPlan(processor, key, plan), "the snap sentinel edit must commit"))
        return false;

    const auto after = processor.getContentSnapshot(key);
    if (!expect(after != nullptr && after->notes.size() == 1
                    && after->notes[0].retuneSpeed == -1.0f && after->notes[0].vibratoDepth == 0.0f
                    && after->notes[0].vibratoRate == -1.0f,
                "the snap must keep sentinel note fields and write only the explicit fields"))
        return false;
    const auto* covering = coveringSegment(*after->pitchCurve, 20, 100);
    return expect(covering != nullptr,
                  "the segment covering the note must be regenerated from the snapped note");
}

// 通过生产入口 planAutoSnap 验证：仅 SNAP 目标音符的段带 parametersAuthored=true，重叠非目标音符不被误标，且哨兵保持 -1。
bool testSnapSentinelGatesAuthoredFramesViaProductionEntry()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 200);
    auto earlier = makeCurveNote(timeline, 10, 60, 220.0f);
    earlier.retuneSpeed = 0.5f;
    auto target = makeCurveNote(timeline, 40, 100, 220.0f);
    target.retuneSpeed = -1.0f;
    const auto key = createCurveClip(processor, 10, 1000.0, 200, std::vector<float>(200, 220.0f),
                                     {earlier, target}, {}, true);
    if (!expect(key.isValid(), "snap production gate fixture could not be created"))
        return false;

    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr,
                "snap production gate fixture has no curve snapshot"))
        return false;

    const auto plan = processor.getContentCommands()->planAutoSnap(
        *before, std::vector<std::size_t>{1}, OpenTune::ScaleSnapConfig{}, snapParams(1.0f, 0.0f, 5.0f));
    if (!expect(plan.status == OpenTune::ContentAutoSnapPlan::Status::Commit
                    && commitSnapPlan(processor, key, plan),
                "targeted snap via production entry must commit"))
        return false;

    const auto after = processor.getContentSnapshot(key);
    if (!expect(after != nullptr && after->notes.size() == 2
                    && after->notes[0].retuneSpeed == 0.5f
                    && after->notes[1].retuneSpeed == -1.0f,
                "production snap must keep sentinel -1 on target and preserve non-target"))
        return false;

    const auto& segs = after->pitchCurve->getCorrectionSegments();
    if (!expect(segs.size() == 2, "production snap must split overlapping non-target and target segments"))
        return false;
    const auto& overlapSeg = segs.front();
    const auto& targetSeg = segs.back();
    return expect(!overlapSeg.parameterSnapshot.parametersAuthored
                      && overlapSeg.parameterSnapshot.retuneSpeed == 0.5f
                      && targetSeg.parameterSnapshot.parametersAuthored
                      && targetSeg.parameterSnapshot.retuneSpeed == 1.0f,
                  "production snap must set parametersAuthored only on target note segment");
}

// 存储与请求一致也重算目标区：覆盖段的存在不证明 F0 等于目标，不能提前 NoChange。
bool testSnapRecomputesEvenWhenStoredFieldsMatch()
{
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    const OpenTune::F0Timeline timeline(10, 1000.0, 200);
    auto note = makeCurveNote(timeline, 20, 100, 220.0f);
    note.retuneSpeed = 0.3f;
    note.vibratoDepth = 20.0f;
    note.vibratoRate = 5.0f;
    OpenTune::PitchCorrectionSegment segment(
        0, 200, std::vector<float>(200, 220.0f), OpenTune::PitchCorrectionSegment::Source::NoteBased);
    const auto key = createCurveClip(processor, 10, 1000.0, 200, std::vector<float>(200, 220.0f),
                                     {note}, {segment}, true);
    if (!expect(key.isValid(), "snap recompute fixture could not be created"))
        return false;

    const auto before = processor.getContentSnapshot(key);
    if (!expect(before != nullptr && before->pitchCurve != nullptr,
                "snap recompute fixture has no curve snapshot"))
        return false;

    const auto plan = processor.getContentCommands()->planAutoSnap(
        *before, std::nullopt, OpenTune::ScaleSnapConfig{}, snapParams(0.3f, 20.0f, 5.0f));
    return expect(plan.status == OpenTune::ContentAutoSnapPlan::Status::Commit
                      && !plan.correction.writes.empty()
                      && !plan.correction.segments.empty(),
                  "a snap must recompute the target F0 even when stored fields match");
}

// 音符派生曲线草稿：提交前记录变动帧体，撤销与重做按同一条路径重放音符与曲线。
bool testNoteBasedCorrectionDraftTransaction()
{
    ProcessorFixture fixture(4);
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
    const OpenTune::NoteIndex workingIndex = OpenTune::NoteIndex::build(working);
    // 唯一一次规划：提交消费的就是这份计划。
    const auto plan = OpenTune::ContentEditCommands::planNoteCorrectionInRanges(
        *baseline, working, workingIndex, std::vector<OpenTune::F0FrameRange>{{0, 128}},
        std::vector<OpenTune::NoteRangeSeconds>{
            {baseline->notes[0].startTime, baseline->notes[0].endTime}},
        1.0f);
    if (!expect(plan.has_value() && !plan->writes.empty(), "correction draft fixture planned nothing"))
        return false;

    // A newer note edit supersedes the stale correction draft: the newer edit
    // and its history entry survive untouched.
    auto external = baseline->notes;
    external[0].pitch = 330.0f;
    const auto newer = processor.getContentCommands()->commitNotesAndSegmentsUndoableInRanges(
        key, external, std::vector<OpenTune::PitchCorrectionSegment>{},
        std::vector<OpenTune::F0FrameRange>{},
        std::vector<OpenTune::NoteRangeSeconds>{
            {baseline->notes[0].startTime, baseline->notes[0].endTime}},
        "External edit");
    const auto* expectedUndo = history.peekUndo();
    const auto stale = processor.commitNoteCorrectionPlan(
        key, baseline->notesRevision, baseline->contentRevision, working, *plan, "Old pitch draft");
    if (!expect(stale.status == OpenTune::OpenTuneAudioProcessor::NoteDraftCommitStatus::StaleRevision
                    && stale.contentSnapshot->notes[0].pitch == 330.0f
                    && stale.contentSnapshot->pitchRevision == newer.snapshot->pitchRevision
                    && history.peekUndo() == expectedUndo && history.size() == 1,
                "a full correction draft must preserve the newer edit and its history"))
        return false;
    // 内容版本旧（音符版本已是最新）同样是 stale：两个 revision 都要校验。
    const auto staleContent = processor.commitNoteCorrectionPlan(
        key, newer.snapshot->notesRevision, baseline->contentRevision, working, *plan,
        "Old content revision");
    if (!expect(staleContent.status == OpenTune::OpenTuneAudioProcessor::NoteDraftCommitStatus::StaleRevision
                    && history.size() == 1,
                "a correction draft with an old content revision must not commit"))
        return false;

    history.undo();
    const auto undone = processor.getContentSnapshot(key);
    const auto* expectedRedo = history.peekRedo();
    const auto unchanged = processor.commitNoteCorrectionPlan(
        key, undone->notesRevision, undone->contentRevision, undone->notes,
        OpenTune::ContentCorrectionRangesPlan{}, "Unchanged pitch draft");
    if (!expect(unchanged.status == OpenTune::OpenTuneAudioProcessor::NoteDraftCommitStatus::NoChange
                    && history.cursor() == 0 && history.peekRedo() == expectedRedo,
                "an unchanged correction draft must preserve redo"))
        return false;

    const auto applied = processor.commitNoteCorrectionPlan(
        key, undone->notesRevision, undone->contentRevision, working, *plan, "Pitch draft");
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

// v9 persists the F0 frame-0 origin: a sliced clip's sub-frame phase reopens on
// the same grid. v8 projects have no attribute and read the zero origin; an invalid
// analysis snapshot rejects the whole project.
bool testProjectAnalysisFileAndSessionRoundTrip()
{
    using namespace OpenTune;
    ProjectSnapshot project;
    auto& entry = project.contents.emplace_back();
    entry.contentKey = {DomainKind::StandaloneClip, 1, 0};
    entry.sourceId = 1;
    entry.sourceWindow = SourceWindow{1, {}, 265.0 / 44100.0, 0.1};
    entry.pitchOriginSeconds = -265.0 / 44100.0;
    entry.originalF0State = static_cast<uint8_t>(OriginalF0State::Ready);
    auto& analysis = entry.pitchAnalysis.emplace();
    analysis.hopSize = 256;
    analysis.sampleRate = 22050.0;
    analysis.originalF0 = {0, 201, 202, 203, 0, 0, 206, 207, 208, 209};
    analysis.originalEnergy = {0, .1f, .2f, .3f, 0, 0, .6f, .7f, .8f, .9f};
    auto& seg = entry.correctionSegments.emplace_back();
    seg.startFrame = 0;
    seg.endFrame = 3;
    seg.source = static_cast<uint8_t>(PitchCorrectionSegment::Source::HandDraw);
    seg.f0Data = {221, 222, 223};
    seg.baseF0Data = {220, 221, 222};
    seg.parametersAuthored = true;
    entry.erasedRanges.push_back({4, 6});
    auto& placement = project.tracks.emplace_back().placements.emplace_back();
    placement.placementId = 1;
    placement.contentKey = entry.contentKey;
    placement.timelineDurationSeconds = entry.sourceWindow.sourceEndSeconds - entry.sourceWindow.sourceStartSeconds;

    ProcessorFixture fixture;
    ProjectSession session(fixture.processor, fixture.processor.getAppPreferences());
    ProjectPersistence persistence;
    juce::TemporaryFile file(juce::File::getCurrentWorkingDirectory()
                                .getChildFile("pitch-analysis-roundtrip.otproj"));
    if (!expect(persistence.writeProjectFile(project, file.getFile()), "write v9 analysis file")) return false;
    auto loaded = persistence.readProjectFile(file.getFile());
    if (!expect(loaded.ok(), "read v9 analysis file")) return false;
    ProjectSession::PreparedOpen open;
    open.snapshot = std::move(loaded).value();
    open.projectFile = file.getFile();
    auto& source = open.sources.emplace_back();
    source.sourceId = 1;
    juce::AudioBuffer<float> analysisAudio(1, 4410);
    analysisAudio.clear();
    if (!expect(OpenTuneAudioProcessor::prepareImport(std::move(analysisAudio), 44100.0, "analysis-test.wav", {},
                                                      source.preparedImport),
                "prepare analysis source")) return false;
    if (!expect(session.commitPreparedOpen(std::move(open), session.captureOpenCommitPolicy(true)).ok(),
                "commit v9 analysis file")) return false;
    // requestContentRefresh sets Extracting synchronously; the message loop hasn't run.
    const auto restored = fixture.processor.getContentSnapshot(entry.contentKey);
    if (!expect(restored && restored->originalF0State == OriginalF0State::Ready,
                "restored content must not request F0 extraction")) return false;
    auto prepared = session.captureSnapshot();
    if (!expect(prepared.ok(), "capture restored analysis")) return false;
    const auto& saved = prepared.value();
    if (!expect(saved.contents.size() == 1 && saved.contents[0].pitchAnalysis.has_value(),
                "capture restored analysis")) return false;
    const auto& result = saved.contents.front();
    const auto& frames = *result.pitchAnalysis;
    if (!expect(frames.hopSize == analysis.hopSize && frames.sampleRate == analysis.sampleRate
                && frames.originalF0 == analysis.originalF0 && frames.originalEnergy == analysis.originalEnergy
                && result.pitchOriginSeconds == entry.pitchOriginSeconds && result.correctionSegments.size() == 1
                && result.erasedRanges.size() == 1 && result.erasedRanges[0].startFrame == 4
                && result.erasedRanges[0].endFrameExclusive == 6, "saved frame grid, frames and erased range")) return false;
    const auto& segment = result.correctionSegments.front();
    if (!expect(segment.startFrame == seg.startFrame && segment.endFrame == seg.endFrame && segment.source == seg.source
                && segment.f0Data == seg.f0Data && segment.baseF0Data == seg.baseF0Data
                && segment.retuneSpeed == seg.retuneSpeed && segment.vibratoDepth == seg.vibratoDepth
                && segment.vibratoRate == seg.vibratoRate && segment.pitchDriftScale == seg.pitchDriftScale
                && segment.parametersAuthored == seg.parametersAuthored, "saved correction segment including unvoiced frame")) return false;
    analysis.originalEnergy.pop_back();
    return expect(persistence.writeProjectFile(project, file.getFile()) && !persistence.readProjectFile(file.getFile()).ok(),
                  "mismatched energy frame count must reject the entire file");
}

bool testProjectPersistencePitchOriginRoundTrip()
{
    OpenTune::ProjectSnapshot snapshot;
    snapshot.header.projectName = "PitchOriginTest";
    snapshot.settings.timeSignatureNumerator = 4;
    snapshot.settings.timeSignatureDenominator = 4;
    OpenTune::ProjectContentEntry entry;
    entry.contentKey = {DomainKind::StandaloneClip, 1, 0};
    entry.sourceId = 1;
    entry.sourceWindow = OpenTune::SourceWindow{1, {}, 0.0, 2.0};
    entry.timeGrid.handles.push_back({1, static_cast<uint8_t>(OpenTune::HandleKind::ClipStart), 0.0, 0.0, 0});
    entry.timeGrid.handles.push_back({2, static_cast<uint8_t>(OpenTune::HandleKind::ClipEnd), 2.0, 2.0, 0});
    constexpr double kOrigin = -0.0062358276643990929;
    entry.pitchOriginSeconds = kOrigin;
    snapshot.contents.push_back(entry);

    OpenTune::ProjectPersistence persistence;
    const juce::ValueTree tree = persistence.toValueTree(snapshot);
    const auto xml = tree.createXml();
    const auto reparsed = juce::ValueTree::fromXml(*xml);
    const auto loaded = persistence.fromValueTree(reparsed);
    if (!expect(loaded.ok() && loaded.value().contents.size() == 1
                    && loaded.value().contents[0].pitchOriginSeconds == kOrigin,
                "pitch origin must survive the XML round trip exactly"))
        return false;

    juce::ValueTree legacy = tree.createCopy();
    legacy.setProperty(OpenTune::ProjectPersistence::kProjectFormatVersionAttr, 8, nullptr);
    legacy.getChildWithName("Contents").getChildWithName("Content")
        .removeProperty("pitchOriginSeconds", nullptr);
    const auto legacyLoaded = persistence.fromValueTree(legacy);
    if (!expect(legacyLoaded.ok() && legacyLoaded.value().contents[0].pitchOriginSeconds == 0.0,
                "v8 project without pitch origin must read the zero origin"))
        return false;

    // Two successive slices (3/44100 s, then 3084/44100 s) on the 160/16000 grid
    // round the origin just past one frame. The project keeps it exactly.
    constexpr double kChainedSliceOrigin = -0.010000000000000002;
    OpenTune::ProjectSnapshot chained = snapshot;
    chained.contents[0].pitchOriginSeconds = kChainedSliceOrigin;
    juce::TemporaryFile chainedFile(juce::File::getCurrentWorkingDirectory()
                                        .getChildFile("chained-slice-origin.otproj"));
    if (!expect(persistence.writeProjectFile(chained, chainedFile.getFile()), "write chained-slice project"))
        return false;
    const auto chainedLoaded = persistence.readProjectFile(chainedFile.getFile());
    return expect(chainedLoaded.ok() && chainedLoaded.value().contents[0].pitchOriginSeconds == kChainedSliceOrigin,
                  "a chained-slice origin must reopen unchanged");
}

// D6 旧档迁移黄金用例：v9 工程里“非单位移调 + 手工段”的 baseF0Data 仍是移调前基线
// （旧版移调只缩放 f0Data，baseF0Data 保持旧值）。读取 formatVersion < 10 的工程时，
// 在该 content 唯一的反序列化入口把正的有声 baseF0Data 乘以存档移调比率
// PitchShiftSettings::getPitchRatio()，f0Data 保持存档原值；v10 数据已处于同一坐标系，
// 不再迁移（禁止二次缩放）；单位移调旧档比率 1，不变。
bool testProjectPersistenceLegacyPitchShiftBaseF0Migration()
{
    OpenTune::ProjectPersistence persistence;
    const auto makeSnapshot = [](int semitone, int cents,
                                 const std::vector<float>& f0Data,
                                 const std::vector<float>& baseF0Data) {
        OpenTune::ProjectSnapshot snapshot;
        snapshot.header.projectName = "LegacyPitchShift";
        snapshot.settings.timeSignatureNumerator = 4;
        snapshot.settings.timeSignatureDenominator = 4;
        auto& entry = snapshot.contents.emplace_back();
        entry.contentKey = {DomainKind::StandaloneClip, 1, 0};
        entry.sourceId = 1;
        entry.sourceWindow = OpenTune::SourceWindow{1, {}, 0.0, 2.0};
        entry.pitchShiftSettings.semitone = semitone;
        entry.pitchShiftSettings.cents = cents;
        entry.timeGrid.handles.push_back({1, static_cast<uint8_t>(OpenTune::HandleKind::ClipStart), 0.0, 0.0, 0});
        entry.timeGrid.handles.push_back({2, static_cast<uint8_t>(OpenTune::HandleKind::ClipEnd), 2.0, 2.0, 0});
        auto& seg = entry.correctionSegments.emplace_back();
        seg.startFrame = 0;
        seg.endFrame = static_cast<int>(f0Data.size());
        seg.source = 2;
        seg.f0Data = f0Data;
        seg.baseF0Data = baseF0Data;
        seg.parametersAuthored = true;
        return snapshot;
    };
    // 旧档形态：版本 9，零静音段不写 SilentGaps 节点（旧写入端语义）。
    const auto legacyTree = [&persistence](OpenTune::ProjectSnapshot snapshot) {
        auto tree = persistence.toValueTree(snapshot);
        tree.setProperty(OpenTune::ProjectPersistence::kProjectFormatVersionAttr, 9, nullptr);
        auto contentNode = tree.getChildWithName("Contents").getChildWithName("Content");
        contentNode.removeChild(contentNode.getChildWithName("SilentGaps"), nullptr);
        return tree;
    };

    const std::vector<float> archivedF0{440.0f, 0.0f};
    const std::vector<float> archivedBase{400.0f, 0.0f};
    const double ratio = std::pow(2.0, 2.0 / 12.0);
    const float migratedBase = 400.0f * static_cast<float>(ratio);

    const auto legacyLoaded = persistence.fromValueTree(
        legacyTree(makeSnapshot(2, 0, archivedF0, archivedBase)));
    if (!expect(legacyLoaded.ok() && legacyLoaded.value().contents.size() == 1
                    && legacyLoaded.value().contents[0].correctionSegments.size() == 1,
                "v9 non-identity pitch-shift project loads"))
        return false;
    const auto& migratedSegment = legacyLoaded.value().contents[0].correctionSegments.front();
    if (!expect(migratedSegment.f0Data == archivedF0
                    && migratedSegment.baseF0Data.size() == 2
                    && migratedSegment.baseF0Data[1] == 0.0f
                    && std::abs(migratedSegment.baseF0Data[0] - migratedBase) <= 1e-4f,
                "v9 legacy baseF0Data migrates by the archived pitch ratio while f0Data is unchanged"))
        return false;

    // 保存为 v10 后再读：不再二次缩放。
    juce::TemporaryFile migratedFile(juce::File::getCurrentWorkingDirectory()
                                         .getChildFile("legacy-pitch-shift-migrated.otproj"));
    if (!expect(persistence.writeProjectFile(legacyLoaded.value(), migratedFile.getFile()),
                "write migrated project as v10"))
        return false;
    const auto reopened = persistence.readProjectFile(migratedFile.getFile());
    if (!expect(reopened.ok() && reopened.value().contents.size() == 1
                    && reopened.value().contents[0].correctionSegments.size() == 1,
                "migrated v10 project reopens"))
        return false;
    const auto& reopenedSegment = reopened.value().contents[0].correctionSegments.front();
    if (!expect(reopenedSegment.f0Data == archivedF0
                    && reopenedSegment.baseF0Data.size() == 2
                    && std::abs(reopenedSegment.baseF0Data[0] - migratedBase) <= 1e-4f,
                "v10 reopen does not scale baseF0Data a second time"))
        return false;

    // 单位移调旧档：比率 1，原样保留。
    const auto identityLoaded = persistence.fromValueTree(
        legacyTree(makeSnapshot(0, 0, archivedF0, archivedBase)));
    if (!expect(identityLoaded.ok() && identityLoaded.value().contents.size() == 1
                    && identityLoaded.value().contents[0].correctionSegments.front().baseF0Data == archivedBase,
                "identity pitch-shift legacy baseF0Data is unchanged"))
        return false;

    // v10 新数据：读取不迁移。
    const auto v10Tree = persistence.toValueTree(makeSnapshot(2, 0, archivedF0, archivedBase));
    const auto v10Loaded = persistence.fromValueTree(v10Tree);
    if (!expect(v10Loaded.ok() && v10Loaded.value().contents.size() == 1
                    && v10Loaded.value().contents[0].correctionSegments.front().baseF0Data == archivedBase,
                "v10 baseF0Data is not migrated again"))
        return false;

    return true;
}

bool testProjectPersistenceReferenceFeaturesProducerVocabulary()
{
    if (!expect(OpenTune::ProjectPersistence::kCurrentProjectFormatVersion == 10,
                "project format version must stay 10"))
        return false;

    OpenTune::ProjectSnapshot snapshot;
    snapshot.header.projectName = "RefFeatureProducerTest";
    snapshot.settings.timeSignatureNumerator = 4;
    snapshot.settings.timeSignatureDenominator = 4;

    OpenTune::ProjectContentEntry entry;
    entry.contentKey = {DomainKind::StandaloneClip, 1, 0};
    entry.sourceId = 1;
    entry.sourceWindow = OpenTune::SourceWindow{1, {}, 0.0, 2.0};
    OpenTune::Note contentNote;
    contentNote.startTime = 0.2;
    contentNote.endTime = 0.8;
    contentNote.pitch = 64.0f;
    contentNote.originalPitch = 64.0f;
    contentNote.pitchOffset = 1.5f;
    entry.notes.push_back(contentNote);
    entry.noteTopologyInitialized = true;
    entry.timeGrid.handles.push_back({1, static_cast<uint8_t>(OpenTune::HandleKind::ClipStart), 0.0, 0.0, 0});
    entry.timeGrid.handles.push_back({2, static_cast<uint8_t>(OpenTune::HandleKind::ClipEnd), 2.0, 2.0, 0});
    entry.pitchShiftSettings.semitone = 2;
    entry.pitchShiftSettings.cents = -15;
    entry.originalF0State = static_cast<uint8_t>(OpenTune::OriginalF0State::Ready);

    entry.referenceFeatures.status = static_cast<uint8_t>(OpenTune::ReferenceFeatureStatus::Ready);
    entry.referenceFeatures.inputFingerprint = 987654321;
    entry.referenceFeatures.onsetSeconds = {0.25, 1.05};

    snapshot.contents.push_back(entry);

    OpenTune::ProjectPersistence persistence;
    juce::ValueTree tree = persistence.toValueTree(snapshot);

    const auto roundTripped = persistence.fromValueTree(tree);
    if (!expect(roundTripped.ok() && roundTripped.value().contents.size() == 1,
                "project ValueTree with reference features must load cleanly"))
        return false;

    const auto& loadedStandard = roundTripped.value().contents[0].referenceFeatures;
    if (!expect(loadedStandard.status == static_cast<uint8_t>(OpenTune::ReferenceFeatureStatus::Ready)
                    && loadedStandard.inputFingerprint == 987654321
                    && loadedStandard.onsetSeconds == std::vector<double>({0.25, 1.05}),
                "referenceFeatures must round-trip status/fingerprint/onsets"))
        return false;

    // Extracting is a transient in-memory marker: it never reaches the project file.
    {
        OpenTune::ProjectSnapshot extractingSnapshot = snapshot;
        extractingSnapshot.contents[0].referenceFeatures.status =
            static_cast<uint8_t>(OpenTune::ReferenceFeatureStatus::Extracting);
        const juce::ValueTree extractingTree = persistence.toValueTree(extractingSnapshot);
        const auto extractingContentNode = extractingTree.getChildWithName("Contents")
                                               .getChildWithName("Content");
        expect(!extractingContentNode.getChildWithName("ReferenceFeatures").isValid(),
               "Extracting referenceFeatures must not be persisted");
    }

    // A legacy <PitchNotes> child is ignored and leaves onsetSeconds untouched.
    {
        juce::ValueTree legacyTree = tree.createCopy();
        auto legacyRf = legacyTree.getChildWithName("Contents")
                            .getChildWithName("Content")
                            .getChildWithName("ReferenceFeatures");
        juce::ValueTree legacyPitchNotes("PitchNotes");
        legacyPitchNotes.addChild(juce::ValueTree("Note"), -1, nullptr);
        legacyRf.addChild(legacyPitchNotes, -1, nullptr);

        const auto legacyLoaded = persistence.fromValueTree(legacyTree);
        expect(legacyLoaded.ok() && legacyLoaded.value().contents.size() == 1
                   && legacyLoaded.value().contents[0].referenceFeatures.onsetSeconds
                       == std::vector<double>({0.25, 1.05}),
               "legacy PitchNotes child must be ignored");
    }

    auto contentsNode = tree.getChildWithName("Contents");
    auto contentNode = contentsNode.getChildWithName("Content");
    auto rfNode = contentNode.getChildWithName("ReferenceFeatures");
    if (!expect(rfNode.isValid(), "ReferenceFeatures ValueTree node must exist"))
        return false;

    rfNode.setProperty("producer", 2, nullptr);

    const auto retiredLoaded = persistence.fromValueTree(tree);
    if (!expect(retiredLoaded.ok() && retiredLoaded.value().contents.size() == 1,
                "retired producer==2 project ValueTree must load without failure"))
        return false;

    const auto& discardedRetired = retiredLoaded.value().contents[0].referenceFeatures;
    if (!expect(discardedRetired.status == static_cast<uint8_t>(OpenTune::ReferenceFeatureStatus::NotRequested)
                    && discardedRetired.inputFingerprint == 0
                    && discardedRetired.onsetSeconds.empty(),
                "retired producer==2 referenceFeatures must discard to default"))
        return false;

    rfNode.setProperty("producer", 77, nullptr);
    rfNode.setProperty("status", 99, nullptr);

    const auto unknownLoaded = persistence.fromValueTree(tree);
    if (!expect(unknownLoaded.ok() && unknownLoaded.value().contents.size() == 1,
                "unknown producer==77 with out-of-range status must load without failure"))
        return false;

    const auto& loadedEntry = unknownLoaded.value().contents[0];
    const auto& discardedUnknown = loadedEntry.referenceFeatures;
    const bool referenceFeaturesReset =
        discardedUnknown.status == static_cast<uint8_t>(OpenTune::ReferenceFeatureStatus::NotRequested)
        && discardedUnknown.inputFingerprint == 0
        && discardedUnknown.onsetSeconds.empty();
    const bool otherFieldsPreserved = loadedEntry.notes.size() == 1
        && loadedEntry.notes[0].startTime == contentNote.startTime
        && loadedEntry.notes[0].endTime == contentNote.endTime
        && loadedEntry.notes[0].pitch == contentNote.pitch
        && loadedEntry.notes[0].originalPitch == contentNote.originalPitch
        && loadedEntry.notes[0].pitchOffset == contentNote.pitchOffset
        && loadedEntry.noteTopologyInitialized
        && loadedEntry.timeGrid.handles.size() == 2
        && loadedEntry.timeGrid.handles[0].id == 1
        && loadedEntry.timeGrid.handles[1].id == 2
        && loadedEntry.timeGrid.handles[1].sourceSeconds == 2.0
        && loadedEntry.timeGrid.handles[1].outputSeconds == 2.0
        && loadedEntry.sourceWindow.sourceId == entry.sourceWindow.sourceId
        && loadedEntry.sourceWindow.sourceStartSeconds == entry.sourceWindow.sourceStartSeconds
        && loadedEntry.sourceWindow.sourceEndSeconds == entry.sourceWindow.sourceEndSeconds
        && loadedEntry.pitchShiftSettings.semitone == 2
        && loadedEntry.pitchShiftSettings.cents == -15
        && loadedEntry.originalF0State == static_cast<uint8_t>(OpenTune::OriginalF0State::Ready);

    return expect(referenceFeaturesReset && otherFieldsPreserved,
                  "unknown producer==77 must reset referenceFeatures while preserving other content fields");
}

bool testProjectSwitchDropsQueuedF0Completion()
{
    using namespace OpenTune;
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    ProjectSession session(processor, processor.getAppPreferences());
    const ContentKey key{DomainKind::StandaloneClip, 1, 0};
    ProjectSession::PreparedOpen oldOpen;
    auto& entry = oldOpen.snapshot.contents.emplace_back();
    entry.contentKey = key;
    entry.sourceId = 1;
    entry.sourceWindow = SourceWindow{1, {}, 0.0, 0.1};
    entry.silentGaps.push_back({1024, 2048, -90.0f});
    auto& placement = oldOpen.snapshot.tracks.emplace_back().placements.emplace_back();
    placement.placementId = 1;
    placement.contentKey = key;
    placement.timelineDurationSeconds = 0.1;
    auto& source = oldOpen.sources.emplace_back();
    source.sourceId = 1;
    juce::AudioBuffer<float> oldAudio(1, 4410);
    oldAudio.clear();
    if (!expect(OpenTuneAudioProcessor::prepareImport(std::move(oldAudio), 44100.0, "old.wav", {},
                                                      source.preparedImport),
                "prepare old source")) return false;
    oldOpen.projectFile = juce::File::getCurrentWorkingDirectory().getChildFile("old.otproj");

    auto newOpen = oldOpen;
    newOpen.projectFile = oldOpen.projectFile.getSiblingFile("new.otproj");
    auto& ready = newOpen.snapshot.contents.front();
    constexpr double origin = -0.004;
    const std::vector<float> f0{301, 302, 303, 304, 305, 306, 307, 308, 309, 310};
    ready.pitchOriginSeconds = origin;
    ready.originalF0State = static_cast<uint8_t>(OriginalF0State::Ready);
    auto& analysis = ready.pitchAnalysis.emplace();
    analysis.sampleRate = 22050.0;
    analysis.hopSize = 256;
    analysis.originalF0 = f0;
    analysis.originalEnergy.assign(f0.size(), 0.5f);

    const auto policy = session.captureOpenCommitPolicy(true);
    if (!expect(session.commitPreparedOpen(std::move(oldOpen), policy).ok(), "open old project")) return false;
    const auto old = processor.getContentSnapshot(key);
    if (!expect(old && old->originalF0State == OriginalF0State::Extracting,
                "old project must submit its F0 request")) return false;

    // The processor has one FIFO extraction worker. When the next job starts, the old
    // completion is already in the message queue, which this thread has not dispatched.
    juce::WaitableEvent posted;
    auto& extraction = PluginProcessorARALifecycleTestAccess::extraction(processor);
    const auto fence = extraction.submit({{DomainKind::StandaloneClip, 2, 0}},
        [&posted](const auto&) { posted.signal(); return F0ExtractionService::Result{}; },
        [](F0ExtractionService::Result&&) {});
    if (!expect(fence == F0ExtractionService::SubmitResult::Accepted, "enqueue F0 worker fence")) return false;
    posted.wait();

    auto* renders = processor.getContentRenderService();
    renders->pauseRenderWorker();
    if (!expect(session.commitPreparedOpen(std::move(newOpen), policy).ok(), "open new project")) return false;
    const auto restored = processor.getContentSnapshot(key);
    if (!expect(restored && restored->contentRevision == old->contentRevision
                    && restored->originalF0State == OriginalF0State::Ready,
                "new project must restore Ready at the old key and revision")) return false;
    const auto cache = renders->getRenderCache(key);
    if (!expect(cache != nullptr, "Ready restore must create a render cache")) return false;
    const auto chunks = cache->getPendingJobs();
    if (!expect(chunks.size() == 2 && chunks.front().startSample == 0
                    && chunks.front().endSampleExclusive == chunks.back().startSample
                    && chunks.back().endSampleExclusive == restored->audioBuffer->getNumSamples(),
                "Ready restore must request both chunks covering the full content")) return false;

    // Stop only after the already-posted completion has been dispatched.
    auto* messages = juce::MessageManager::getInstance();
    bool drained = false;
    if (!expect(messages->callAsync([&] { drained = true; messages->stopDispatchLoop(); }),
                "queue end of message dispatch")) return false;
    messages->runDispatchLoop();
    const auto after = processor.getContentSnapshot(key);
    return expect(drained && after && after->originalF0State == OriginalF0State::Ready
                      && after->contentRevision == old->contentRevision && after->pitchCurve
                      && after->pitchCurve->getOriginalF0() == f0 && after->pitchCurve->getOriginSeconds() == origin,
                  "old F0 completion must leave the restored Ready F0 and origin unchanged");
}

bool testProjectPersistenceRejectsInvalidTimeSignatures()
{
    using namespace OpenTune;
    ProjectPersistence persistence;
    auto tree = persistence.toValueTree(ProjectSnapshot{});
    tree.setProperty(ProjectPersistence::kProjectFormatVersionAttr, 8, nullptr);
    auto settings = tree.getChildWithName("ProjectSettings");
    for (const auto [numerator, denominator] : {std::pair{65, 4}, {4, 3}, {0, 4}, {4, 0}, {4, 128}}) {
        settings.setProperty("timeSignatureNumerator", numerator, nullptr);
        settings.setProperty("timeSignatureDenominator", denominator, nullptr);
        const auto result = persistence.fromValueTree(tree);
        if (!expect(!result.ok() && result.error().code == ErrorCode::InvalidParameter,
                    "invalid time signature must reject the entire legacy project")) return false;
    }
    for (const juce::var bad : {juce::var(4.5), juce::var("4.5"), juce::var("abc"), juce::var("")}) {
        settings.setProperty("timeSignatureNumerator", 4, nullptr);
        settings.setProperty("timeSignatureDenominator", bad, nullptr);
        const auto result = persistence.fromValueTree(tree);
        if (!expect(!result.ok() && result.error().code == ErrorCode::InvalidParameter,
                    "non-integer time signature must reject the entire project")) return false;
    }
    settings.setProperty("timeSignatureNumerator", 64, nullptr);
    settings.setProperty("timeSignatureDenominator", 64, nullptr);
    return expect(persistence.fromValueTree(tree).ok(), "64/64 must remain valid");
}

bool testMissingMediaRoundTrip()
{
    using namespace OpenTune;
    ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    ProjectSession session(processor, processor.getAppPreferences());
    ProjectPersistence persistence;
    juce::TemporaryFile temporary(juce::File::getCurrentWorkingDirectory().getChildFile("project-test"));
    const auto directory = temporary.getFile();
    if (!directory.createDirectory().wasOk()) return false;
    const auto file = directory.getChildFile("missing.otproj");
    ProjectSnapshot project;
    auto& source = project.sources.emplace_back();
    source.sourceId = 17;
    source.displayName = "voice";
    source.originalImportPath = directory.getChildFile("voice.wav").getFullPathName();
    source.relativeMediaPath = "missing_Media/17.wav";
    auto& content = project.contents.emplace_back();
    content.contentKey = {DomainKind::StandaloneClip, 23, 0};
    content.sourceId = 17;
    content.sourceWindow = SourceWindow{17, {}, 0.0, 1.0};
    auto& track = project.tracks.emplace_back();
    track.trackId = 1;
    auto& placement = track.placements.emplace_back();
    placement.contentKey = content.contentKey;
    placement.placementId = 31;
    placement.timelineDurationSeconds = 1.0;
    if (!expect(persistence.writeProjectFile(project, file), "write missing media project")) return false;
    auto prepared = ProjectSession::prepareOpen(file, Language::English);
    if (!expect(prepared.ok(), "prepare missing media project")) return false;
    auto opened = session.commitPreparedOpen(std::move(prepared).value(), session.captureOpenCommitPolicy(true));
    if (!expect(opened.ok() && opened.value().skippedMedia.size() == 1, "report missing media")) return false;
    const auto retained = [&](const ProjectSnapshot& snap) {
        return snap.sources.size() == 1 && snap.sources.front().sourceId == 17
            && snap.sources.front().relativeMediaPath == source.relativeMediaPath
            && snap.sources.front().originalImportPath == source.originalImportPath
            && snap.sources.front().displayName == source.displayName
            && snap.contents.size() == 1 && snap.contents.front().contentKey == content.contentKey
            && snap.contents.front().sourceId == 17 && snap.tracks.size() > 1
            && snap.tracks[1].trackId == 1 && snap.tracks[1].placements.size() == 1
            && snap.tracks[1].placements.front().placementId == 31
            && snap.tracks[1].placements.front().contentKey == content.contentKey;
    };
    auto preparedTask = session.prepareSave(file, ProjectSession::SaveTask::Mode::Save);
    if (!expect(preparedTask.ok(), "prepare save with missing media")) return false;
    auto task = std::move(preparedTask).value();
    if (!expect(retained(task.snapshot) && task.snapshot.sources.front().mediaMissing,
                "retain unloaded references in snapshot")) return false;
    if (!expect(ProjectSession::executeSaveToFile(task, ProjectSession::SavePolicy::Replace).ok(),
                "save project with missing media")) return false;
    auto saved = persistence.readProjectFile(file);
    if (!expect(saved.ok() && retained(saved.value()) && !saved.value().sources.front().mediaMissing,
                "persist references without runtime flag")) return false;
    SourceStore::CreateSourceRequest request;
    request.sampleRate = 44100.0;
    const auto id = processor.getSourceStore()->createSource(request);
    StandaloneArrangement::Placement added;
    added.contentKey = processor.getStandaloneContentRepository()->createClip();
    added.durationSeconds = 1.0;
    return expect(id > 17 && added.contentKey.objectId > 23
                  && processor.getStandaloneArrangement()->insertPlacement(1, added) && added.placementId > 31,
                  "reserve all unloaded IDs");
}

bool testImmutableProjectMedia()
{
    using namespace OpenTune;
    juce::TemporaryFile temporary(juce::File::getCurrentWorkingDirectory().getChildFile("project-test"));
    const auto directory = temporary.getFile();
    ProjectSession::SaveTask task;
    task.targetFile = directory.getChildFile("song.otproj");
    task.mediaDirectory = directory.getChildFile("song_Media");
    if (!task.mediaDirectory.createDirectory().wasOk()) return false;
    const auto original = task.mediaDirectory.getChildFile("1.wav");
    const auto replacement = directory.getChildFile("new.wav");
    const auto writeAudio = [](const juce::File& file, float value) {
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::OutputStream> stream = file.createOutputStream();
        auto writer = wav.createWriterFor(stream, juce::AudioFormatWriterOptions{}
            .withSampleRate(44100.0).withNumChannels(1).withBitsPerSample(16));
        juce::AudioBuffer<float> audio(1, 44100);
        audio.clear();
        audio.setSample(0, 44099, value);
        return writer && writer->writeFromAudioSampleBuffer(audio, 0, audio.getNumSamples());
    };
    if (!expect(writeAudio(original, 0.25f) && writeAudio(replacement, 0.75f), "write distinct WAVs")) return false;
    auto& source = task.snapshot.sources.emplace_back();
    source.sourceId = 1;
    source.relativeMediaPath = "song_Media/1.wav";
    ProjectPersistence persistence;
    juce::MemoryBlock xml, wav;
    if (!expect(persistence.writeProjectFile(task.snapshot, task.targetFile)
                && task.targetFile.loadFileAsData(xml) && original.loadFileAsData(wav), "capture legacy project")) return false;
    source.originalImportPath = replacement.getFullPathName();
    if (!expect(!ProjectSession::executeSaveToFile(task, ProjectSession::SavePolicy::NoReplace).ok(),
                "reject existing project")) return false;
    juce::MemoryBlock savedXml, savedWav;
    const auto path = source.relativeMediaPath;
    const auto copied = directory.getChildFile(path);
    if (!expect(task.targetFile.loadFileAsData(savedXml) && savedXml == xml
                && original.loadFileAsData(savedWav) && savedWav == wav && copied != original
                && copied.existsAsFile() && copied.hasIdenticalContentTo(replacement), "preserve legacy bytes")) return false;
    const auto opens = [&](const juce::String& expected) {
        auto result = ProjectSession::prepareOpen(task.targetFile, Language::English);
        return result.ok() && result.value().sources.size() == 1 && result.value().skippedMedia.empty()
            && result.value().snapshot.sources.front().relativeMediaPath == expected
            && result.value().sources.front().preparedImport.sourceFilePath == directory.getChildFile(expected).getFullPathName();
    };
    if (!expect(opens("song_Media/1.wav"), "open unchanged legacy project")) return false;
    for (int i = 0; i < 2; ++i) {
        source.relativeMediaPath.clear();
        if (!expect(ProjectSession::executeSaveToFile(task, ProjectSession::SavePolicy::Replace).ok()
                    && source.relativeMediaPath == path && opens(path), "reuse immutable media path")) return false;
    }
    source.originalImportPath = original.getFullPathName();
    return expect(ProjectSession::executeSaveToFile(task, ProjectSession::SavePolicy::Replace).ok()
                  && source.relativeMediaPath != path && copied.hasIdenticalContentTo(replacement),
                  "distinct content gets distinct immutable path");
}

bool testImportFileErrors()
{
    using namespace OpenTune;
    using namespace StandaloneMediaOperations;
    ProcessorFixture fixture;
    const auto directory = juce::File::getCurrentWorkingDirectory();
    juce::TemporaryFile missing(directory.getChildFile("missing.wav"));
    juce::TemporaryFile multichannel(directory.getChildFile("multichannel.wav"));
    {
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::OutputStream> stream = multichannel.getFile().createOutputStream();
        auto writer = wav.createWriterFor(stream, juce::AudioFormatWriterOptions{}
            .withSampleRate(44100.0).withNumChannels(3).withBitsPerSample(16));
        juce::AudioBuffer<float> audio(3, 4410);
        audio.clear();
        if (!expect(writer && writer->writeFromAudioSampleBuffer(audio, 0, audio.getNumSamples()),
                    "write three-channel WAV")) return false;
    }

    ImportRequest request;
    request.layout = ImportLayout::Sequential;
    request.files = {missing.getFile(), multichannel.getFile()};
    ImportOperation operation(fixture.processor, std::move(request));
    auto* messages = juce::MessageManager::getInstance();
    operation.setWakeCallback([&] {
        operation.step();
        if (operation.finished()) messages->stopDispatchLoop();
    });
    operation.start();
    if (!operation.finished()) messages->runDispatchLoop();

    const auto& items = operation.items();
    auto state = std::make_shared<LocalizationManager::LanguageState>();
    state->language = Language::Chinese;
    LocalizationManager::ScopedLanguageBinding binding(state);
    return expect(operation.finished() && operation.failedCount() == 2 && operation.importedCount() == 0
                      && operation.trimmedCount() == 0 && items.size() == 2, "both files must fail individually")
        && expect(items[0].error && items[0].error->reason == "file_not_found"
                      && importErrorMessage(items[0].error->reason, OpenTuneAudioProcessor::MAX_TRACKS)
                          == Loc::get(Language::Chinese, Loc::Keys::kImportFileNotFound),
                  "missing import must produce localized file_not_found")
        && expect(items[1].channelCount == 3 && items[1].error && items[1].error->reason == "too_many_channels",
                  "decoder must reach the three-channel import rejection after a missing file");
}

bool insertExportAudio(OpenTune::OpenTuneAudioProcessor& processor, OpenTune::ContentKey& key)
{
    using namespace OpenTune;
    juce::AudioBuffer<float> audio(1, 4410);
    audio.clear();
    audio.setSample(0, 100, 0.5f);
    OpenTuneAudioProcessor::PreparedImport prepared;
    if (!OpenTuneAudioProcessor::prepareImport(std::move(audio), 44100.0, "export.wav", {}, prepared))
        return false;
    const auto imported = processor.commitPreparedImportAsPlacement(std::move(prepared), {0, 0.0}, false);
    if (!imported.isValid()) return false;
    key = imported.contentKey;
    auto* clip = processor.getStandaloneContentRepository()->findClip(key);
    clip->applyOriginalF0State(OriginalF0State::Failed);
    return processor.getContentRenderService()->republishPlaybackSource(key, processor.getContentSnapshot(key));
}

bool testExportRejectsUnavailableClip()
{
    using namespace OpenTune;
    using namespace StandaloneMediaOperations;
    ProcessorFixture fixture;
    ContentKey key;
    StandaloneArrangement::Placement missing;
    if (!expect(insertExportAudio(fixture.processor, key) && insertTestPlacement(fixture.processor, 0, 1.0, missing),
                "insert playable and unavailable clips on one track")) return false;
    for (const auto kind : {ExportKind::Track, ExportKind::Master}) {
        juce::TemporaryFile destination(juce::File::getCurrentWorkingDirectory().getChildFile("missing-clip.wav"));
        ExportOperation operation(fixture.processor, {kind, 0}, destination.getFile(),
                                  ExportDestinationPolicy::FailIfExists, true, Language::English);
        if (!expect(operation.start() == ExportFailure::None && operation.plan().clips.size() == 2
                        && operation.plan().clips.front().playback.hasPlayableSource()
                        && !operation.plan().clips.back().playback.hasPlayableSource(),
                    "export plan must retain both clips")) return false;
        const auto progress = operation.advance(false);
        if (!expect(progress.state == ExportOperationState::Failed
                        && progress.failure == ExportFailure::ContentUnavailable && !destination.getFile().exists(),
                    "missing playback source must fail export before writing")) return false;
    }
    return true;
}

bool testExportAbortsOnReadFailure()
{
    using namespace OpenTune;
    using namespace StandaloneMediaOperations;
    ProcessorFixture fixture;
    ContentKey key;
    if (!expect(insertExportAudio(fixture.processor, key), "insert readable export audio")) return false;
    auto beyondPcm = makePlacement(key.objectId, 1.0);
    beyondPcm.clipInSeconds = 1.0;
    if (!expect(fixture.processor.getStandaloneArrangement()->insertPlacement(0, beyondPcm),
                "insert second placement starting past native PCM")) return false;

    juce::TemporaryFile destination(juce::File::getCurrentWorkingDirectory().getChildFile("read-failure.wav"));
    juce::WaitableEvent written;
    ExportOperation operation(fixture.processor, {ExportKind::Track, 0}, destination.getFile(),
                              ExportDestinationPolicy::FailIfExists, true, Language::English);
    operation.setWakeCallback([&] { written.signal(); });
    if (!expect(operation.start() == ExportFailure::None
                    && operation.advance(false).state == ExportOperationState::Writing,
                "valid playback source must reach the WAV worker")) return false;
    written.wait();
    bool commitAttempted = false;
    const auto progress = operation.advance(false, [&] { commitAttempted = true; return true; });
    return expect(progress.state == ExportOperationState::Failed && progress.failure == ExportFailure::ContentUnavailable
                      && operation.error() == Loc::get(Language::English, "Placement audio is unavailable")
                      && !commitAttempted && !destination.getFile().exists(),
                  "zero-length read must abort the mix before WAV commit");
}

bool testImportErrorMessages()
{
    using namespace OpenTune;
    using namespace OpenTune::Loc::Keys;
    constexpr int maxTracks = OpenTuneAudioProcessor::MAX_TRACKS;
    const auto wildcard = AudioFormatRegistry::getImportWildcardFilter();
    if (!expect(wildcard.isNotEmpty(), "expected registered import formats")) return false;

    const struct {
        const char* reason;
        const char* key;
        juce::String argument;
    } cases[] = {
        {"track_capacity", kMaximumTrackCountReached, juce::String(maxTracks)},
        {"too_many_channels", kAudioImportPreprocessingFailed, {}},
        {"unsupported_format", kUnsupportedFileType, wildcard},
        {"file_not_found", kImportFileNotFound, {}},
        {"read_failed", kImportReadFailed, {}},
        {"import_failed", kAudioImportCommitFailed, {}},
        {"unknown_handle", kAudioImportCommitFailed, {}},
    };

    auto state = std::make_shared<LocalizationManager::LanguageState>();
    LocalizationManager::ScopedLanguageBinding binding(state);
    for (int index = 0; index < static_cast<int>(Language::Count); ++index) {
        const auto language = static_cast<Language>(index);
        state->language = language;
        for (const auto& test : cases) {
            const StandaloneMediaOperations::ImportError error{"", test.reason, "Private wire detail"};
            const auto message = importErrorMessage(error.reason, maxTracks);
            const auto pattern = Loc::get(language, test.key);
            if (message.isEmpty() || message != pattern.replace("{0}", test.argument)
                || message.contains("{0}") || message.contains(error.detail.c_str())
                || (test.argument.isNotEmpty() && !message.contains(test.argument))
                || (language != Language::English && pattern == Loc::get(Language::English, test.key))) {
                std::cerr << "Import message mismatch: " << test.reason << ", language " << index << '\n';
                return false;
            }
        }
    }
    return true;
}

bool testArrangementRevisionOwnership()
{
    bool ok = true;
    StandaloneArrangement arrangement;
    const auto structure0 = arrangement.getStructureRevision();
    const auto trackState0 = arrangement.getTrackStateRevision();

    // Insert bumps structure only and assigns a geometry revision.
    auto first = makePlacement(1, 1.0);
    auto second = makePlacement(2, 3.0);
    ok = check(arrangement.insertPlacement(0, first), "insert first") && ok;
    ok = check(arrangement.getStructureRevision() == structure0 + 1, "insert bumps structureRevision") && ok;
    ok = check(arrangement.getTrackStateRevision() == trackState0, "insert leaves trackStateRevision") && ok;
    ok = check(first.placementId != 0 && first.geometryRevision != 0, "insert assigns geometryRevision") && ok;
    ok = check(arrangement.insertPlacement(0, second), "insert second") && ok;
    ok = check(arrangement.getStructureRevision() == structure0 + 2, "second insert bumps structureRevision") && ok;
    ok = check(second.geometryRevision != first.geometryRevision, "each inserted placement gets a new geometryRevision") && ok;

    // Bulk insert bumps once and assigns each placement.
    auto bulkA = makePlacement(3, 5.0);
    auto bulkB = makePlacement(4, 6.0);
    const auto beforeBulk = arrangement.getStructureRevision();
    std::vector<StandaloneArrangement::Placement> bulk{bulkA, bulkB};
    ok = check(arrangement.insertPlacements(1, bulk), "bulk insert") && ok;
    ok = check(arrangement.getStructureRevision() == beforeBulk + 1, "bulk insert bumps structureRevision once") && ok;
    ok = check(bulk[0].geometryRevision != 0 && bulk[1].geometryRevision != 0
                   && bulk[0].geometryRevision != bulk[1].geometryRevision,
               "bulk insert assigns geometry revisions") && ok;

    // Track writes: no-op does not bump; change bumps trackState only.
    const auto trackState1 = arrangement.getTrackStateRevision();
    ok = check(arrangement.setTrackMuted(0, false), "mute no-op succeeds") && ok;
    ok = check(arrangement.getTrackStateRevision() == trackState1, "no-op mute leaves revision") && ok;
    ok = check(arrangement.setTrackMuted(0, true), "mute change") && ok;
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 1, "mute bumps trackStateRevision") && ok;
    ok = check(arrangement.setTrackMuted(0, true), "mute same value") && ok;
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 1, "repeated mute does not bump") && ok;
    ok = check(arrangement.setTrackSolo(0, true), "solo change") && ok;
    ok = check(arrangement.setTrackSolo(0, true), "solo same value") && ok;
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 2, "solo bumps once") && ok;
    ok = check(arrangement.setTrackVolume(0, 0.5), "volume change") && ok;
    ok = check(arrangement.setTrackVolume(0, 0.5), "volume same value") && ok;
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 3, "volume clamps compare") && ok;
    ok = check(arrangement.setTrackVolume(0, -1.0), "volume clamps to zero") && ok;
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 4, "clamped volume change bumps") && ok;
    ok = check(arrangement.setTrackVolume(0, -5.0), "volume clamp no-op") && ok;
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 4, "same clamped volume does not bump") && ok;
    ok = check(arrangement.setTrackColour(0, juce::Colour(0xff112233)), "colour change") && ok;
    ok = check(arrangement.setTrackColour(0, juce::Colour(0xff112233)), "colour same value") && ok;
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 5, "colour bumps once") && ok;
    const auto structureAfterTracks = arrangement.getStructureRevision();
    const auto visibleBefore = arrangement.getVisibleTrackCount();
    arrangement.setVisibleTrackCount(visibleBefore + 1);
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 6, "visible count change bumps trackState") && ok;
    arrangement.setVisibleTrackCount(visibleBefore + 1);
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 6, "same visible count does not bump") && ok;
    arrangement.setVisibleTrackCount(visibleBefore);
    ok = check(arrangement.getTrackStateRevision() == trackState1 + 7, "visible count restore bumps") && ok;
    ok = check(arrangement.getStructureRevision() == structureAfterTracks, "visible count leaves structureRevision") && ok;

    // Delete bumps structure; rejected delete does not.
    const auto structureBeforeDelete = arrangement.getStructureRevision();
    ok = check(!arrangement.deletePlacementById(0, 999999), "unknown delete fails") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeDelete, "failed delete does not bump") && ok;
    const auto secondId = second.placementId;
    ok = check(arrangement.deletePlacementById(0, secondId), "delete second") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeDelete + 1, "delete bumps structureRevision") && ok;

    // Moves: Unchanged does not bump; Applied bumps structure and reassigns geometry for moved placements only.
    StandaloneArrangement::Placement firstBefore;
    StandaloneArrangement::Placement bulkBefore;
    ok = check(arrangement.getPlacementById(0, first.placementId, firstBefore), "read first") && ok;
    ok = check(arrangement.getPlacementById(1, bulk[0].placementId, bulkBefore), "read bulk") && ok;
    const auto structureBeforeMove = arrangement.getStructureRevision();
    ok = check(arrangement.applyPlacementMoves({{0, 0, first.placementId, firstBefore.timelineStartSeconds}})
                   == StandaloneArrangement::PlacementMoveResult::Unchanged,
               "same position move is Unchanged") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeMove, "Unchanged move does not bump") && ok;
    ok = check(arrangement.applyPlacementMoves({{0, 0, first.placementId, 4.0}})
                   == StandaloneArrangement::PlacementMoveResult::Applied,
               "move applies") && ok;
    StandaloneArrangement::Placement firstMoved;
    StandaloneArrangement::Placement bulkAfterMove;
    ok = check(arrangement.getPlacementById(0, first.placementId, firstMoved), "read moved") && ok;
    ok = check(arrangement.getPlacementById(1, bulk[0].placementId, bulkAfterMove), "read untouched") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeMove + 1, "move bumps structureRevision") && ok;
    ok = check(firstMoved.geometryRevision != firstBefore.geometryRevision, "move reassigns geometryRevision") && ok;
    ok = check(bulkAfterMove.geometryRevision == bulkBefore.geometryRevision, "move leaves untouched geometryRevision") && ok;

    // Gain: structure only, clamped compare.
    const auto structureBeforeGain = arrangement.getStructureRevision();
    ok = check(arrangement.setPlacementGain(0, first.placementId, 1.0f), "gain same value") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeGain, "same gain does not bump") && ok;
    ok = check(arrangement.setPlacementGain(0, first.placementId, 0.5f), "gain change") && ok;
    StandaloneArrangement::Placement firstAfterGain;
    ok = check(arrangement.getPlacementById(0, first.placementId, firstAfterGain), "read gain") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeGain + 1, "gain bumps structureRevision") && ok;
    ok = check(firstAfterGain.geometryRevision == firstMoved.geometryRevision, "gain leaves geometryRevision") && ok;
    ok = check(arrangement.setPlacementGain(0, first.placementId, 0.5f), "gain no-op") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeGain + 1, "no-op gain does not bump") && ok;

    // Fade: structure only, idempotent no-op.
    const auto structureBeforeFade = arrangement.getStructureRevision();
    ok = check(arrangement.setPlacementFade(0, first.placementId, 0.1, 0.2), "fade change") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeFade + 1, "fade bumps structureRevision") && ok;
    ok = check(arrangement.setPlacementFade(0, first.placementId, 0.1, 0.2), "fade no-op") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeFade + 1, "no-op fade does not bump") && ok;
    StandaloneArrangement::Placement firstAfterFade;
    ok = check(arrangement.getPlacementById(0, first.placementId, firstAfterFade), "read fade") && ok;
    ok = check(firstAfterFade.geometryRevision == firstMoved.geometryRevision, "fade leaves geometryRevision") && ok;

    // Trim: geometry change reassigns geometryRevision and bumps structure; no-op does not.
    const auto structureBeforeTrim = arrangement.getStructureRevision();
    ok = check(arrangement.setPlacementTrim(0, first.placementId, firstAfterFade.clipInSeconds,
                                            firstAfterFade.durationSeconds),
               "trim no-op") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeTrim, "no-op trim does not bump") && ok;
    ok = check(arrangement.setPlacementTrim(0, first.placementId, 0.2, 1.5), "trim change") && ok;
    StandaloneArrangement::Placement firstAfterTrim;
    ok = check(arrangement.getPlacementById(0, first.placementId, firstAfterTrim), "read trim") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeTrim + 1, "trim bumps structureRevision") && ok;
    ok = check(firstAfterTrim.geometryRevision != firstAfterFade.geometryRevision,
               "trim reassigns geometryRevision") && ok;
    ok = check(arrangement.setPlacementTrim(0, first.placementId, 0.2, 1.5), "trim same values") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeTrim + 1, "same trim does not bump") && ok;

    // TrimAndTimelineStart: no-op does not bump; geometry change reassigns geometryRevision.
    const auto structureBeforeTrimStart = arrangement.getStructureRevision();
    ok = check(arrangement.setPlacementTrimAndTimelineStart(0, first.placementId, 0.2, 1.5,
                                                            firstAfterTrim.timelineStartSeconds),
               "trim+start no-op") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeTrimStart, "no-op trim+start does not bump") && ok;
    ok = check(arrangement.setPlacementTrimAndTimelineStart(0, first.placementId, 0.2, 1.5,
                                                            firstAfterTrim.timelineStartSeconds + 1.0),
               "trim+start change") && ok;
    StandaloneArrangement::Placement firstAfterStart;
    ok = check(arrangement.getPlacementById(0, first.placementId, firstAfterStart), "read trim+start") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeTrimStart + 1,
               "trim+start bumps structureRevision") && ok;
    ok = check(firstAfterStart.geometryRevision != firstAfterTrim.geometryRevision,
               "trim+start reassigns geometryRevision") && ok;

    // TrimState: fade-only change bumps structure but keeps geometry; geometry change reassigns geometry.
    const auto structureBeforeState = arrangement.getStructureRevision();
    ok = check(arrangement.setPlacementTrimState(0, first.placementId, firstAfterStart.clipInSeconds,
                                                 firstAfterStart.durationSeconds,
                                                 firstAfterStart.timelineStartSeconds,
                                                 firstAfterStart.fadeInDuration,
                                                 firstAfterStart.fadeOutDuration),
               "trimState no-op") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeState, "no-op trimState does not bump") && ok;
    ok = check(arrangement.setPlacementTrimState(0, first.placementId, firstAfterStart.clipInSeconds,
                                                 firstAfterStart.durationSeconds,
                                                 firstAfterStart.timelineStartSeconds,
                                                 firstAfterStart.fadeInDuration + 0.05,
                                                 firstAfterStart.fadeOutDuration),
               "trimState fade change") && ok;
    StandaloneArrangement::Placement firstAfterFadeState;
    ok = check(arrangement.getPlacementById(0, first.placementId, firstAfterFadeState), "read fadeState") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeState + 1,
               "fade-only trimState bumps structureRevision") && ok;
    ok = check(firstAfterFadeState.geometryRevision == firstAfterStart.geometryRevision,
               "fade-only trimState keeps geometryRevision") && ok;
    ok = check(arrangement.setPlacementTrimState(0, first.placementId, firstAfterFadeState.clipInSeconds + 0.1,
                                                 firstAfterFadeState.durationSeconds,
                                                 firstAfterFadeState.timelineStartSeconds,
                                                 firstAfterFadeState.fadeInDuration,
                                                 firstAfterFadeState.fadeOutDuration),
               "trimState geometry change") && ok;
    StandaloneArrangement::Placement firstAfterGeometryState;
    ok = check(arrangement.getPlacementById(0, first.placementId, firstAfterGeometryState),
               "read geometryState") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeState + 2,
               "geometry trimState bumps structureRevision") && ok;
    ok = check(firstAfterGeometryState.geometryRevision != firstAfterFadeState.geometryRevision,
               "geometry trimState reassigns geometryRevision") && ok;

    // Retire/revive bump structure and keep geometryRevision.
    const auto structureBeforeRetire = arrangement.getStructureRevision();
    ok = check(arrangement.retirePlacement(0, first.placementId), "retire") && ok;
    ok = check(!arrangement.retirePlacement(0, first.placementId), "repeated retire rejected") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeRetire + 1, "retire bumps structureRevision") && ok;
    ok = check(arrangement.revivePlacement(0, first.placementId), "revive") && ok;
    ok = check(arrangement.getStructureRevision() == structureBeforeRetire + 2, "revive bumps structureRevision") && ok;
    StandaloneArrangement::Placement revived;
    ok = check(arrangement.getPlacementById(0, first.placementId, revived), "read revived") && ok;
    ok = check(revived.geometryRevision == firstAfterGeometryState.geometryRevision,
               "retire/revive keep geometryRevision") && ok;

    // Remove track and shift bumps structure and trackState and reassigns geometry of shifted placements.
    StandaloneArrangement nested;
    auto a = makePlacement(7, 1.0);
    auto b = makePlacement(8, 2.0);
    ok = check(nested.insertPlacement(0, a) && nested.insertPlacement(1, b), "nested inserts") && ok;
    StandaloneArrangement::Placement bBefore;
    ok = check(nested.getPlacementById(1, b.placementId, bBefore), "read b") && ok;
    const auto nestedStructure = nested.getStructureRevision();
    const auto nestedTrackState = nested.getTrackStateRevision();
    ok = check(!nested.removeTrackAndShift(1, 1), "invalid visibleCount rejected") && ok;
    ok = check(nested.removeTrackAndShift(0, 2), "remove track and shift") && ok;
    StandaloneArrangement::Placement bShifted;
    ok = check(nested.getPlacementById(0, b.placementId, bShifted), "b shifted to track 0") && ok;
    ok = check(nested.getStructureRevision() == nestedStructure + 1, "removeTrackAndShift bumps structureRevision") && ok;
    ok = check(nested.getTrackStateRevision() == nestedTrackState + 1, "removeTrackAndShift bumps trackStateRevision") && ok;
    ok = check(bShifted.geometryRevision != bBefore.geometryRevision, "shift reassigns geometryRevision") && ok;

    // Clear bumps both revisions unconditionally.
    const auto clearStructure = nested.getStructureRevision();
    const auto clearTrackState = nested.getTrackStateRevision();
    nested.clear();
    ok = check(nested.getStructureRevision() == clearStructure + 1, "clear bumps structureRevision") && ok;
    ok = check(nested.getTrackStateRevision() == clearTrackState + 1, "clear bumps trackStateRevision") && ok;
    return ok;
}

bool testRetryOriginalF0DispatchesStandaloneRefresh()
{
    using namespace OpenTune;
    ProcessorFixture fixture;
    auto& processor = fixture.processor;

    const ContentKey invalid;
    if (!expect(!processor.retryOriginalF0(invalid),
                "retryOriginalF0 must reject an invalid content key")) return false;

    auto* repository = processor.getStandaloneContentRepository();
    if (!expect(repository != nullptr, "standalone content repository is available")) return false;
    const auto key = repository->createClip();
    auto* content = repository->findClip(key);
    if (!expect(content != nullptr, "created standalone clip exists")) return false;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 4410);
    audio->clear();
    content->applyAudioBuffer(audio, 44100.0);
    content->applyOriginalF0State(OriginalF0State::Failed);

    auto& extraction = PluginProcessorARALifecycleTestAccess::extraction(processor);
    juce::WaitableEvent fenceStarted;
    juce::WaitableEvent releaseFence;
    const auto fence = extraction.submit(
        { { DomainKind::StandaloneClip, 999, 0 } },
        [&](const auto&) {
            fenceStarted.signal();
            releaseFence.wait();
            return F0ExtractionService::Result{};
        },
        [](F0ExtractionService::Result&&) {});
    if (!expect(fence == F0ExtractionService::SubmitResult::Accepted,
                "enqueue F0 worker fence before retry")) return false;
    fenceStarted.wait();

    const bool retried = processor.retryOriginalF0(key);
    const auto snapshot = processor.getContentSnapshot(key);
    const bool extracting = snapshot && snapshot->originalF0State == OriginalF0State::Extracting;
    extraction.cancel(F0RequestKey{key});
    releaseFence.signal();

    if (!expect(retried, "retryOriginalF0 must dispatch the standalone refresh path")) return false;
    return expect(extracting, "retryOriginalF0 must enter Extracting synchronously");
}

} // namespace

int main()
{
    bool passed = testImportErrorMessages()
        && testArrangementRevisionOwnership()
        && testMissingMediaRoundTrip()
        && testImmutableProjectMedia()
        && testImportFileErrors()
        && testExportRejectsUnavailableClip()
        && testExportAbortsOnReadFailure()
        && testProjectPersistenceRejectsInvalidTimeSignatures()
        && testAppliedMovePublishesOnce()
        && testRejectedMoveIsAtomic()
        && testUnchangedMoveDoesNotPublish()
        && testMoveRevealsTheTargetTrack()
        && testTrackVolumeUsesSharedBounds()
        && testPlaybackBorrowRetainsOldViewAndCollectsLatest()
        && testMixChangesReusePlaybackGeometry()
        && testSelectionSnapshotFollowsTrackIdentityAfterDelete()
        && testTrackDeletionReconcilesPlacementHistory()
        && testDeletedMoveSourceClipsGainHistory()
        && testMoveHistorySurvivesSweepAcrossUndoRedoCursor()
        && testDeleteRevivalRetainsPriorGainHistory()
        && testSplitMergeHistorySurvivesBothReplayDirections()
        && testDisjointWritesPreserveContextFrames()
        && testNoteCorrectionUsesStoredVibratoParameters()
        && testSegmentSnapshotsFollowOwningNote()
        && testProtectedNeighborUsesRealSecondBoundary()
        && testRegenerateKeepsInteriorShortNote()
        && testShortNoteDeleteKeepsNeighborFrames()
        && testSnapAppliesExplicitParametersToStoredFields()
        && testSnapKeepsSentinelFields()
        && testSnapSentinelGatesAuthoredFramesViaProductionEntry()
        && testSnapRecomputesEvenWhenStoredFieldsMatch()
        && testNoteBasedCorrectionDraftTransaction()
        && testProjectPersistenceReferenceFeaturesProducerVocabulary()
        && testProjectAnalysisFileAndSessionRoundTrip()
        && testProjectPersistencePitchOriginRoundTrip()
        && testProjectPersistenceLegacyPitchShiftBaseF0Migration()
        && testProjectSwitchDropsQueuedF0Completion()
        && testRetryOriginalF0DispatchesStandaloneRefresh();
    if (!passed)
        std::cerr << "StandaloneArrangementMoveTests failed\n";
    return passed ? 0 : 1;
}
