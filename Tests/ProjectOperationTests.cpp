// SPDX-License-Identifier: AGPL-3.0-or-later
#include "TestAssert.h"
#include "ProcessorFixture.h"

#include "Utils/AppPreferences.h"
#include "Utils/ContentAnalysisState.h"
#include "Utils/ProjectPersistence.h"
#include "Utils/ProjectSession.h"
#include "Utils/SilentGapDetector.h"
#include "Standalone/ProjectOperation.h"
#include "StandaloneArrangement.h"
#include "Content/ContentKey.h"
#include "Content/StandaloneContentRepository.h"

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_core/juce_core.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace OpenTune;
using namespace OpenTune::TestSupport;

// ---------------------------------------------------------------------------
// Fixtures
// ---------------------------------------------------------------------------

struct TempDirectory
{
    TempDirectory()
        : directory(juce::File::getCurrentWorkingDirectory()
                        .getChildFile("OpenTuneProjectOperation-" + juce::Uuid().toString()))
    {
        directory.createDirectory();
    }

    ~TempDirectory() { directory.deleteRecursively(); }

    juce::File directory;
};

AppPreferences::StorageOptions makePreferencesOptions(const juce::File& directory)
{
    AppPreferences::StorageOptions options;
    options.applicationName = "OpenTuneProjectOperationTests";
    options.settingsDirectory = directory;
    options.fileName = "app-preferences.settings";
    return options;
}

struct ProjectEnvironment
{
    ProcessorFixture fixture;
    TempDirectory temp;
    AppPreferences preferences;
    ProjectSession session;

    ProjectEnvironment()
        : preferences(makePreferencesOptions(temp.directory))
        , session(fixture.processor, preferences)
    {
    }
};

/**
 * Single-thread pool whose only thread is occupied by a gate job until open() is called. Any operation job
 * queued in the meantime cannot run, which makes the "running / pending" states deterministic without sleeps.
 */
class SingleWorkerPool
{
public:
    SingleWorkerPool()
    {
        pool_.addJob([this] {
            std::unique_lock<std::mutex> lock(mutex_);
            held_ = true;
            condition_.notify_all();
            condition_.wait(lock, [this] { return opened_; });
        });

        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [this] { return held_; });
    }

    ~SingleWorkerPool() { open(); }

    juce::ThreadPool& pool() noexcept { return pool_; }

    void open()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            opened_ = true;
        }
        condition_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool held_ = false;
    bool opened_ = false;
    juce::ThreadPool pool_{1};
};

/** Event counter used to wait for the worker's wake callback. The timeout only protects against deadlock. */
struct WakeSignal
{
    void signal()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++count;
        condition.notify_all();
    }

    bool waitFor(int expected)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return condition.wait_for(lock, std::chrono::seconds(30),
                                  [this, expected] { return count >= expected; });
    }

    std::mutex mutex;
    std::condition_variable condition;
    int count = 0;
};

struct ResultLog
{
    int calls = 0;
    ProjectOperation::Result last;
};

struct SaveCompletion
{
    int settleCalls = 0;
    ResultLog log;
    ProjectOperation::Advance advanceResult = ProjectOperation::Advance::Pending;
};

struct OpenCompletion
{
    ProjectOperation::OpenAdmission admission;
    int settleCalls = 0;
    ResultLog log;
    ProjectOperation::Advance advanceResult = ProjectOperation::Advance::Pending;
};

/**
 * Drives one prepared save operation on the calling (message) thread: wait for the worker's wake, advance,
 * and commit only when the worker succeeded (advance returned Ready). Used where intermediate states do not
 * need to be inspected.
 */
SaveCompletion executeSaveOperation(ProjectSession& session, juce::ThreadPool& pool,
                                    const ProjectOperation::SaveRequest& request)
{
    SaveCompletion completion;
    auto wakes = std::make_shared<WakeSignal>();
    auto operation = std::make_shared<ProjectOperation>(
        session, pool, [&completion] { ++completion.settleCalls; });
    operation->prepareSave(request);
    operation->begin([wakes] { wakes->signal(); },
                     [&completion](const ProjectOperation::Result& result) {
                         ++completion.log.calls;
                         completion.log.last = result;
                     });
    if (!wakes->waitFor(1))
        return completion;
    completion.advanceResult = operation->advance();
    if (completion.log.calls == 0)
        operation->commit();
    return completion;
}

OpenCompletion executeOpenOperation(ProjectSession& session, juce::ThreadPool& pool,
                                    const juce::File& file, bool discardUnsaved)
{
    OpenCompletion completion;
    auto wakes = std::make_shared<WakeSignal>();
    auto operation = std::make_shared<ProjectOperation>(
        session, pool, [&completion] { ++completion.settleCalls; });
    completion.admission = operation->prepareOpen({file, discardUnsaved});
    operation->begin([wakes] { wakes->signal(); },
                     [&completion](const ProjectOperation::Result& result) {
                         ++completion.log.calls;
                         completion.log.last = result;
                     });
    if (!wakes->waitFor(1))
        return completion;
    completion.advanceResult = operation->advance();
    if (completion.log.calls == 0)
        operation->commit();
    return completion;
}

ProjectOperation::SaveRequest makeSaveRequest(const juce::File& target,
                                              ProjectSession::SaveTask::Mode mode = ProjectSession::SaveTask::Mode::Save,
                                              ProjectSession::SavePolicy policy = ProjectSession::SavePolicy::Replace)
{
    ProjectOperation::SaveRequest request;
    request.target = target;
    request.mode = mode;
    request.policy = policy;
    return request;
}

/** Saves the current session state to target through a real ProjectOperation and reports whether it committed. */
bool saveProject(ProjectSession& session, juce::ThreadPool& pool, const juce::File& target)
{
    const auto completion = executeSaveOperation(session, pool, makeSaveRequest(target));
    return completion.log.calls == 1
        && completion.log.last.outcome == ProjectOperation::Outcome::Succeeded
        && completion.log.last.phase == ProjectOperation::Phase::Commit
        && session.hasProjectPath()
        && session.getCurrentProjectFile() == target
        && !session.isDirty();
}

bool insertClipPlacement(OpenTuneAudioProcessor& processor, int trackId, double startSeconds,
                         StandaloneArrangement::Placement* inserted = nullptr)
{
    auto* arrangement = processor.getStandaloneArrangement();
    auto* repository = processor.getStandaloneContentRepository();
    if (arrangement == nullptr || repository == nullptr)
        return false;
    const auto key = repository->createClip();
    if (!key.isValid())
        return false;

    StandaloneArrangement::Placement placement;
    placement.contentKey = key;
    placement.timelineStartSeconds = startSeconds;
    placement.durationSeconds = 2.0;
    placement.name = "test-clip";
    if (!arrangement->insertPlacement(trackId, placement))
        return false;
    if (inserted != nullptr)
        *inserted = placement;
    return true;
}

int placementCount(const ProjectSnapshot& snapshot)
{
    int count = 0;
    for (const auto& track : snapshot.tracks)
        count += static_cast<int>(track.placements.size());
    return count;
}

bool writeMonoWav(const juce::File& file, int numSamples = 4410)
{
    const auto parent = file.getParentDirectory();
    if (!parent.isDirectory() && !parent.createDirectory().wasOk())
        return false;

    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> stream = file.createOutputStream();
    if (stream == nullptr)
        return false;
    auto writer = wav.createWriterFor(stream, juce::AudioFormatWriterOptions{}
                                                  .withSampleRate(44100.0)
                                                  .withNumChannels(1)
                                                  .withBitsPerSample(16));
    if (writer == nullptr)
        return false;

    juce::AudioBuffer<float> audio(1, numSamples);
    audio.clear();
    audio.setSample(0, numSamples - 1, 0.25f);
    return writer->writeFromAudioSampleBuffer(audio, 0, audio.getNumSamples());
}

/** Target project for open tests: one loadable WAV source/clip/placement and one missing source/clip/placement. */
ProjectSnapshot makeOpenProject(const juce::String& projectName,
                                const juce::String& loadedRelativeMediaPath,
                                const juce::String& missingRelativeMediaPath,
                                const juce::String& missingOriginalImportPath)
{
    ProjectSnapshot project;
    project.header.projectName = projectName;
    project.settings.selectedTrackId = 0;
    project.settings.visibleTrackCount = 2;

    auto& loadedSource = project.sources.emplace_back();
    loadedSource.sourceId = 7;
    loadedSource.displayName = "loaded.wav";
    loadedSource.originalImportPath = loadedRelativeMediaPath;
    loadedSource.relativeMediaPath = loadedRelativeMediaPath;

    auto& missingSource = project.sources.emplace_back();
    missingSource.sourceId = 8;
    missingSource.displayName = "missing.wav";
    missingSource.originalImportPath = missingOriginalImportPath;
    missingSource.relativeMediaPath = missingRelativeMediaPath;

    const ContentKey loadedKey{DomainKind::StandaloneClip, 11, 0};
    auto& loadedContent = project.contents.emplace_back();
    loadedContent.contentKey = loadedKey;
    loadedContent.sourceId = 7;
    loadedContent.sourceWindow = SourceWindow{7, {}, 0.0, 0.1};
    loadedContent.originalF0State = static_cast<uint8_t>(OriginalF0State::Ready);
    auto& analysis = loadedContent.pitchAnalysis.emplace();
    analysis.hopSize = 256;
    analysis.sampleRate = 22050.0;
    analysis.originalF0 = {0.0f, 201.0f, 202.0f, 203.0f, 0.0f, 0.0f, 206.0f, 207.0f, 208.0f, 209.0f};
    analysis.originalEnergy = {0.0f, 0.1f, 0.2f, 0.3f, 0.0f, 0.0f, 0.6f, 0.7f, 0.8f, 0.9f};

    const ContentKey missingKey{DomainKind::StandaloneClip, 12, 0};
    auto& missingContent = project.contents.emplace_back();
    missingContent.contentKey = missingKey;
    missingContent.sourceId = 8;
    missingContent.sourceWindow = SourceWindow{8, {}, 0.0, 0.1};

    auto& track = project.tracks.emplace_back();
    track.trackId = 0;

    auto& keptPlacement = track.placements.emplace_back();
    keptPlacement.placementId = 21;
    keptPlacement.contentKey = loadedKey;
    keptPlacement.timelineStartSeconds = 0.0;
    keptPlacement.timelineDurationSeconds = 0.1;
    keptPlacement.name = "kept";

    auto& droppedPlacement = track.placements.emplace_back();
    droppedPlacement.placementId = 22;
    droppedPlacement.contentKey = missingKey;
    droppedPlacement.timelineStartSeconds = 0.5;
    droppedPlacement.timelineDurationSeconds = 0.1;
    droppedPlacement.name = "dropped";

    return project;
}

bool writeSignalThenSilenceWav(const juce::File& file, int numSamples, int loudSamples)
{
    const auto parent = file.getParentDirectory();
    if (!parent.isDirectory() && !parent.createDirectory().wasOk())
        return false;

    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> stream = file.createOutputStream();
    if (stream == nullptr)
        return false;
    auto writer = wav.createWriterFor(stream, juce::AudioFormatWriterOptions{}
                                                  .withSampleRate(44100.0)
                                                  .withNumChannels(1)
                                                  .withBitsPerSample(16));
    if (writer == nullptr)
        return false;

    juce::AudioBuffer<float> audio(1, numSamples);
    audio.clear();
    auto* pcm = audio.getWritePointer(0);
    for (int i = 0; i < loudSamples; ++i)
        pcm[i] = i % 2 == 0 ? 0.5f : -0.5f;
    return writer->writeFromAudioSampleBuffer(audio, 0, audio.getNumSamples());
}

// ---------------------------------------------------------------------------
// 1b. Open: background conversion and silent-gap detection; archived analysis is reused
// ---------------------------------------------------------------------------

void testOpenPreparesAudioAndSilentGapsInWorker()
{
    ProjectEnvironment env;
    juce::ThreadPool pool(1);
    ProjectSession& session = env.session;
    auto& processor = env.fixture.processor;
    const auto temp = env.temp.directory;
    const auto wavFile = temp.getChildFile("prepared_Media").getChildFile("1.wav");
    if (!check(writeSignalThenSilenceWav(wavFile, 4410, 1764), "write a signal-then-silence WAV"))
        return;

    const auto makeProject = [](const char* name,
                                const std::vector<ProjectContentEntry::SilentGapEntry>& archivedGaps,
                                const ContentKey& key) {
        ProjectSnapshot project;
        project.header.projectName = name;
        auto& source = project.sources.emplace_back();
        source.sourceId = 1;
        source.displayName = "1.wav";
        source.originalImportPath = "prepared_Media/1.wav";
        source.relativeMediaPath = "prepared_Media/1.wav";
        auto& content = project.contents.emplace_back();
        content.contentKey = key;
        content.sourceId = 1;
        content.sourceWindow = SourceWindow{1, {}, 0.0, 0.1};
        content.silentGaps = archivedGaps;
        // 非空存档即 v3–v9 语义下的“已完成分析”。
        content.silentGapsAnalyzed = !archivedGaps.empty();
        auto& track = project.tracks.emplace_back();
        track.trackId = 0;
        auto& placement = track.placements.emplace_back();
        placement.placementId = 1;
        placement.contentKey = key;
        placement.timelineDurationSeconds = 0.1;
        return project;
    };

    // No archived analysis: the background prepare computes gaps on the canonical clip audio.
    const ContentKey computedKey{DomainKind::StandaloneClip, 21, 0};
    const auto noAnalysisFile = temp.getChildFile("no-analysis.otproj");
    if (!check(ProjectPersistence().writeProjectFile(makeProject("NoAnalysis", {}, computedKey), noAnalysisFile),
               "write a project without archived silent gaps"))
        return;
    const auto prepared = ProjectSession::prepareOpen(noAnalysisFile, Language::English);
    if (!check(prepared.ok() && prepared.value().sources.size() == 1,
               "prepareOpen converts the source in the background stage"))
        return;
    const auto expected = SilentGapDetector::detectAllGapsAdaptive(
        *prepared.value().sources.front().preparedImport.canonicalAudioBuffer);
    if (!check(!expected.empty(), "the fixture audio produces at least one silent gap"))
        return;
    const auto& preparedGaps = prepared.value().snapshot.contents.front().silentGaps;
    if (check(preparedGaps.size() == expected.size(), "prepareOpen stores the detected silent gaps")) {
        for (size_t i = 0; i < preparedGaps.size(); ++i)
            check(preparedGaps[i].startSample == expected[i].startSample
                      && preparedGaps[i].endSampleExclusive == expected[i].endSampleExclusive
                      && preparedGaps[i].minLevel_dB == expected[i].minLevel_dB,
                  "background silent gaps equal the synchronous detector result");
    }

    const auto noAnalysisOpen = executeOpenOperation(session, pool, noAnalysisFile, false);
    if (!check(noAnalysisOpen.log.calls == 1
                   && noAnalysisOpen.log.last.outcome == ProjectOperation::Outcome::Succeeded,
               "opening the project without analysis succeeds"))
        return;
    const auto computedSnap = processor.getContentSnapshot(computedKey);
    if (!check(computedSnap != nullptr && !computedSnap->silentGaps.empty(),
               "opened content carries the background-detected silent gaps"))
        return;
    check(computedSnap->silentGaps == SilentGapDetector::detectAllGapsAdaptive(*computedSnap->audioBuffer),
          "committed silent gaps equal the detector result on the restored audio");

    // Archived analysis: prepared snapshot keeps it verbatim and commit installs exactly those gaps.
    const ContentKey archivedKey{DomainKind::StandaloneClip, 22, 0};
    const std::vector<ProjectContentEntry::SilentGapEntry> archivedGaps{{10, 20, -77.5f}, {100, 4000, -88.25f}};
    const auto archivedFile = temp.getChildFile("archived-analysis.otproj");
    if (!check(ProjectPersistence().writeProjectFile(makeProject("Archived", archivedGaps, archivedKey), archivedFile),
               "write a project with archived silent gaps"))
        return;
    const auto archivedPrepared = ProjectSession::prepareOpen(archivedFile, Language::English);
    if (!check(archivedPrepared.ok(), "prepareOpen with archived analysis succeeds"))
        return;
    const auto& archivedPreparedGaps = archivedPrepared.value().snapshot.contents.front().silentGaps;
    if (check(archivedPreparedGaps.size() == archivedGaps.size(), "archived silent gap count is preserved")) {
        for (size_t i = 0; i < archivedGaps.size(); ++i)
            check(archivedPreparedGaps[i].startSample == archivedGaps[i].startSample
                      && archivedPreparedGaps[i].endSampleExclusive == archivedGaps[i].endSampleExclusive
                      && archivedPreparedGaps[i].minLevel_dB == archivedGaps[i].minLevel_dB,
                  "prepareOpen does not recompute or replace archived silent gaps");
    }

    const auto archivedOpen = executeOpenOperation(session, pool, archivedFile, true);
    if (!check(archivedOpen.log.calls == 1
                   && archivedOpen.log.last.outcome == ProjectOperation::Outcome::Succeeded,
               "opening the project with archived analysis succeeds"))
        return;
    const auto archivedSnap = processor.getContentSnapshot(archivedKey);
    if (!check(archivedSnap != nullptr && archivedSnap->silentGaps.size() == archivedGaps.size(),
               "opened content carries the archived silent gaps"))
        return;
    for (size_t i = 0; i < archivedGaps.size(); ++i)
        check(archivedSnap->silentGaps[i].startSample == archivedGaps[i].startSample
                  && archivedSnap->silentGaps[i].endSampleExclusive == archivedGaps[i].endSampleExclusive
                  && archivedSnap->silentGaps[i].minLevel_dB == archivedGaps[i].minLevel_dB,
              "committed silent gaps equal the archived analysis");
}

// ---------------------------------------------------------------------------
// 1c. Silent-gap analysis completion truth across project formats (v9 -> v10)
// ---------------------------------------------------------------------------

void testSilentGapAnalysisCompletionAcrossProjectFormats()
{
    ProjectEnvironment env;
    juce::ThreadPool pool(1);
    ProjectSession& session = env.session;
    auto& processor = env.fixture.processor;
    const auto temp = env.temp.directory;

    const auto wavFile = temp.getChildFile("completion_Media").getChildFile("1.wav");
    if (!check(writeSignalThenSilenceWav(wavFile, 4410, 1764), "write completion fixture WAV"))
        return;

    const auto makeProject = [&wavFile](const char* name,
                                        const std::vector<ProjectContentEntry::SilentGapEntry>& gaps,
                                        bool analyzed,
                                        const ContentKey& key) {
        ProjectSnapshot project;
        project.header.projectName = name;
        auto& source = project.sources.emplace_back();
        source.sourceId = 1;
        source.displayName = "1.wav";
        source.originalImportPath = wavFile.getFullPathName();
        source.relativeMediaPath = "completion_Media/1.wav";
        auto& content = project.contents.emplace_back();
        content.contentKey = key;
        content.sourceId = 1;
        content.sourceWindow = SourceWindow{1, {}, 0.0, 0.1};
        content.silentGaps = gaps;
        content.silentGapsAnalyzed = analyzed;
        auto& track = project.tracks.emplace_back();
        track.trackId = 0;
        auto& placement = track.placements.emplace_back();
        placement.placementId = 1;
        placement.contentKey = key;
        placement.timelineDurationSeconds = 0.1;
        return project;
    };

    // 旧版本工程形态：版本号 < 10，SilentGaps 节点按旧写法（零静音段不写节点，
    // 非空节点不带 analyzed 属性）。
    const auto writeLegacy = [](ProjectSnapshot project, int version, bool keepSilentGapsNode,
                                const juce::File& file) {
        ProjectPersistence persistence;
        auto tree = persistence.toValueTree(project);
        tree.setProperty(ProjectPersistence::kProjectFormatVersionAttr, version, nullptr);
        auto contentNode = tree.getChildWithName("Contents").getChildWithName("Content");
        auto gapsNode = contentNode.getChildWithName("SilentGaps");
        if (!keepSilentGapsNode)
            contentNode.removeChild(gapsNode, nullptr);
        else
            gapsNode.removeProperty("analyzed", nullptr);
        auto xml = tree.createXml();
        return xml != nullptr && xml->writeToFile(file, {});
    };

    // (a) v9 zero-gap project without a SilentGaps node: detection runs once, result is
    // marked complete, resaving writes format v10 with the marker.
    const ContentKey v9ZeroKey{DomainKind::StandaloneClip, 31, 0};
    const auto v9ZeroFile = temp.getChildFile("v9-zero-gaps.otproj");
    if (!check(writeLegacy(makeProject("V9Zero", {}, false, v9ZeroKey), 9, false, v9ZeroFile),
               "write a v9 project without a SilentGaps node"))
        return;
    const auto v9Prepared = ProjectSession::prepareOpen(v9ZeroFile, Language::English);
    if (!check(v9Prepared.ok() && v9Prepared.value().sources.size() == 1,
               "prepareOpen of the v9 zero-gap project succeeds"))
        return;
    const auto expected = SilentGapDetector::detectAllGapsAdaptive(
        *v9Prepared.value().sources.front().preparedImport.canonicalAudioBuffer);
    if (!check(!expected.empty(), "the fixture audio produces at least one silent gap"))
        return;
    {
        const auto& preparedContent = v9Prepared.value().snapshot.contents.front();
        if (check(preparedContent.silentGapsAnalyzed
                      && preparedContent.silentGaps.size() == expected.size(),
                  "v9 zero-gap project detects gaps once and marks analysis complete")) {
            for (size_t i = 0; i < expected.size(); ++i)
                check(preparedContent.silentGaps[i].startSample == expected[i].startSample
                          && preparedContent.silentGaps[i].endSampleExclusive == expected[i].endSampleExclusive
                          && preparedContent.silentGaps[i].minLevel_dB == expected[i].minLevel_dB,
                      "v9 zero-gap detection equals the synchronous detector result");
        }
    }
    const auto v9Open = executeOpenOperation(session, pool, v9ZeroFile, true);
    if (!check(v9Open.log.calls == 1 && v9Open.log.last.outcome == ProjectOperation::Outcome::Succeeded,
               "opening the v9 zero-gap project succeeds"))
        return;
    const auto v9Snap = processor.getContentSnapshot(v9ZeroKey);
    bool v9GapsMatch = v9Snap != nullptr && v9Snap->silentGapsAnalyzed
        && v9Snap->silentGaps == expected;
    if (!check(v9GapsMatch,
               "opened v9 zero-gap content carries the detected gaps and the completion truth"))
        return;
    const auto savedFile = temp.getChildFile("v9-zero-gaps-resaved.otproj");
    if (!check(saveProject(session, pool, savedFile), "saving the opened v9 project succeeds"))
        return;
    {
        auto xml = juce::XmlDocument::parse(savedFile);
        auto tree = xml != nullptr ? juce::ValueTree::fromXml(*xml) : juce::ValueTree{};
        const auto contentNode = tree.getChildWithName("Contents").getChildWithName("Content");
        const auto gapsNode = contentNode.getChildWithName("SilentGaps");
        check(static_cast<int>(tree.getProperty(ProjectPersistence::kProjectFormatVersionAttr, 0)) == 10,
              "resaved project is written as format v10");
        check(gapsNode.isValid() && static_cast<int>(gapsNode.getProperty("analyzed", 0)) == 1
                  && gapsNode.getNumChildren() == static_cast<int>(expected.size()),
              "resaved v10 project writes SilentGaps with the analysis-complete marker");
    }

    // (b) v9 with non-empty archived gaps: archived result is kept, treated as complete,
    // and not recomputed (the marker gaps differ from the detector result).
    const ContentKey v9GapsKey{DomainKind::StandaloneClip, 32, 0};
    const std::vector<ProjectContentEntry::SilentGapEntry> markerGaps{{10, 20, -77.5f}, {100, 4000, -88.25f}};
    const auto v9GapsFile = temp.getChildFile("v9-archived-gaps.otproj");
    if (!check(writeLegacy(makeProject("V9Gaps", markerGaps, false, v9GapsKey), 9, true, v9GapsFile),
               "write a v9 project with archived silent gaps"))
        return;
    const auto v9GapsPrepared = ProjectSession::prepareOpen(v9GapsFile, Language::English);
    if (!check(v9GapsPrepared.ok(), "prepareOpen with v9 archived gaps succeeds"))
        return;
    {
        const auto& content = v9GapsPrepared.value().snapshot.contents.front();
        if (check(content.silentGapsAnalyzed && content.silentGaps.size() == markerGaps.size(),
                  "v9 archived gaps are treated as completed analysis")) {
            for (size_t i = 0; i < markerGaps.size(); ++i)
                check(content.silentGaps[i].startSample == markerGaps[i].startSample
                          && content.silentGaps[i].endSampleExclusive == markerGaps[i].endSampleExclusive
                          && content.silentGaps[i].minLevel_dB == markerGaps[i].minLevel_dB,
                      "prepareOpen keeps v9 archived gaps without recomputing");
        }
    }

    // (c) v10 empty gaps + complete marker: no detection (the fixture would produce gaps),
    // and the marker plus empty list survive a read/write round trip.
    const ContentKey v10EmptyKey{DomainKind::StandaloneClip, 33, 0};
    const auto v10EmptyFile = temp.getChildFile("v10-empty-analyzed.otproj");
    if (!check(ProjectPersistence().writeProjectFile(makeProject("V10Empty", {}, true, v10EmptyKey), v10EmptyFile),
               "write a v10 project with empty completed analysis"))
        return;
    const auto v10Prepared = ProjectSession::prepareOpen(v10EmptyFile, Language::English);
    if (!check(v10Prepared.ok(), "prepareOpen of the v10 empty completed project succeeds"))
        return;
    {
        const auto& content = v10Prepared.value().snapshot.contents.front();
        check(content.silentGapsAnalyzed && content.silentGaps.empty(),
              "v10 empty completed analysis skips detection");
    }
    {
        const auto roundTrip = ProjectPersistence().readProjectFile(v10EmptyFile);
        if (check(roundTrip.ok() && roundTrip.value().contents.size() == 1,
                  "v10 empty completed project reads back")) {
            const auto& content = roundTrip.value().contents[0];
            check(content.silentGapsAnalyzed && content.silentGaps.empty(),
                  "v10 completed marker and empty gap list round-trip");
        }
        auto xml = juce::XmlDocument::parse(v10EmptyFile);
        auto tree = xml != nullptr ? juce::ValueTree::fromXml(*xml) : juce::ValueTree{};
        const auto gapsNode = tree.getChildWithName("Contents").getChildWithName("Content")
                                  .getChildWithName("SilentGaps");
        check(gapsNode.isValid() && static_cast<int>(gapsNode.getProperty("analyzed", 0)) == 1,
              "v10 always persists the SilentGaps node and complete marker");
    }

    // Unfinished analysis must never be saved as complete; reopening detects and marks it.
    const ContentKey unfinishedKey{DomainKind::StandaloneClip, 34, 0};
    const auto unfinishedFile = temp.getChildFile("v10-unfinished.otproj");
    if (!check(ProjectPersistence().writeProjectFile(
                   makeProject("Unfinished", {}, false, unfinishedKey), unfinishedFile),
               "write a v10 project with unfinished analysis"))
        return;
    {
        auto xml = juce::XmlDocument::parse(unfinishedFile);
        auto tree = xml != nullptr ? juce::ValueTree::fromXml(*xml) : juce::ValueTree{};
        const auto gapsNode = tree.getChildWithName("Contents").getChildWithName("Content")
                                  .getChildWithName("SilentGaps");
        check(gapsNode.isValid() && static_cast<int>(gapsNode.getProperty("analyzed", 1)) == 0,
              "unfinished analysis is persisted with the marker cleared");
    }
    const auto unfinishedPrepared = ProjectSession::prepareOpen(unfinishedFile, Language::English);
    if (!check(unfinishedPrepared.ok(), "prepareOpen of the unfinished project succeeds"))
        return;
    {
        const auto& content = unfinishedPrepared.value().snapshot.contents.front();
        bool detectedMatch = content.silentGaps.size() == expected.size();
        for (size_t i = 0; detectedMatch && i < expected.size(); ++i)
            detectedMatch = content.silentGaps[i].startSample == expected[i].startSample
                && content.silentGaps[i].endSampleExclusive == expected[i].endSampleExclusive
                && content.silentGaps[i].minLevel_dB == expected[i].minLevel_dB;
        check(content.silentGapsAnalyzed && detectedMatch,
              "unfinished v10 analysis is detected on open and then marked complete");
    }
}

// ---------------------------------------------------------------------------
// 1. prepareSave: settle once, start no worker, request facts, no session commit
// ---------------------------------------------------------------------------

void testPrepareSave()
{
    ProjectEnvironment env;
    ProjectSession& session = env.session;
    const auto temp = env.temp.directory;

    struct PrepareCase
    {
        const char* name;
        juce::File target;
        ProjectSession::SaveTask::Mode mode;
        bool saveAs;
        bool pathChanged;
        bool replacingAnother;
    };
    const PrepareCase cases[] = {
        {"Save", temp.getChildFile("prepare-save.otproj"), ProjectSession::SaveTask::Mode::Save, false, false, false},
        {"SaveAs", temp.getChildFile("prepare-save-as.otproj"), ProjectSession::SaveTask::Mode::Save, true, true, false},
        {"Copy", temp.getChildFile("prepare-copy.otproj"), ProjectSession::SaveTask::Mode::Copy, false, false, false},
    };

    // A prepared operation that is never begun must not have queued any worker job.
    {
        SingleWorkerPool worker;
        int settleCalls[3] = {0, 0, 0};
        for (int i = 0; i < 3; ++i)
        {
            auto request = makeSaveRequest(cases[i].target, cases[i].mode);
            request.saveAs = cases[i].saveAs;
            request.pathChanged = cases[i].pathChanged;
            request.replacingAnother = cases[i].replacingAnother;

            auto operation = std::make_shared<ProjectOperation>(
                session, worker.pool(), [&settleCalls, i] { ++settleCalls[i]; });
            operation->prepareSave(request);

            check(settleCalls[i] == 1, "prepareSave calls settlePendingEdits exactly once");
            check(operation->advance() == ProjectOperation::Advance::Pending,
                  "prepareSave leaves the operation pending and starts no worker");
            check(!session.hasProjectPath() && !session.isDirty()
                      && session.getCurrentProjectFile() == juce::File{},
                  "prepareSave does not commit session state");
            check(!request.target.exists() && !request.target.isDirectory(),
                  "prepareSave writes no target file");
            operation.reset();
        }

        auto sentinel = std::make_shared<WakeSignal>();
        worker.pool().addJob([sentinel] { sentinel->signal(); });
        worker.open();
        if (!check(sentinel->waitFor(1), "the gated worker runs a sentinel once prepareSave has returned"))
            return;

        for (const auto& entry : cases)
            check(!entry.target.exists() && !entry.target.isDirectory(),
                  "a prepared save leaves no worker job behind");
        check(!session.hasProjectPath() && !session.isDirty(),
              "destroying prepared saves never touches the session");
    }

    // Save / SaveAs / Copy request facts reach the operation's result.
    juce::ThreadPool pool(1);
    for (int i = 0; i < 3; ++i)
    {
        auto request = makeSaveRequest(cases[i].target, cases[i].mode);
        request.saveAs = cases[i].saveAs;
        request.pathChanged = cases[i].pathChanged;
        request.replacingAnother = cases[i].replacingAnother;

        int settleCalls = 0;
        ResultLog log;
        auto wakes = std::make_shared<WakeSignal>();
        auto operation = std::make_shared<ProjectOperation>(
            session, pool, [&settleCalls] { ++settleCalls; });
        operation->prepareSave(request);

        check(settleCalls == 1, "prepareSave settles pending edits once for every save mode");
        operation->begin([wakes] { wakes->signal(); },
                         [&log](const ProjectOperation::Result& result) {
                             ++log.calls;
                             log.last = result;
                         });
        operation->cancel();

        check(log.calls == 1, "cancelling a prepared save invokes the completion once");
        check(log.last.outcome == ProjectOperation::Outcome::Cancelled
                  && log.last.phase == ProjectOperation::Phase::Worker,
              "a cancelled prepared save reports Cancelled in the worker phase");
        const auto& facts = log.last.facts;
        const bool expectCopy = cases[i].mode == ProjectSession::SaveTask::Mode::Copy;
        check(!facts.open && facts.copy == expectCopy && facts.saveAs == cases[i].saveAs
                  && facts.pathChanged == cases[i].pathChanged
                  && facts.replacingAnother == cases[i].replacingAnother
                  && facts.projectChanged == !expectCopy && facts.target == cases[i].target,
              "prepareSave records the Save/SaveAs/Copy request facts");
        check(!session.hasProjectPath() && !session.isDirty(),
              "a cancelled prepared save does not commit session state");
        check(wakes->waitFor(1), "the save worker finishes after the operation was cancelled");
    }
    check(!session.hasProjectPath() && !session.isDirty(),
          "no cancelled save touched the session");
}

// ---------------------------------------------------------------------------
// 2. Save lifecycle: Pending -> Ready (no commit) -> commit -> Finished
// ---------------------------------------------------------------------------

void testSaveCommitLifecycle()
{
    ProjectEnvironment env;
    SingleWorkerPool worker;
    ProjectSession& session = env.session;
    const auto target = env.temp.directory.getChildFile("saved.otproj");

    session.markDirty();
    int settleCalls = 0;
    ResultLog log;
    auto wakes = std::make_shared<WakeSignal>();
    auto operation = std::make_shared<ProjectOperation>(
        session, worker.pool(), [&settleCalls] { ++settleCalls; });
    operation->prepareSave(makeSaveRequest(target));

    check(settleCalls == 1, "prepareSave settles pending edits once");
    check(operation->advance() == ProjectOperation::Advance::Pending,
          "prepareSave starts no worker: advance is Pending");
    check(!session.hasProjectPath() && session.isDirty(),
          "prepareSave does not commit the session");

    operation->begin([wakes] { wakes->signal(); },
                     [&log](const ProjectOperation::Result& result) {
                         ++log.calls;
                         log.last = result;
                     });
    check(operation->advance() == ProjectOperation::Advance::Pending,
          "advance stays Pending while the worker has not finished");
    check(log.calls == 0 && !session.hasProjectPath() && session.isDirty(),
          "the running worker does not touch the session");

    worker.open();
    check(wakes->waitFor(1), "the save worker finishes and wakes the message thread");
    check(log.calls == 0, "the worker does not complete the operation by itself");
    check(operation->advance() == ProjectOperation::Advance::Ready,
          "advance reports Ready after the worker succeeds");
    check(operation->advance() == ProjectOperation::Advance::Ready,
          "Ready stays Ready without committing");
    check(log.calls == 0 && !session.hasProjectPath() && session.isDirty(),
          "Ready has not committed: project path and dirty flag are unchanged");
    check(target.existsAsFile(), "the worker wrote the target file before commit");

    operation->commit();
    check(log.calls == 1, "commit invokes the completion synchronously exactly once");
    const auto& result = log.last;
    check(result.outcome == ProjectOperation::Outcome::Succeeded
              && result.phase == ProjectOperation::Phase::Commit,
          "a successful save completes as Succeeded in the commit phase");
    const auto& facts = result.facts;
    check(facts.target == target && facts.projectChanged && facts.dirtyCleared,
          "save facts report the target, a changed project and a cleared dirty flag");
    check(!facts.open && !facts.copy && !facts.saveAs && !facts.pathChanged && !facts.replacingAnother,
          "plain save facts do not report open/copy/save-as flags");
    check(facts.wasDirty && facts.hasProjectPath && facts.projectFile == target && !facts.projectDirty,
          "save facts report the saved session project state");
    check(!facts.previousHadPath && facts.previousFile == juce::File{},
          "save facts report that there was no previous project file");
    check(facts.sizeBytes > 0 && facts.sizeBytes == target.getSize(),
          "save facts report the written file size");
    check(session.hasProjectPath() && session.getCurrentProjectFile() == target && !session.isDirty(),
          "commit updates the session path and clears the dirty flag");
    check(ProjectPersistence().readProjectFile(target).ok(), "the saved target is a readable project file");
    check(operation->advance() == ProjectOperation::Advance::Finished,
          "a committed operation advances to Finished");

    operation->commit();
    operation->cancel();
    check(log.calls == 1, "commit and cancel after completion do not invoke the completion again");
    check(operation->advance() == ProjectOperation::Advance::Finished,
          "the operation stays Finished after a repeated commit/cancel");
}

// ---------------------------------------------------------------------------
// 3. SaveAs: target becomes the project file; Replace / NoReplace semantics
// ---------------------------------------------------------------------------

void testSaveAsReplaceAndNoReplace()
{
    ProjectEnvironment env;
    juce::ThreadPool pool(1);
    ProjectSession& session = env.session;
    const auto temp = env.temp.directory;

    const auto projectA = temp.getChildFile("initial.otproj");
    if (!check(saveProject(session, pool, projectA), "setup: save the initial project"))
        return;

    // Save As to a fresh target.
    session.markDirty();
    const auto freshTarget = temp.getChildFile("save-as-fresh.otproj");
    auto freshRequest = makeSaveRequest(freshTarget, ProjectSession::SaveTask::Mode::Save,
                                        ProjectSession::SavePolicy::NoReplace);
    freshRequest.saveAs = true;
    freshRequest.pathChanged = true;
    freshRequest.replacingAnother = false;
    const auto fresh = executeSaveOperation(session, pool, freshRequest);
    check(fresh.settleCalls == 1, "SaveAs settles pending edits once");
    check(fresh.advanceResult == ProjectOperation::Advance::Ready && fresh.log.calls == 1,
          "SaveAs to a fresh target completes once after Ready");
    check(fresh.log.last.outcome == ProjectOperation::Outcome::Succeeded
              && fresh.log.last.phase == ProjectOperation::Phase::Commit,
          "SaveAs to a fresh target succeeds in the commit phase");
    const auto& freshFacts = fresh.log.last.facts;
    check(freshFacts.saveAs && freshFacts.pathChanged && !freshFacts.replacingAnother
              && !freshFacts.copy && freshFacts.projectChanged,
          "SaveAs facts report saveAs/pathChanged/replacingAnother/projectChanged");
    check(freshFacts.target == freshTarget && freshFacts.projectFile == freshTarget
              && freshFacts.hasProjectPath && !freshFacts.projectDirty,
          "SaveAs makes the target the project file");
    check(freshFacts.previousHadPath && freshFacts.previousFile == projectA,
          "SaveAs facts report the previous project file");
    check(freshFacts.wasDirty && freshFacts.dirtyCleared,
          "SaveAs reports that it cleared the dirty flag");
    check(freshFacts.sizeBytes > 0 && freshFacts.sizeBytes == freshTarget.getSize(),
          "SaveAs reports the written target size");
    check(session.getCurrentProjectFile() == freshTarget && session.hasProjectPath() && !session.isDirty(),
          "SaveAs updates the session to the new project file");
    const auto freshSaved = ProjectPersistence().readProjectFile(freshTarget);
    check(freshSaved.ok() && freshSaved.value().header.projectName == juce::String("save-as-fresh"),
          "SaveAs writes a readable project file named after the target");

    // Save As over an existing target with Replace.
    session.markDirty();
    const auto replaceTarget = temp.getChildFile("save-as-replace.otproj");
    if (!check(replaceTarget.replaceWithText("existing replace target"), "seed existing replace target"))
        return;
    auto replaceRequest = makeSaveRequest(replaceTarget, ProjectSession::SaveTask::Mode::Save,
                                          ProjectSession::SavePolicy::Replace);
    replaceRequest.saveAs = true;
    replaceRequest.pathChanged = true;
    replaceRequest.replacingAnother = true;
    const auto replaced = executeSaveOperation(session, pool, replaceRequest);
    check(replaced.log.calls == 1 && replaced.log.last.outcome == ProjectOperation::Outcome::Succeeded
              && replaced.log.last.phase == ProjectOperation::Phase::Commit,
          "SaveAs with Replace succeeds over an existing target");
    const auto& replaceFacts = replaced.log.last.facts;
    check(replaceFacts.saveAs && replaceFacts.pathChanged && replaceFacts.replacingAnother
              && replaceFacts.projectChanged && replaceFacts.dirtyCleared,
          "SaveAs with Replace reports the replaced target and cleared dirty flag");
    check(replaceFacts.target == replaceTarget && replaceFacts.projectFile == replaceTarget
              && replaceFacts.previousHadPath && replaceFacts.previousFile == freshTarget,
          "SaveAs with Replace reports the previous and new project files");
    check(session.hasProjectPath() && session.getCurrentProjectFile() == replaceTarget
              && !session.isDirty(),
          "SaveAs with Replace updates the session to the existing target");
    check(ProjectPersistence().readProjectFile(replaceTarget).ok(),
          "SaveAs with Replace overwrites the existing target with a readable project");

    // Save As over an existing target with NoReplace fails in the worker and changes nothing.
    session.markDirty();
    const auto noReplaceTarget = temp.getChildFile("save-as-noreplace.otproj");
    if (!check(noReplaceTarget.replaceWithText("keep no-replace target"), "seed existing no-replace target"))
        return;
    auto noReplaceRequest = makeSaveRequest(noReplaceTarget, ProjectSession::SaveTask::Mode::Save,
                                            ProjectSession::SavePolicy::NoReplace);
    noReplaceRequest.saveAs = true;
    noReplaceRequest.pathChanged = true;
    noReplaceRequest.replacingAnother = true;
    const auto rejected = executeSaveOperation(session, pool, noReplaceRequest);
    check(rejected.log.calls == 1, "SaveAs NoReplace failure completes exactly once");
    check(rejected.advanceResult == ProjectOperation::Advance::Finished,
          "SaveAs NoReplace failure finishes the operation");
    const auto& rejectedResult = rejected.log.last;
    check(rejectedResult.outcome == ProjectOperation::Outcome::Failed
              && rejectedResult.phase == ProjectOperation::Phase::Worker,
          "SaveAs NoReplace over an existing target fails in the worker phase");
    check(rejectedResult.error.context == "target_exists",
          "SaveAs NoReplace failure reports target_exists");
    check(!rejectedResult.facts.open && rejectedResult.facts.saveAs && rejectedResult.facts.pathChanged
              && rejectedResult.facts.replacingAnother && rejectedResult.facts.target == noReplaceTarget,
          "failed SaveAs facts keep the request facts");
    check(noReplaceTarget.loadFileAsString() == juce::String("keep no-replace target"),
          "SaveAs NoReplace leaves the existing target untouched");
    check(session.hasProjectPath() && session.getCurrentProjectFile() == replaceTarget
              && session.isDirty(),
          "failed SaveAs leaves the session unchanged");
}

// ---------------------------------------------------------------------------
// 4. Save snapshot vs. edits made while the worker is writing
// ---------------------------------------------------------------------------

void testSaveSnapshotSurvivesNewEditsDuringSave()
{
    ProjectEnvironment env;
    SingleWorkerPool worker;
    ProjectSession& session = env.session;
    const auto target = env.temp.directory.getChildFile("snapshot-edit.otproj");
    auto* arrangement = env.fixture.processor.getStandaloneArrangement();
    if (!check(arrangement != nullptr, "processor has a standalone arrangement"))
        return;

    StandaloneArrangement::Placement firstClip;
    if (!check(insertClipPlacement(env.fixture.processor, 0, 0.0, &firstClip),
               "insert the first arrangement placement"))
        return;
    session.markDirty();

    int settleCalls = 0;
    ResultLog log;
    auto wakes = std::make_shared<WakeSignal>();
    auto operation = std::make_shared<ProjectOperation>(
        session, worker.pool(), [&settleCalls] { ++settleCalls; });
    operation->prepareSave(makeSaveRequest(target));
    check(settleCalls == 1 && operation->advance() == ProjectOperation::Advance::Pending,
          "prepareSave starts no worker for the snapshot edit test");

    operation->begin([wakes] { wakes->signal(); },
                     [&log](const ProjectOperation::Result& result) {
                         ++log.calls;
                         log.last = result;
                     });
    check(operation->advance() == ProjectOperation::Advance::Pending,
          "the save worker is still running before the new edit");

    StandaloneArrangement::Placement secondClip;
    if (!check(insertClipPlacement(env.fixture.processor, 0, 3.0, &secondClip),
               "insert a new arrangement placement while the save is running"))
        return;
    session.markDirty();
    check(operation->advance() == ProjectOperation::Advance::Pending,
          "the new edit does not complete the running save");
    check(!target.existsAsFile(), "the worker is still held while the new edit happens");

    worker.open();
    check(wakes->waitFor(1), "the save worker finishes after the new edit");
    check(log.calls == 0 && !session.hasProjectPath() && session.isDirty(),
          "the finished worker leaves the session uncommitted");
    check(operation->advance() == ProjectOperation::Advance::Ready,
          "the save worker succeeds with its prepared snapshot");
    check(operation->advance() == ProjectOperation::Advance::Ready && log.calls == 0
              && !session.hasProjectPath() && session.isDirty(),
          "Ready save has not committed the new edit state");

    operation->commit();
    check(log.calls == 1, "commit completes the save with the concurrent edit exactly once");
    const auto& result = log.last;
    check(result.outcome == ProjectOperation::Outcome::Succeeded
              && result.phase == ProjectOperation::Phase::Commit,
          "the snapshot save succeeds in the commit phase");
    const auto& facts = result.facts;
    check(facts.target == target && facts.projectFile == target && facts.hasProjectPath,
          "the snapshot save updates the project path");
    check(facts.wasDirty && !facts.dirtyCleared && facts.projectDirty,
          "the snapshot save reports the new edit as still dirty");
    check(facts.sizeBytes > 0 && facts.sizeBytes == target.getSize(),
          "the snapshot save reports the written file size");
    check(session.getCurrentProjectFile() == target && session.isDirty(),
          "the session adopts the path but keeps the new edit dirty");

    const auto saved = ProjectPersistence().readProjectFile(target);
    bool savedContainsOnlyFirst = false;
    if (saved.ok())
    {
        const auto& snapshot = saved.value();
        savedContainsOnlyFirst = placementCount(snapshot) == 1;
        for (const auto& track : snapshot.tracks)
            for (const auto& placement : track.placements)
                if (placement.placementId != firstClip.placementId
                    || placement.contentKey != firstClip.contentKey)
                    savedContainsOnlyFirst = false;
    }
    check(savedContainsOnlyFirst, "the saved file contains only the snapshot taken at prepareSave");
    check(firstClip.placementId != secondClip.placementId
              && arrangement->getNumPlacements(0) == 2,
          "the current arrangement still holds the new edit made during the save");
    check(operation->advance() == ProjectOperation::Advance::Finished,
          "the snapshot save operation finishes after commit");
}

// ---------------------------------------------------------------------------
// 5. SaveCopy: writes a file without changing the session
// ---------------------------------------------------------------------------

void testSaveCopy()
{
    ProjectEnvironment env;
    juce::ThreadPool pool(1);
    ProjectSession& session = env.session;
    const auto temp = env.temp.directory;

    // Copy from a project without a path and with a clean dirty flag.
    const auto copyNoPath = temp.getChildFile("copy-no-path.otproj");
    const auto cleanCopy = executeSaveOperation(
        session, pool, makeSaveRequest(copyNoPath, ProjectSession::SaveTask::Mode::Copy,
                                       ProjectSession::SavePolicy::NoReplace));
    check(cleanCopy.settleCalls == 1 && cleanCopy.advanceResult == ProjectOperation::Advance::Ready
              && cleanCopy.log.calls == 1,
          "SaveCopy of a clean pathless project completes once after Ready");
    check(cleanCopy.log.last.outcome == ProjectOperation::Outcome::Succeeded
              && cleanCopy.log.last.phase == ProjectOperation::Phase::Commit,
          "SaveCopy succeeds in the commit phase");
    const auto& cleanFacts = cleanCopy.log.last.facts;
    check(cleanFacts.copy && !cleanFacts.open && !cleanFacts.saveAs && !cleanFacts.projectChanged
              && !cleanFacts.dirtyCleared,
          "SaveCopy facts report a copy that does not change the project");
    check(cleanFacts.target == copyNoPath && !cleanFacts.hasProjectPath && !cleanFacts.projectDirty
              && !cleanFacts.previousHadPath && cleanFacts.sizeBytes > 0
              && cleanFacts.sizeBytes == copyNoPath.getSize(),
          "SaveCopy facts reflect the unchanged pathless session and the written size");
    check(!session.hasProjectPath() && !session.isDirty(),
          "SaveCopy commit leaves the pathless session unchanged");
    check(copyNoPath.existsAsFile() && ProjectPersistence().readProjectFile(copyNoPath).ok(),
          "SaveCopy writes a readable target project file");

    // Copy while the session has a project path and unsaved edits: both stay untouched.
    const auto projectA = temp.getChildFile("copy-session.otproj");
    if (!check(saveProject(session, pool, projectA), "setup: save the session project for SaveCopy"))
        return;
    session.markDirty();
    const auto copyWithPath = temp.getChildFile("copy-with-path.otproj");
    const auto dirtyCopy = executeSaveOperation(
        session, pool, makeSaveRequest(copyWithPath, ProjectSession::SaveTask::Mode::Copy,
                                       ProjectSession::SavePolicy::NoReplace));
    check(dirtyCopy.log.calls == 1 && dirtyCopy.log.last.outcome == ProjectOperation::Outcome::Succeeded
              && dirtyCopy.log.last.phase == ProjectOperation::Phase::Commit,
          "SaveCopy of a dirty saved project succeeds");
    const auto& dirtyFacts = dirtyCopy.log.last.facts;
    check(dirtyFacts.copy && !dirtyFacts.projectChanged && !dirtyFacts.dirtyCleared
              && dirtyFacts.wasDirty,
          "SaveCopy does not claim to change the project or clear dirty");
    check(dirtyFacts.target == copyWithPath && dirtyFacts.hasProjectPath
              && dirtyFacts.projectFile == projectA && dirtyFacts.projectDirty
              && dirtyFacts.previousHadPath && dirtyFacts.previousFile == projectA
              && dirtyFacts.sizeBytes > 0 && dirtyFacts.sizeBytes == copyWithPath.getSize(),
          "SaveCopy facts reflect the unchanged session path and dirty state");
    check(session.hasProjectPath() && session.getCurrentProjectFile() == projectA && session.isDirty(),
          "SaveCopy leaves the session project path and dirty flag unchanged");
    check(copyWithPath.existsAsFile() && ProjectPersistence().readProjectFile(copyWithPath).ok(),
          "SaveCopy writes a readable copy of the project");

    // Existing copy target with NoReplace fails in the worker and changes neither target nor session.
    const auto existingCopy = temp.getChildFile("copy-existing.otproj");
    if (!check(existingCopy.replaceWithText("existing copy target"), "seed existing copy target"))
        return;
    const auto rejectedCopy = executeSaveOperation(
        session, pool, makeSaveRequest(existingCopy, ProjectSession::SaveTask::Mode::Copy,
                                       ProjectSession::SavePolicy::NoReplace));
    check(rejectedCopy.log.calls == 1 && rejectedCopy.advanceResult == ProjectOperation::Advance::Finished,
          "SaveCopy NoReplace failure completes once and finishes");
    const auto& rejectedResult = rejectedCopy.log.last;
    check(rejectedResult.outcome == ProjectOperation::Outcome::Failed
              && rejectedResult.phase == ProjectOperation::Phase::Worker,
          "SaveCopy NoReplace over an existing target fails in the worker phase");
    check(rejectedResult.error.context == "target_exists",
          "SaveCopy NoReplace failure reports target_exists");
    check(rejectedResult.facts.copy && rejectedResult.facts.target == existingCopy
              && rejectedResult.facts.previousHadPath
              && rejectedResult.facts.previousFile == projectA,
          "failed SaveCopy facts keep the copy flag and previous project file");
    check(existingCopy.loadFileAsString() == juce::String("existing copy target"),
          "failed SaveCopy leaves the existing copy target untouched");
    check(session.hasProjectPath() && session.getCurrentProjectFile() == projectA && session.isDirty(),
          "failed SaveCopy leaves the session unchanged");
}

// ---------------------------------------------------------------------------
// 6. Save worker failure
// ---------------------------------------------------------------------------

void testSaveWorkerFailure()
{
    ProjectEnvironment env;
    juce::ThreadPool pool(1);
    ProjectSession& session = env.session;
    const auto temp = env.temp.directory;

    const auto projectA = temp.getChildFile("save-failure-current.otproj");
    if (!check(saveProject(session, pool, projectA), "setup: save the current project before a failing save"))
        return;
    session.markDirty();

    // A real directory at the target path makes the atomic commit fail on Windows regardless of permissions.
    const auto directoryTarget = temp.getChildFile("directory-target.otproj");
    if (!check(directoryTarget.createDirectory().wasOk(), "create a directory at the save target path"))
        return;

    const auto completion = executeSaveOperation(session, pool, makeSaveRequest(directoryTarget));
    check(completion.settleCalls == 1, "a failing save settles pending edits once");
    check(completion.advanceResult == ProjectOperation::Advance::Finished,
          "a worker save failure finishes the operation");
    check(completion.log.calls == 1, "a worker save failure completes exactly once");
    const auto& result = completion.log.last;
    check(result.outcome == ProjectOperation::Outcome::Failed
              && result.phase == ProjectOperation::Phase::Worker,
          "saving onto a directory fails in the worker phase");
    check(result.error.code != ErrorCode::Success && !result.error.fullMessage().empty(),
          "a worker save failure carries an error message");
    check(result.facts.target == directoryTarget && result.facts.saveAs == false
              && result.facts.copy == false && result.facts.open == false,
          "a failed save keeps its request facts");
    check(directoryTarget.isDirectory(), "a failed save leaves the directory target intact");
    check(session.hasProjectPath() && session.getCurrentProjectFile() == projectA && session.isDirty(),
          "a failed save leaves the session path and dirty flag unchanged");
}

// ---------------------------------------------------------------------------
// 7. Open admission and successful commit
// ---------------------------------------------------------------------------

void testOpenAdmissionAndSuccess()
{
    ProjectEnvironment env;
    juce::ThreadPool pool(1);
    ProjectSession& session = env.session;
    const auto temp = env.temp.directory;
    auto* arrangement = env.fixture.processor.getStandaloneArrangement();
    auto* repository = env.fixture.processor.getStandaloneContentRepository();
    if (!check(arrangement != nullptr && repository != nullptr,
               "processor has standalone arrangement and content repository"))
        return;

    // Current project A with one placement.
    const auto projectA = temp.getChildFile("current.otproj");
    StandaloneArrangement::Placement oldPlacement;
    if (!check(insertClipPlacement(env.fixture.processor, 0, 0.0, &oldPlacement),
               "insert the current project placement"))
        return;
    const auto oldContentKey = oldPlacement.contentKey;
    if (!check(saveProject(session, pool, projectA), "setup: save the current project before opening"))
        return;
    check(session.hasProjectPath() && session.getCurrentProjectFile() == projectA && !session.isDirty(),
          "the current project is saved and clean");

    // Target project B: one loadable WAV source/clip/placement plus one missing source/clip/placement.
    const auto projectB = temp.getChildFile("target.otproj");
    const auto wavRelativePath = juce::String("target_Media/7.wav");
    const auto wavFile = temp.getChildFile("target_Media").getChildFile("7.wav");
    const auto missingOriginal = temp.getChildFile("missing-original.wav");
    if (!check(writeMonoWav(wavFile), "write the target project's WAV media"))
        return;
    const auto targetProject = makeOpenProject("Target", wavRelativePath,
                                               "target_Media/8.wav", missingOriginal.getFullPathName());
    if (!check(ProjectPersistence().writeProjectFile(targetProject, projectB),
               "write the target project file"))
        return;
    if (!check(ProjectPersistence().readProjectFile(projectB).ok(),
               "the target project file is a valid project"))
        return;

    session.markDirty();

    // prepareOpen captures the admission policy only and commits nothing.
    {
        int settleCalls = 0;
        auto admissionOperation = std::make_shared<ProjectOperation>(
            session, pool, [&settleCalls] { ++settleCalls; });
        const auto admission = admissionOperation->prepareOpen({projectB, false});
        check(settleCalls == 1, "prepareOpen settles pending edits once");
        check(admission.wasDirty && !admission.discardUnsaved,
              "prepareOpen captures the dirty session and discardUnsaved without reading the file");
        check(admissionOperation->advance() == ProjectOperation::Advance::Pending,
              "prepareOpen starts no worker");
        check(session.hasProjectPath() && session.getCurrentProjectFile() == projectA
                  && session.isDirty(),
              "prepareOpen does not commit or change the session");
    }
    check(session.getCurrentProjectFile() == projectA && session.isDirty(),
          "destroying an unstarted prepared open leaves the session unchanged");

    int settleCalls = 0;
    ResultLog log;
    auto wakes = std::make_shared<WakeSignal>();
    auto operation = std::make_shared<ProjectOperation>(
        session, pool, [&settleCalls] { ++settleCalls; });
    const auto admission = operation->prepareOpen({projectB, true});
    check(settleCalls == 1 && admission.wasDirty && admission.discardUnsaved,
          "prepareOpen captures dirty admission with discardUnsaved consent");
    check(operation->advance() == ProjectOperation::Advance::Pending,
          "prepareOpen does not start the worker");
    check(session.getCurrentProjectFile() == projectA && session.isDirty(),
          "prepareOpen does not commit the session or read the file");

    operation->begin([wakes] { wakes->signal(); },
                     [&log](const ProjectOperation::Result& result) {
                         ++log.calls;
                         log.last = result;
                     });
    check(wakes->waitFor(1), "the open worker reads the target project and media");
    check(log.calls == 0, "the open worker does not complete the operation");
    check(session.getCurrentProjectFile() == projectA && session.isDirty()
              && repository->findClip(oldContentKey) != nullptr,
          "the open worker does not touch the session before commit");
    check(operation->advance() == ProjectOperation::Advance::Ready,
          "advance reports Ready after the open worker succeeds");
    check(operation->advance() == ProjectOperation::Advance::Ready && log.calls == 0,
          "Ready open does not commit by itself");
    check(session.getCurrentProjectFile() == projectA && session.isDirty()
              && arrangement->getNumPlacements(0) == 1,
          "Ready open leaves the session and arrangement unchanged");

    operation->commit();
    check(log.calls == 1, "commit completes a successful open exactly once");
    const auto& result = log.last;
    check(result.outcome == ProjectOperation::Outcome::Succeeded
              && result.phase == ProjectOperation::Phase::Commit,
          "a successful open completes as Succeeded in the commit phase");
    const auto& facts = result.facts;
    check(facts.open && facts.projectChanged && facts.wasDirty && facts.discardUnsaved,
          "open facts report open/projectChanged/wasDirty/discardUnsaved");
    check(!facts.dirtyCleared && facts.hasProjectPath && !facts.projectDirty,
          "open facts report the session as clean after commit");
    check(facts.target == projectB && facts.projectFile == projectB
              && facts.previousHadPath && facts.previousFile == projectA,
          "open facts report the target, previous and new project files");
    check(facts.sizeBytes > 0 && facts.sizeBytes == projectB.getSize(),
          "open facts report the opened file size");
    check(facts.filePlacementCount == 2,
          "open facts report the placement count of the prepared file");
    check(facts.skippedMedia.size() == 1
              && facts.skippedMedia[0].path == missingOriginal.getFullPathName()
              && facts.skippedMedia[0].missing,
          "open facts report the missing media file");

    check(session.hasProjectPath() && session.getCurrentProjectFile() == projectB
              && !session.isDirty(),
          "open commit swaps the session to the target project and clears dirty");
    const ContentKey keptKey{DomainKind::StandaloneClip, 11, 0};
    const ContentKey droppedKey{DomainKind::StandaloneClip, 12, 0};
    check(repository->findClip(keptKey) != nullptr && repository->findClip(droppedKey) == nullptr
              && repository->findClip(oldContentKey) == nullptr,
          "open replaces the content with the loadable target clip only");
    check(arrangement->getNumPlacements(0) == 1,
          "open restores only the placement whose media loaded");
    StandaloneArrangement::Placement restored;
    check(arrangement->getPlacementByIndex(0, 0, restored)
              && restored.placementId == 21 && restored.contentKey == keptKey
              && restored.name == juce::String("kept"),
          "open restores the kept placement identity and content key");
    check(operation->advance() == ProjectOperation::Advance::Finished,
          "a committed open advances to Finished");
}

// ---------------------------------------------------------------------------
// 8. Open worker failures
// ---------------------------------------------------------------------------

void testOpenWorkerFailure()
{
    ProjectEnvironment env;
    juce::ThreadPool pool(1);
    ProjectSession& session = env.session;
    const auto temp = env.temp.directory;

    const auto currentProject = temp.getChildFile("open-failure-current.otproj");
    if (!check(saveProject(session, pool, currentProject),
               "setup: save the current project before failing opens"))
        return;
    session.markDirty();

    // Missing file: prepare captures admission, the worker fails.
    const auto missing = temp.getChildFile("missing.otproj");
    check(!missing.existsAsFile(), "the missing open target does not exist");
    const auto missingCompletion = executeOpenOperation(session, pool, missing, false);
    check(missingCompletion.settleCalls == 1,
          "prepareOpen settles pending edits once before a missing open");
    check(missingCompletion.admission.wasDirty && !missingCompletion.admission.discardUnsaved,
          "prepareOpen captures dirty admission without checking file existence");
    check(missingCompletion.advanceResult == ProjectOperation::Advance::Finished,
          "a missing open target finishes the operation");
    check(missingCompletion.log.calls == 1, "a missing open target completes exactly once");
    const auto& missingResult = missingCompletion.log.last;
    check(missingResult.outcome == ProjectOperation::Outcome::Failed
              && missingResult.phase == ProjectOperation::Phase::Worker,
          "a missing open target fails in the worker phase");
    check(missingResult.error.code != ErrorCode::Success
              && !missingResult.error.fullMessage().empty(),
          "a missing open target reports an error");
    check(missingResult.facts.open && missingResult.facts.target == missing
              && missingResult.facts.previousHadPath && missingResult.facts.previousFile == currentProject,
          "failed open facts report the target and previous project file");
    check(session.hasProjectPath() && session.getCurrentProjectFile() == currentProject
              && session.isDirty(),
          "a missing open target leaves the session path and dirty flag unchanged");

    // Existing non-project file: prepare still captures admission, the worker fails reading it.
    const auto corrupt = temp.getChildFile("not-a-project.otproj");
    if (!check(corrupt.replaceWithText("this is not a project file"), "seed a non-project file"))
        return;
    const auto corruptCompletion = executeOpenOperation(session, pool, corrupt, false);
    check(corruptCompletion.admission.wasDirty && !corruptCompletion.admission.discardUnsaved,
          "prepareOpen captures dirty admission for a non-project file");
    check(corruptCompletion.advanceResult == ProjectOperation::Advance::Finished,
          "opening a non-project file finishes the operation");
    check(corruptCompletion.log.calls == 1, "opening a non-project file completes exactly once");
    const auto& corruptResult = corruptCompletion.log.last;
    check(corruptResult.outcome == ProjectOperation::Outcome::Failed
              && corruptResult.phase == ProjectOperation::Phase::Worker,
          "opening a non-project file fails in the worker phase");
    check(corruptResult.error.code != ErrorCode::Success
              && !corruptResult.error.fullMessage().empty(),
          "opening a non-project file reports an error");
    check(corruptResult.facts.open && corruptResult.facts.target == corrupt,
          "a failed non-project open reports its target");
    check(session.hasProjectPath() && session.getCurrentProjectFile() == currentProject
              && session.isDirty(),
          "a failed non-project open leaves the session unchanged");
}

// ---------------------------------------------------------------------------
// 9. Open commit failure when the session changes before commit
// ---------------------------------------------------------------------------

void testOpenCommitFailure()
{
    ProjectEnvironment env;
    juce::ThreadPool pool(1);
    ProjectSession& session = env.session;
    const auto temp = env.temp.directory;
    auto* arrangement = env.fixture.processor.getStandaloneArrangement();
    if (!check(arrangement != nullptr, "processor has a standalone arrangement"))
        return;

    const auto projectA = temp.getChildFile("open-commit-current.otproj");
    StandaloneArrangement::Placement oldPlacement;
    if (!check(insertClipPlacement(env.fixture.processor, 0, 0.0, &oldPlacement),
               "insert the current project placement before a failing open commit"))
        return;
    if (!check(saveProject(session, pool, projectA),
               "setup: save the current project before a failing open commit"))
        return;
    check(!session.isDirty() && session.getCurrentProjectFile() == projectA,
          "the current project is saved and clean");

    const auto projectB = temp.getChildFile("open-commit-target.otproj");
    ProjectSnapshot replacement;
    replacement.header.projectName = "Replacement";
    if (!check(ProjectPersistence().writeProjectFile(replacement, projectB),
               "write a valid replacement project file"))
        return;

    int settleCalls = 0;
    ResultLog log;
    auto wakes = std::make_shared<WakeSignal>();
    auto operation = std::make_shared<ProjectOperation>(
        session, pool, [&settleCalls] { ++settleCalls; });
    const auto admission = operation->prepareOpen({projectB, false});
    check(settleCalls == 1 && !admission.wasDirty && !admission.discardUnsaved,
          "prepareOpen captures a clean admission for the commit failure case");
    operation->begin([wakes] { wakes->signal(); },
                     [&log](const ProjectOperation::Result& result) {
                         ++log.calls;
                         log.last = result;
                     });
    check(wakes->waitFor(1), "the open worker reads the replacement project");
    check(log.calls == 0, "the open worker leaves completion to advance/commit");
    check(operation->advance() == ProjectOperation::Advance::Ready,
          "the open worker succeeds before the session changes");
    check(log.calls == 0 && session.getCurrentProjectFile() == projectA && !session.isDirty(),
          "Ready open leaves the session clean and unchanged");

    session.markDirty();
    check(session.isDirty(), "the session becomes dirty before commit");

    operation->commit();
    check(log.calls == 1, "a failed open commit completes exactly once");
    const auto& result = log.last;
    check(result.outcome == ProjectOperation::Outcome::Failed
              && result.phase == ProjectOperation::Phase::Commit,
          "an open with a dirty session fails in the commit phase");
    check(result.error.context == "project_dirty",
          "the failed open commit reports project_dirty");
    check(operation->advance() == ProjectOperation::Advance::Finished,
          "a failed open commit finishes the operation");

    check(session.hasProjectPath() && session.getCurrentProjectFile() == projectA
              && session.isDirty(),
          "a failed open commit leaves the session path and dirty flag unchanged");
    check(arrangement->getNumPlacements(0) == 1,
          "a failed open commit leaves the current arrangement in place");
    StandaloneArrangement::Placement afterPlacement;
    check(arrangement->getPlacementByIndex(0, 0, afterPlacement)
              && afterPlacement.placementId == oldPlacement.placementId
              && afterPlacement.contentKey == oldPlacement.contentKey,
          "a failed open commit keeps the current placement intact");
    operation->cancel();
    check(log.calls == 1,
          "cancelling a failed open commit does not invoke the completion again");
}

// ---------------------------------------------------------------------------
// 10. Cancel while the worker runs and after Ready
// ---------------------------------------------------------------------------

void testCancel()
{
    ProjectEnvironment env;
    ProjectSession& session = env.session;
    const auto temp = env.temp.directory;
    session.markDirty();

    // Cancel while the worker has not finished yet.
    {
        SingleWorkerPool worker;
        const auto target = temp.getChildFile("cancel-running.otproj");
        int settleCalls = 0;
        ResultLog log;
        auto wakes = std::make_shared<WakeSignal>();
        auto operation = std::make_shared<ProjectOperation>(
            session, worker.pool(), [&settleCalls] { ++settleCalls; });
        operation->prepareSave(makeSaveRequest(target));
        operation->begin([wakes] { wakes->signal(); },
                         [&log](const ProjectOperation::Result& result) {
                             ++log.calls;
                             log.last = result;
                         });
        check(operation->advance() == ProjectOperation::Advance::Pending,
              "the held worker cannot finish before cancel");
        check(log.calls == 0, "the running save has not completed before cancel");

        operation->cancel();
        check(log.calls == 1, "cancel completes the running operation exactly once");
        check(log.last.outcome == ProjectOperation::Outcome::Cancelled
                  && log.last.phase == ProjectOperation::Phase::Worker,
              "cancel reports Cancelled in the worker phase");
        check(log.last.facts.target == target && !log.last.facts.open && !log.last.facts.copy,
              "the cancelled result carries the prepared save facts");
        check(operation->advance() == ProjectOperation::Advance::Finished,
              "cancel finishes the operation immediately");
        check(!session.hasProjectPath() && session.isDirty(),
              "cancel does not change the session");
        operation->cancel();
        check(log.calls == 1, "cancelling a terminal operation does not complete it again");
        check(!target.exists(), "the cancelled worker is still held before its gate opens");

        worker.open();
        check(wakes->waitFor(1), "the cancelled worker finishes after the gate opens");
        check(log.calls == 1 && operation->advance() == ProjectOperation::Advance::Finished,
              "the worker result after cancel is ignored");
        check(!session.hasProjectPath() && session.isDirty(),
              "the worker finishing after cancel does not commit the session");
        check(target.existsAsFile(), "the cancelled worker still finishes its file write");
    }

    // Cancel after the operation already reached Ready: no commit happens.
    {
        juce::ThreadPool pool(1);
        const auto target = temp.getChildFile("cancel-ready.otproj");
        int settleCalls = 0;
        ResultLog log;
        auto wakes = std::make_shared<WakeSignal>();
        auto operation = std::make_shared<ProjectOperation>(
            session, pool, [&settleCalls] { ++settleCalls; });
        operation->prepareSave(makeSaveRequest(target));
        operation->begin([wakes] { wakes->signal(); },
                         [&log](const ProjectOperation::Result& result) {
                             ++log.calls;
                             log.last = result;
                         });
        check(wakes->waitFor(1), "the save worker finishes before the Ready cancel");
        check(log.calls == 0, "the finished worker has not completed the operation");
        check(operation->advance() == ProjectOperation::Advance::Ready,
              "the operation reaches Ready before cancel");
        check(log.calls == 0 && !session.hasProjectPath() && session.isDirty(),
              "Ready does not commit the session");
        check(target.existsAsFile(), "the Ready worker wrote its file");

        operation->cancel();
        check(log.calls == 1, "cancel after Ready completes exactly once");
        check(log.last.outcome == ProjectOperation::Outcome::Cancelled
                  && log.last.phase == ProjectOperation::Phase::Worker
                  && log.last.facts.target == target,
              "cancel after Ready reports Cancelled with the prepared facts");
        check(operation->advance() == ProjectOperation::Advance::Finished,
              "cancel after Ready finishes the operation");
        check(!session.hasProjectPath() && session.isDirty(),
              "cancel after Ready does not commit the session");
        operation->cancel();
        check(log.calls == 1, "a second cancel after Ready is ignored");
    }
}

// ---------------------------------------------------------------------------
// 11. Destruction does not join, cancel or commit
// ---------------------------------------------------------------------------

void testDestructorDoesNotJoin()
{
    ProjectEnvironment env;
    ProjectSession& session = env.session;
    const auto temp = env.temp.directory;

    // Prepared operation whose worker was never started.
    {
        juce::ThreadPool pool(1);
        const auto target = temp.getChildFile("never-started.otproj");
        int settleCalls = 0;
        {
            auto operation = std::make_shared<ProjectOperation>(
                session, pool, [&settleCalls] { ++settleCalls; });
            operation->prepareSave(makeSaveRequest(target));
            check(operation->advance() == ProjectOperation::Advance::Pending,
                  "the unstarted prepared save stays pending");
            operation.reset();
        }
        check(settleCalls == 1, "the prepared save settled pending edits once");
        check(!target.exists(), "destroying an unstarted prepared operation writes nothing");
        check(!session.hasProjectPath() && !session.isDirty(),
              "destroying an unstarted prepared operation does not touch the session");
    }

    // Running worker held behind the gate: destroying the operation returns without joining or cancelling.
    {
        SingleWorkerPool worker;
        const auto target = temp.getChildFile("destroy-running.otproj");
        session.markDirty();

        ResultLog log;
        auto wakes = std::make_shared<WakeSignal>();
        {
            int settleCalls = 0;
            auto operation = std::make_shared<ProjectOperation>(
                session, worker.pool(), [&settleCalls] { ++settleCalls; });
            operation->prepareSave(makeSaveRequest(target));
            operation->begin([wakes] { wakes->signal(); },
                             [&log](const ProjectOperation::Result& result) {
                                 ++log.calls;
                                 log.last = result;
                             });
            check(operation->advance() == ProjectOperation::Advance::Pending,
                  "the held save worker is still running before destruction");
            // The gate is still closed: a destructor that joined the worker would block forever here.
            operation.reset();
            check(log.calls == 0 && !session.hasProjectPath() && session.isDirty(),
                  "destroying a running operation returns without completing or cancelling it");
        }
        check(log.calls == 0 && !session.hasProjectPath() && session.isDirty(),
              "destroying a running operation leaves the session unchanged");
        check(!target.exists(), "the worker is still held after the operation was destroyed");

        worker.open();
        check(wakes->waitFor(1), "the orphaned worker finishes on its own");
        check(log.calls == 0, "the orphaned worker's result is never delivered as a completion");
        check(!session.hasProjectPath() && session.isDirty(),
              "the orphaned worker does not commit or cancel the session");
        check(target.existsAsFile(), "the orphaned worker still finishes its file write");
    }
}

// ---------------------------------------------------------------------------
// 12. Save snapshot completeness: incomplete runtime project fails explicitly
// ---------------------------------------------------------------------------

void testSaveRejectsIncompleteProject()
{
    ProjectEnvironment env;
    juce::ThreadPool pool(1);
    ProjectSession& session = env.session;
    auto& processor = env.fixture.processor;
    const auto temp = env.temp.directory;

    // Deterministic English error text.
    auto language = std::make_shared<LocalizationManager::LanguageState>();
    language->language = Language::English;
    LocalizationManager::ScopedLanguageBinding binding(language);

    const auto oldProject = temp.getChildFile("old-project.otproj");
    if (!check(ProjectPersistence().writeProjectFile(ProjectSnapshot{}, oldProject),
               "write the old project file"))
        return;
    juce::MemoryBlock oldBytes;
    if (!check(oldProject.loadFileAsData(oldBytes), "read the old project bytes"))
        return;
    session.commitSave(oldProject, ProjectSession::SaveTask::Mode::Save, 0);
    session.markDirty();
    if (!check(session.hasProjectPath() && session.getCurrentProjectFile() == oldProject && session.isDirty(),
               "seed the current project path and dirty state"))
        return;

    const auto oldProjectUnchanged = [&] {
        juce::MemoryBlock after;
        const bool bytesSame = oldProject.loadFileAsData(after) && after == oldBytes;
        const auto projectFiles = temp.findChildFiles(juce::File::findFiles, false, "*.otproj");
        return bytesSame
            && projectFiles.size() == 1 && projectFiles[0] == oldProject
            && !temp.getChildFile("old-project_Media").exists()
            && session.hasProjectPath() && session.getCurrentProjectFile() == oldProject && session.isDirty();
    };

    // Both entry points must fail with the same snapshot error, leaving the operation Idle and writing nothing.
    const auto checkRejectedSave = [&](const std::string& expectedId) {
        const auto snapshotResult = session.captureSnapshot();
        if (!check(!snapshotResult.ok(), "captureSnapshot fails on an incomplete project"))
            return;
        const auto& snapshotError = snapshotResult.error();
        check(!snapshotError.context.empty()
                  && snapshotError.context.find(expectedId) != std::string::npos,
              "the save error context names the missing item");
        const auto preparedBySession = session.prepareSave(oldProject);
        check(!preparedBySession.ok()
                  && preparedBySession.error().context == snapshotError.context,
              "ProjectSession::prepareSave returns the snapshot error");

        int settleCalls = 0;
        auto operation = std::make_shared<ProjectOperation>(
            session, pool, [&settleCalls] { ++settleCalls; });
        const auto preparedByOperation = operation->prepareSave(makeSaveRequest(oldProject));
        check(!preparedByOperation.ok()
                  && preparedByOperation.error().context == snapshotError.context,
              "ProjectOperation::prepareSave returns the snapshot error");
        check(settleCalls == 1 && operation->advance() == ProjectOperation::Advance::Pending,
              "a failed prepareSave leaves the operation Idle: advance is Pending");
        operation.reset();
        check(oldProjectUnchanged(),
              "a failed save leaves the old project bytes, path and dirty flag unchanged");
    };

    // Missing clip: an active placement's content key has no clip in the repository.
    StandaloneArrangement::Placement clipPlacement;
    if (!check(insertClipPlacement(processor, 0, 0.0, &clipPlacement), "insert a clip placement"))
        return;
    processor.getStandaloneContentRepository()->clear();
    checkRejectedSave(std::to_string(static_cast<juce::int64>(clipPlacement.contentKey.objectId)));

    processor.getStandaloneArrangement()->clear();
    processor.getStandaloneContentRepository()->clear();
    processor.getSourceStore()->clear();

    // Missing source: the clip's source id is not in the source store.
    SourceStore::CreateSourceRequest sourceRequest;
    sourceRequest.displayName = "gone.wav";
    sourceRequest.sampleRate = 44100.0;
    const auto sourceId = processor.getSourceStore()->createSource(sourceRequest);
    const auto contentKey = processor.getStandaloneContentRepository()->createClip();
    auto* clip = processor.getStandaloneContentRepository()->findClip(contentKey);
    if (!check(sourceId != 0 && clip != nullptr, "create a source and a clip"))
        return;
    clip->applyImportedSource(SourceWindow{sourceId, {}, 0.0, 1.0}, NativePcmSource{}, 0);
    StandaloneArrangement::Placement sourcePlacement;
    sourcePlacement.contentKey = contentKey;
    sourcePlacement.timelineStartSeconds = 0.0;
    sourcePlacement.durationSeconds = 1.0;
    if (!check(processor.getStandaloneArrangement()->insertPlacement(0, sourcePlacement),
               "insert a placement for the clip"))
        return;
    if (!check(processor.getSourceStore()->deleteSource(sourceId), "remove the clip's source from the store"))
        return;
    checkRejectedSave(std::to_string(sourceId));

    // Core stores unavailable: a processor that was never prepared has no source store or content repository.
    {
        TempDirectory coreTemp;
        AppPreferences preferences(makePreferencesOptions(coreTemp.directory));
        OpenTuneAudioProcessor unpreparedProcessor;
        ProjectSession coreSession(unpreparedProcessor, preferences);
        const auto target = coreTemp.directory.getChildFile("core-unavailable.otproj");
        const auto prepared = coreSession.prepareSave(target);
        if (check(!prepared.ok() && !prepared.error().context.empty(),
                  "prepareSave fails when the core stores are unavailable"))
            check(prepared.error().context.find("Cannot save project: core stores unavailable") != std::string::npos,
                  "the store-unavailable error names the missing core stores");
        check(!target.exists()
                  && !coreTemp.directory.getChildFile("core-unavailable_Media").exists(),
              "a store-unavailable failure writes no project file or media directory");
    }
}

} // namespace

int main()
{
    testPrepareSave();
    testOpenPreparesAudioAndSilentGapsInWorker();
    testSilentGapAnalysisCompletionAcrossProjectFormats();
    testSaveCommitLifecycle();
    testSaveAsReplaceAndNoReplace();
    testSaveSnapshotSurvivesNewEditsDuringSave();
    testSaveCopy();
    testSaveWorkerFailure();
    testOpenAdmissionAndSuccess();
    testOpenWorkerFailure();
    testOpenCommitFailure();
    testCancel();
    testDestructorDoesNotJoin();
    testSaveRejectsIncompleteProject();

    if (failures == 0)
        std::puts("ProjectOperation tests passed.");
    return failures == 0 ? 0 : 1;
}
