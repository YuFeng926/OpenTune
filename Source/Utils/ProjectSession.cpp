#include "ProjectSession.h"

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_core/juce_core.h>

#include "../PluginProcessor.h"
#include "../Render/PlaybackReadSource.h"
#include "../Standalone/StandaloneArrangementHelpers.h"
#include "AppLogger.h"
#include "AppPreferences.h"
#include "AtomicFileCommit.h"
#include "ProjectPersistence.h"
#include "SilentGapDetector.h"
#include "LocalizationManager.h"
#include "PlaybackSampleGeometry.h"
#include "VisibleTrackCount.h"
#include <algorithm>
#include <cerrno>
#include <set>

namespace OpenTune {

// ============================================================================
// 构造/ 析构
// ============================================================================

ProjectSession::ProjectSession(OpenTuneAudioProcessor& processor, AppPreferences& appPreferences)
    : processorRef_(processor)
    , appPreferencesRef_(appPreferences)
    , dirty_(false)
{
}

ProjectSession::~ProjectSession() = default;

// ============================================================================
// 路径查询
// ============================================================================

bool ProjectSession::hasProjectPath() const noexcept
{
    return currentProjectFile_ != juce::File{};
}

const juce::File& ProjectSession::getCurrentProjectFile() const noexcept
{
    return currentProjectFile_;
}

juce::String ProjectSession::getProjectName() const
{
    if (!hasProjectPath()) { return LOC(kUntitled); }
    return currentProjectFile_.getFileNameWithoutExtension();
}

// ============================================================================
// 脏状态
// ============================================================================

bool ProjectSession::isDirty() const noexcept { return dirty_; }

void ProjectSession::markDirty() { dirty_ = true; ++dirtyGeneration_; }

void ProjectSession::clearDirty() { dirty_ = false; }

// ============================================================================
// 快照抓取
// ============================================================================

Result<ProjectSnapshot> ProjectSession::captureSnapshot(SaveTask::Mode mode) const
{
    const auto language = LocalizationManager::getInstance().resolveLanguage();
    ProjectSnapshot snap;

    // Core stores
    auto* sourceStore = processorRef_.getSourceStore();
    auto* contentRepo = processorRef_.getStandaloneContentRepository();
    auto* arrangement = processorRef_.getStandaloneArrangement();

    // All three stores are essential for a valid snapshot
    if (!sourceStore || !contentRepo || !arrangement) {
        AppLogger::error("ProjectSession: Cannot capture snapshot —one or more core stores are unavailable");
        return Result<ProjectSnapshot>::failure(Error::fromCode(ErrorCode::UnknownError,
            Loc::get(language, Loc::Keys::kProjectSaveCoreStoresUnavailable).toStdString()));
    }

    // Clips (from StandaloneContentRepository) —collect all ContentKeys referenced by placements
    const auto placementUnreadable = [&](int trackId, int placementIndex) {
        return Result<ProjectSnapshot>::failure(Error::fromCode(ErrorCode::UnknownError,
            Loc::format(Loc::get(language, Loc::Keys::kProjectSavePlacementUnreadable),
                        juce::String(trackId), juce::String(placementIndex)).toStdString()));
    };
    std::set<ContentKey> activeContentKeys;
    int numTracks = arrangement->getNumTracks();
    for (int trackId = 0; trackId < numTracks; ++trackId) {
        const int numPlacements = arrangement->getNumPlacements(trackId);
        for (int pi = 0; pi < numPlacements; ++pi) {
            StandaloneArrangement::Placement placement;
            if (!arrangement->getPlacementByIndex(trackId, pi, placement))
                return placementUnreadable(trackId, pi);
            if (placement.isRetired) { continue; }
            if (placement.contentKey.domainKind != DomainKind::StandaloneClip) { continue; }
            activeContentKeys.insert(placement.contentKey);
        }
    }

    for (const auto& key : activeContentKeys) {
        auto* clip = contentRepo->findClip(key);
        if (!clip) {
            return Result<ProjectSnapshot>::failure(Error::fromCode(ErrorCode::UnknownError,
                Loc::format(Loc::get(language, Loc::Keys::kProjectSaveContentMissing),
                            juce::String(static_cast<juce::int64>(key.objectId))).toStdString()));
        }

        const auto& content = clip->content();

        ProjectContentEntry entry;
        entry.contentKey = key;
        entry.sourceId = content.sourceWindow.sourceId;
        entry.lineageParentContentKey = ContentKey{}; // Invalid key for no parent
        entry.sourceWindow = content.sourceWindow;
        entry.detectedKey = content.analysis.detectedKey;
        entry.notes = content.notes;
        entry.noteTopologyInitialized = content.noteTopologyInitialized;
        entry.volumeEnvelope = content.volumeEnvelope;

        // Extract corrected segments from pitch curve
        if (content.analysis.pitchCurve) {
            auto pcSnap = content.analysis.pitchCurve->getSnapshot();
            if (content.analysis.originalF0State == OriginalF0State::Ready && pcSnap->hasOriginalF0Data()) {
                auto& analysis = entry.pitchAnalysis.emplace();
                analysis.hopSize = pcSnap->getHopSize();
                analysis.sampleRate = pcSnap->getSampleRate();
                analysis.originalF0 = pcSnap->getOriginalF0();
                analysis.originalEnergy = pcSnap->getOriginalEnergy();
            }
            const auto& segments = pcSnap->getCorrectionSegments();
            for (const auto& seg : segments) {
                ProjectContentEntry::SegmentEntry segEntry;
                segEntry.startFrame = seg.startFrame;
                segEntry.endFrame = seg.endFrame;
                segEntry.source = static_cast<uint8_t>(seg.source);
                // Always serialize f0Data —HandDraw/LineAnchor segments rely on it
                segEntry.f0Data = seg.f0Data;
                segEntry.baseF0Data = seg.baseF0Data;
                segEntry.retuneSpeed = seg.parameterSnapshot.retuneSpeed;
                segEntry.vibratoDepth = seg.parameterSnapshot.vibratoDepth;
                segEntry.vibratoRate = seg.parameterSnapshot.vibratoRate;
                segEntry.pitchDriftScale = seg.parameterSnapshot.pitchDriftScale;
                segEntry.parametersAuthored = seg.parameterSnapshot.parametersAuthored;
                entry.correctionSegments.push_back(std::move(segEntry));
            }
            entry.erasedRanges = pcSnap->getErasedRanges();
            entry.pitchOriginSeconds = pcSnap->getOriginSeconds();
        }

        // TimeGrid: owner invariant 保证 timeGrid 恒非空，无条件写出
        for (const auto& handle : content.timeGrid->handles()) {
            ProjectContentEntry::TimeGridEntry::HandleEntry he;
            he.id = handle.id;
            he.kind = static_cast<uint8_t>(handle.kind);
            he.sourceSeconds = handle.source_seconds;
            he.outputSeconds = handle.output_seconds;
            he.confidence = static_cast<uint8_t>(handle.confidence);
            entry.timeGrid.handles.push_back(he);
        }

        // Original F0 state
        entry.originalF0State = static_cast<uint8_t>(content.analysis.originalF0State);

        // Pitch shift settings
        entry.pitchShiftSettings.semitone = content.pitchShiftSettings.semitone;
        entry.pitchShiftSettings.cents = content.pitchShiftSettings.cents;

        // Silent gaps
        for (const auto& gap : content.analysis.silentGaps) {
            ProjectContentEntry::SilentGapEntry gapEntry;
            gapEntry.startSample = gap.startSample;
            gapEntry.endSampleExclusive = gap.endSampleExclusive;
            gapEntry.minLevel_dB = gap.minLevel_dB;
            entry.silentGaps.push_back(gapEntry);
        }
        // 分析完成真值：未完成的工程保存时写出 false，读取端不得视为已完成。
        entry.silentGapsAnalyzed = content.analysis.silentGapsAnalyzed;

        // Reference features
        entry.referenceFeatures.status = static_cast<uint8_t>(content.analysis.referenceFeatures.status);
        entry.referenceFeatures.inputFingerprint = content.analysis.referenceFeatures.inputFingerprint;
        entry.referenceFeatures.onsetSeconds = content.analysis.referenceFeatures.onsetSeconds;

        snap.contents.push_back(std::move(entry));
    }

    snap.contents.insert(snap.contents.end(), unloaded_.contents.begin(), unloaded_.contents.end());

    // Sources (from SourceStore), limited to the SourceWindows in this snapshot's clips.
    std::set<uint64_t> sourceIds;
    for (const auto& content : snap.contents) {
        if (content.sourceWindow.sourceId != 0)
            sourceIds.insert(content.sourceWindow.sourceId);
    }

    std::set<uint64_t> unloadedSourceIds;
    for (const auto& source : unloaded_.sources)
        unloadedSourceIds.insert(source.sourceId);

    std::set<uint64_t> capturedSources;
    for (const auto sourceId : sourceIds) {
        SourceStore::SourceSnapshot srcSnap;
        if (!sourceStore->getSnapshot(sourceId, srcSnap)) {
            // 重开时记录在 unloaded_ 里的缺失媒体引用按既有语义保留（mediaMissing=true），其余缺失源为失败。
            if (unloadedSourceIds.count(sourceId) != 0)
                continue;
            return Result<ProjectSnapshot>::failure(Error::fromCode(ErrorCode::UnknownError,
                Loc::format(Loc::get(language, Loc::Keys::kProjectSaveSourceMissing),
                            juce::String(sourceId)).toStdString()));
        }

        ProjectSourceEntry entry;
        entry.sourceId = srcSnap.sourceId;
        entry.displayName = srcSnap.displayName;
        entry.originalImportPath = srcSnap.sourceFilePath.isNotEmpty()
            ? srcSnap.sourceFilePath
            : srcSnap.displayName;

        capturedSources.insert(sourceId);
        snap.sources.push_back(entry);
    }
    for (const auto& source : unloaded_.sources) {
        if (capturedSources.insert(source.sourceId).second)
            snap.sources.emplace_back(source).mediaMissing = true;
    }

    // Tracks and Placements (from StandaloneArrangement)
    for (int trackId = 0; trackId < numTracks; ++trackId) {
        ProjectTrackEntry trackEntry;
        trackEntry.trackId = trackId;
        trackEntry.gain = arrangement->getTrackVolume(trackId);
        trackEntry.mute = arrangement->isTrackMuted(trackId);
        trackEntry.solo = arrangement->isTrackSolo(trackId);
        trackEntry.colour = arrangement->getTrackColour(trackId);

        const int numPlacements = arrangement->getNumPlacements(trackId);
        for (int pi = 0; pi < numPlacements; ++pi) {
            StandaloneArrangement::Placement placement;
            if (!arrangement->getPlacementByIndex(trackId, pi, placement))
                return placementUnreadable(trackId, pi);
            if (placement.isRetired) { continue; }

            ProjectPlacementEntry pEntry;
            pEntry.placementId = placement.placementId;
            pEntry.contentKey = placement.contentKey;
            pEntry.timelineStartSeconds = placement.timelineStartSeconds;
            pEntry.timelineDurationSeconds = placement.durationSeconds;
            pEntry.clipGain = placement.gain;
            pEntry.fadeInDurationSeconds = placement.fadeInDuration;
            pEntry.fadeOutDurationSeconds = placement.fadeOutDuration;
            pEntry.clipInSeconds = placement.clipInSeconds;
            pEntry.name = placement.name;
            trackEntry.placements.push_back(pEntry);
        }

        if (auto it = unloaded_.placements.find(trackId); it != unloaded_.placements.end())
            trackEntry.placements.insert(trackEntry.placements.end(), it->second.begin(), it->second.end());
        snap.tracks.push_back(trackEntry);
    }

    // Selected track/placement for session state
    snap.settings.selectedTrackId = arrangement->getActiveTrackId();
    snap.settings.visibleTrackCount = arrangement->getVisibleTrackCount();

    // Settings
    snap.settings.bpm = processorRef_.getBpm();
    snap.settings.timeSignatureNumerator = processorRef_.getTimeSigNumerator();
    snap.settings.timeSignatureDenominator = processorRef_.getTimeSigDenominator();

    // Header：快照全部校验通过后才生成身份并固化到会话，失败路径不改变头字段。
    snap.header.appVersion = OPENTUNE_VERSION;
    snap.header.projectName = getProjectName();

    // SaveCopy gets a complete identity in its file without initializing the active session's identity.
    auto projectId = cachedProjectId_;
    auto createdAt = cachedCreatedAt_;
    if (projectId.isEmpty()) {
        projectId = ProjectSnapshot::generateProjectId();
        createdAt = ProjectSnapshot::generateTimestamp();
        if (mode == SaveTask::Mode::Save) {
            cachedProjectId_ = projectId;
            cachedCreatedAt_ = createdAt;
        }
    }
    snap.header.projectId = projectId;
    snap.header.createdAt = createdAt;
    snap.header.lastSavedAt = ProjectSnapshot::generateTimestamp();

    return Result<ProjectSnapshot>::success(std::move(snap));
}

// ============================================================================
// 两阶段打开
// ============================================================================

namespace {
static std::shared_ptr<juce::AudioBuffer<float>> loadAudioFile(const juce::File& file, double& outSampleRate)
{
    juce::AudioFormatManager formatManager;
    formatManager.registerBasicFormats();

    auto reader = std::unique_ptr<juce::AudioFormatReader>(formatManager.createReaderFor(file));
    if (!reader) { return nullptr; }

    auto buffer = std::make_shared<juce::AudioBuffer<float>>(
        static_cast<int>(reader->numChannels),
        static_cast<int>(reader->lengthInSamples));
    reader->read(buffer.get(), 0, static_cast<int>(reader->lengthInSamples), 0, true, true);
    outSampleRate = reader->sampleRate;
    return buffer;
}

static std::shared_ptr<const juce::AudioBuffer<float>> cropCanonicalRange(
    const std::shared_ptr<const juce::AudioBuffer<float>>& canonicalBuffer,
    int64_t startSample,
    int64_t endSampleExclusive)
{
    if (canonicalBuffer == nullptr
        || canonicalBuffer->getNumChannels() <= 0
        || canonicalBuffer->getNumSamples() <= 0
        || startSample < 0
        || endSampleExclusive <= startSample
        || startSample >= canonicalBuffer->getNumSamples()) {
        return nullptr;
    }

    const int64_t totalSamples = canonicalBuffer->getNumSamples();
    const int64_t endSample = juce::jmin(totalSamples, endSampleExclusive);
    if (endSample <= startSample)
        return nullptr;

    // 全覆盖范围共享 prepared canonical 存储；子区间才复制切片。
    if (startSample == 0 && endSample == totalSamples)
        return canonicalBuffer;

    const auto rangeSamples = static_cast<int>(endSample - startSample);
    auto rangeBuffer = std::make_shared<juce::AudioBuffer<float>>(
        canonicalBuffer->getNumChannels(), rangeSamples);
    for (int channel = 0; channel < canonicalBuffer->getNumChannels(); ++channel) {
        rangeBuffer->copyFrom(
            channel,
            0,
            *canonicalBuffer,
            channel,
            static_cast<int>(startSample),
            rangeSamples);
    }

    return rangeBuffer;
}

struct WindowedCanonicalAudio
{
    std::shared_ptr<const juce::AudioBuffer<float>> buffer;
    int64_t canonicalBegin{0};
};

// canonical 窗口切片：后台检测与提交安装共用同一几何。
static WindowedCanonicalAudio windowCanonicalAudio(
    const OpenTuneAudioProcessor::PreparedImport& prepared,
    const SourceWindow& sourceWindow)
{
    const double canonicalRate = prepared.canonicalSampleRate;
    // 与 prepareImport 保持相同的最小存储长度：正时长窗口至少保留一个
    // canonical 样本。全覆盖由 cropCanonicalRange 共享 prepared 存储；秒值保持原样。
    const int64_t canonicalBegin =
        TimeCoordinate::secondsToSamplesNearest(sourceWindow.sourceStartSeconds, canonicalRate)
        - prepared.canonicalFirstSample;
    const int64_t canonicalEnd = std::max(canonicalBegin + 1,
        TimeCoordinate::secondsToSamplesNearest(sourceWindow.sourceEndSeconds, canonicalRate)
        - prepared.canonicalFirstSample);
    return {cropCanonicalRange(prepared.canonicalAudioBuffer, canonicalBegin, canonicalEnd),
            canonicalBegin};
}

static const ProjectSession::PreparedProjectSource* findPreparedSource(
    const std::vector<ProjectSession::PreparedProjectSource>& sources, uint64_t sourceId)
{
    const auto it = std::find_if(sources.begin(), sources.end(),
        [sourceId](const ProjectSession::PreparedProjectSource& source) {
            return source.sourceId == sourceId;
        });
    return it == sources.end() ? nullptr : &*it;
}
} // namespace

Result<ProjectSession::PreparedOpen> ProjectSession::prepareOpen(const juce::File& file, Language language)
{
    ProjectPersistence persistence(language);
    auto readResult = persistence.readProjectFile(file);
    if (!readResult.ok())
        return Result<PreparedOpen>::failure(readResult.error());

    PreparedOpen preparedOpen;
    preparedOpen.snapshot = std::move(readResult).value();
    preparedOpen.projectFile = file;
    preparedOpen.language = language;
    preparedOpen.sources.reserve(preparedOpen.snapshot.sources.size());

    const auto projectDirectory = file.getParentDirectory();
    for (const auto& sourceEntry : preparedOpen.snapshot.sources) {
        juce::File audioFile;
        if (sourceEntry.relativeMediaPath.isNotEmpty())
            audioFile = projectDirectory.getChildFile(sourceEntry.relativeMediaPath);

        if (!audioFile.existsAsFile() && sourceEntry.originalImportPath.isNotEmpty())
            audioFile = juce::File(sourceEntry.originalImportPath);

        const bool exists = audioFile.existsAsFile();
        double loadedSampleRate = 0.0;
        auto audioBuffer = exists ? loadAudioFile(audioFile, loadedSampleRate) : nullptr;
        if (!audioBuffer) {
            preparedOpen.skippedMedia.push_back({audioFile.getFullPathName(), !exists});
            AppLogger::log("ProjectSession: Failed to load audio for source "
                + juce::String(sourceEntry.sourceId) + " (" + sourceEntry.displayName + "), skipping");
            continue;
        }

        PreparedProjectSource preparedSource;
        preparedSource.sourceId = sourceEntry.sourceId;
        const auto sourceFilePath = audioFile.getFullPathName();
        if (!OpenTuneAudioProcessor::prepareImport(
                std::move(*audioBuffer), loadedSampleRate, sourceEntry.displayName,
                sourceFilePath, preparedSource.preparedImport, "project-open", false)) {
            // 文件读到了，但运行时准备拒绝了这个源：媒体事实里记为不可读。
            preparedOpen.skippedMedia.push_back({sourceFilePath, false});
            AppLogger::log("ProjectSession: prepareImport rejected source "
                + juce::String(sourceEntry.sourceId) + " (" + sourceEntry.displayName + "), skipping");
            continue;
        }
        preparedOpen.sources.push_back(std::move(preparedSource));
    }

    // 静音段分析未完成的 clip 在后台按自身 canonical 窗口检测一次；
    // 已完成（含零静音段）的 clip 直接沿用存档结果。
    for (auto& contentEntry : preparedOpen.snapshot.contents) {
        if (contentEntry.silentGapsAnalyzed)
            continue;
        if (contentEntry.sourceId == 0 || !contentEntry.sourceWindow.isValid())
            continue;
        const auto* source = findPreparedSource(preparedOpen.sources, contentEntry.sourceId);
        if (source == nullptr)
            continue;
        const auto windowed = windowCanonicalAudio(source->preparedImport, contentEntry.sourceWindow);
        if (windowed.buffer == nullptr)
            continue;
        contentEntry.silentGaps.clear();
        for (const auto& gap : SilentGapDetector::detectAllGapsAdaptive(*windowed.buffer))
            contentEntry.silentGaps.push_back({gap.startSample, gap.endSampleExclusive, gap.minLevel_dB});
        contentEntry.silentGapsAnalyzed = true;
    }

    return Result<PreparedOpen>::success(std::move(preparedOpen));
}

ProjectSession::OpenCommitPolicy ProjectSession::captureOpenCommitPolicy(bool discardUnsaved) const noexcept
{
    return { dirtyGeneration_, dirty_, discardUnsaved };
}

Result<ProjectSession::OpenedProjectFacts> ProjectSession::commitPreparedOpen(PreparedOpen&& preparedOpen,
                                                                            const OpenCommitPolicy& policy)
{
    auto& snapshot = preparedOpen.snapshot;

    if (dirtyGeneration_ != policy.dirtyGeneration
        || (policy.wasDirty && !policy.discardUnsaved)
        || (dirty_ && !policy.discardUnsaved)) {
        return Result<OpenedProjectFacts>::failure(
            Error(ErrorCode::OperationCancelled, "The project changed while it was opening", "project_dirty"));
    }

    // 清空当前状态
    auto* sourceStore = processorRef_.getSourceStore();
    auto* contentRepo = processorRef_.getStandaloneContentRepository();
    auto* arrangement = processorRef_.getStandaloneArrangement();

    // All three stores are essential for committing a project.
    if (!sourceStore || !contentRepo || !arrangement) {
        AppLogger::error("ProjectSession: Cannot commit project —one or more core stores are unavailable");
        return Result<OpenedProjectFacts>::failure(
            Error::fromCode(ErrorCode::InvalidParameter,
                Loc::get(preparedOpen.language, Loc::Keys::kProjectCoreStoresUnavailable).toStdString()));
    }

    if (auto* crs = processorRef_.getContentRenderService())
        crs->drainRenderWorker();

    sourceStore->clear();
    contentRepo->clear();
    arrangement->clear();

    processorRef_.getUndoManager().clear();

    // Clear CRS derived state (playback sources, render caches, stretchers,
    // time stretch cache) to prevent cross-project key collisions.
    if (auto* crs = processorRef_.getContentRenderService())
        crs->clearAll();
    processorRef_.clearContentTransientState();

    unloaded_ = {};
    // 1. 重建 Sources（SourceStore 只保存源身份/元数据与实际采样率，不持有 PCM）
    for (auto& preparedSource : preparedOpen.sources) {
        auto& prepared = preparedSource.preparedImport;

        SourceStore::CreateSourceRequest req;
        req.displayName = prepared.displayName;
        req.sourceFilePath = prepared.sourceFilePath;
        req.sampleRate = prepared.nativeSource.sampleRate;

        if (sourceStore->createSource(req, preparedSource.sourceId) == 0) {
            preparedOpen.skippedMedia.push_back({prepared.sourceFilePath, false});
            AppLogger::log("ProjectSession: Failed to create source "
                + juce::String(preparedSource.sourceId) + " (" + prepared.displayName + "), skipping");
            continue;
        }
    }
    for (auto& source : snapshot.sources) {
        if (!sourceStore->containsSource(source.sourceId)) {
            sourceStore->reserveSourceId(source.sourceId);
            unloaded_.sources.push_back(std::move(source));
        }
    }

    // 2. 重建 Clips (from StandaloneContentRepository)
    const auto restoreClip = [&](ProjectContentEntry& contentEntry) -> bool {
        if (contentEntry.sourceId == 0 || !contentEntry.sourceWindow.isValid()) {
            AppLogger::log("ProjectSession: Invalid source window for clip "
                + juce::String(static_cast<juce::int64>(contentEntry.contentKey.objectId)) + ", skipping");
            return false;
        }

        SourceStore::SourceSnapshot sourceSnapshot;
        if (!sourceStore->getSnapshot(contentEntry.sourceId, sourceSnapshot)
            || sourceSnapshot.sampleRate <= 0.0) {
            AppLogger::log("ProjectSession: Source " + juce::String(contentEntry.sourceId)
                + " not found for clip "
                + juce::String(static_cast<juce::int64>(contentEntry.contentKey.objectId)) + ", skipping");
            return false;
        }

        // 复用后台阶段准备好的 per-source canonical，而不是每个 clip 重做整段 SRC。
        const auto* preparedSource = findPreparedSource(preparedOpen.sources, contentEntry.sourceId);
        if (preparedSource == nullptr
            || preparedSource->preparedImport.canonicalAudioBuffer == nullptr
            || preparedSource->preparedImport.canonicalSampleRate <= 0.0) {
            AppLogger::log("ProjectSession: Prepared audio missing for source "
                + juce::String(contentEntry.sourceId) + ", skipping");
            return false;
        }

        const auto& prepared = preparedSource->preparedImport;
        const double canonicalRate = prepared.canonicalSampleRate;

        const auto windowed = windowCanonicalAudio(prepared, contentEntry.sourceWindow);
        if (windowed.buffer == nullptr) {
            AppLogger::log("ProjectSession: Invalid source window for clip "
                + juce::String(static_cast<juce::int64>(contentEntry.contentKey.objectId)) + ", skipping");
            return false;
        }

        ContentKey clipKey = contentRepo->createClip(contentEntry.contentKey.objectId);
        if (!clipKey.isValid()) {
            AppLogger::log("ProjectSession: Failed to create clip " + juce::String(static_cast<juce::int64>(contentEntry.contentKey.objectId)));
            return false;
        }

        auto* clip = contentRepo->findClip(clipKey);
        if (!clip) return false;

        // 应用存储元数据与音频数据（保存的窗口秒值与 native 来源原样恢复）
        clip->applyImportedSource(contentEntry.sourceWindow, prepared.nativeSource,
                                  prepared.canonicalFirstSample + windowed.canonicalBegin);
        clip->applyAudioBuffer(windowed.buffer, canonicalRate);

        // 应用 notes（持久化 topology 状态随 notes 提交一并恢复）
        clip->applyNotes(contentEntry.notes, contentEntry.noteTopologyInitialized);

        // 恢复 envelope（revision 不落盘，恢复端由 owner 推进新 revision）
        clip->applyVolumeEnvelope(contentEntry.volumeEnvelope);

        // 应用 detectedKey
        clip->applyDetectedKey(contentEntry.detectedKey);

        auto pitchCurve = std::make_shared<PitchCurve>();
        pitchCurve->setOriginSeconds(contentEntry.pitchOriginSeconds);
        if (auto& analysis = contentEntry.pitchAnalysis) {
            pitchCurve->replaceOriginalAnalysis(std::move(analysis->originalF0),
                std::move(analysis->originalEnergy), analysis->hopSize, analysis->sampleRate);
        }

        // 直接恢复保存的段；手绘编辑入口会按当前有声帧重新裁剪。
        std::vector<PitchCorrectionSegment> segments;
        segments.reserve(contentEntry.correctionSegments.size());
        for (auto& seg : contentEntry.correctionSegments) {
            auto& restored = segments.emplace_back();
            restored.startFrame = seg.startFrame;
            restored.endFrame = seg.endFrame;
            restored.source = static_cast<PitchCorrectionSegment::Source>(seg.source);
            restored.f0Data = std::move(seg.f0Data);
            restored.baseF0Data = std::move(seg.baseF0Data);
            restored.parameterSnapshot = {seg.retuneSpeed, seg.vibratoDepth, seg.vibratoRate,
                                          seg.pitchDriftScale, seg.parametersAuthored};
        }
        normalizeLoadedCorrectionSegmentLengths(segments);
        pitchCurve->replaceCorrectionSegments(segments);
        if (!contentEntry.erasedRanges.empty()) {
            const auto endFrame = std::max_element(
                contentEntry.erasedRanges.begin(), contentEntry.erasedRanges.end(),
                [](const auto& a, const auto& b) {
                    return a.endFrameExclusive < b.endFrameExclusive;
                })->endFrameExclusive;
            pitchCurve->replaceErasedRangesInRange(0, endFrame, contentEntry.erasedRanges);
        }
        if (contentEntry.pitchAnalysis) {
            clip->applyOriginalF0(std::move(pitchCurve));
        } else {
            clip->applyPitchCurve(std::move(pitchCurve));
            auto state = static_cast<OriginalF0State>(contentEntry.originalF0State);
            if (state == OriginalF0State::Ready || state == OriginalF0State::Extracting)
                state = OriginalF0State::NotRequested;
            clip->applyOriginalF0State(state);
        }

        // 恢复保存的 TimeGrid（原样恢复，不按窗口时长改写）；
        // handles 缺失时保留 applyAudioBuffer 按权威窗口时长建立的 identity。
        if (!contentEntry.timeGrid.handles.empty()) {
            std::vector<TimeHandle> handles;
            for (const auto& he : contentEntry.timeGrid.handles) {
                TimeHandle th;
                th.id = static_cast<uint64_t>(he.id);
                th.kind = static_cast<HandleKind>(he.kind);
                th.source_seconds = he.sourceSeconds;
                th.output_seconds = he.outputSeconds;
                th.confidence = static_cast<Confidence>(static_cast<uint8_t>(he.confidence));
                handles.push_back(th);
            }
            auto tgSnapshot = TimeGridSnapshot::makeFromHandles(std::move(handles));
            if (tgSnapshot == nullptr) {
                AppLogger::log("ProjectSession: Invalid time grid for clip "
                    + juce::String(static_cast<juce::int64>(contentEntry.contentKey.objectId))
                    + ", keeping audio-derived identity");
            } else {
                clip->applyTimeGrid(std::move(tgSnapshot));
            }
        }

        // 恢复 Pitch shift settings
        PitchShiftSettings pitchShift;
        pitchShift.semitone = contentEntry.pitchShiftSettings.semitone;
        pitchShift.cents = contentEntry.pitchShiftSettings.cents;
        clip->applyPitchShiftSettings(pitchShift);

        // 恢复 Silent gaps（分析结果经 owner 提交）
        std::vector<SilentGap> silentGaps;
        for (const auto& gapEntry : contentEntry.silentGaps) {
            SilentGap gap;
            gap.startSample = gapEntry.startSample;
            gap.endSampleExclusive = gapEntry.endSampleExclusive;
            gap.minLevel_dB = gapEntry.minLevel_dB;
            silentGaps.push_back(gap);
        }
        clip->applySilentGaps(std::move(silentGaps), contentEntry.silentGapsAnalyzed);

        // 恢复 Reference features
        ReferenceFeatureSet refFeatures;
        refFeatures.status = static_cast<ReferenceFeatureStatus>(contentEntry.referenceFeatures.status);
        refFeatures.inputFingerprint = contentEntry.referenceFeatures.inputFingerprint;
        refFeatures.onsetSeconds = contentEntry.referenceFeatures.onsetSeconds;
        clip->applyReferenceFeatures(refFeatures);
        return true;
    };
    for (auto& content : snapshot.contents) {
        if (!restoreClip(content)) {
            contentRepo->reserveClipId(content.contentKey.objectId);
            unloaded_.contents.push_back(std::move(content));
        }
    }

    // 3. 重建 Tracks & Placements
    for (const auto& trackEntry : snapshot.tracks) {
        const int trackId = trackEntry.trackId;
        arrangement->setTrackVolume(trackId, trackEntry.gain);
        arrangement->setTrackMuted(trackId, trackEntry.mute);
        arrangement->setTrackSolo(trackId, trackEntry.solo);
        arrangement->setTrackColour(trackId, trackEntry.colour);

        const auto restorePlacement = [&](const ProjectPlacementEntry& pEntry) {
            // Verify clip exists
            if (!contentRepo->findClip(pEntry.contentKey)) {
                AppLogger::log("ProjectSession: Clip "
                    + juce::String(static_cast<juce::int64>(pEntry.contentKey.objectId))
                    + " not found for placement " + juce::String(pEntry.placementId) + ", skipping");
                return false;
            }

            StandaloneArrangement::Placement placement;
            placement.placementId = pEntry.placementId;
            placement.contentKey = pEntry.contentKey;
            placement.timelineStartSeconds = pEntry.timelineStartSeconds;
            placement.durationSeconds = pEntry.timelineDurationSeconds;
            placement.gain = pEntry.clipGain;
            placement.fadeInDuration = pEntry.fadeInDurationSeconds;
            placement.fadeOutDuration = pEntry.fadeOutDurationSeconds;
            placement.clipInSeconds = pEntry.clipInSeconds;
            placement.name = pEntry.name;

            return arrangement->insertPlacement(trackId, placement);
        };
        for (const auto& placement : trackEntry.placements) {
            if (!restorePlacement(placement)) {
                arrangement->reservePlacementId(placement.placementId);
                unloaded_.placements[trackId].push_back(placement);
            }
        }
    }

    arrangement->setActiveTrack(snapshot.settings.selectedTrackId);

    std::vector<LoadedTrackVisibilityHint> visibilityHints;
    visibilityHints.reserve(snapshot.tracks.size());
    for (const auto& trackEntry : snapshot.tracks) {
        LoadedTrackVisibilityHint hint;
        hint.trackId = trackEntry.trackId;
        hint.hasPlacements = !trackEntry.placements.empty();
        hint.mute = trackEntry.mute;
        hint.solo = trackEntry.solo;
        hint.gain = trackEntry.gain;
        visibilityHints.push_back(hint);
    }
    arrangement->setVisibleTrackCount(resolveLoadedVisibleTrackCount(
        snapshot.settings.visibleTrackCount,
        snapshot.settings.selectedTrackId,
        visibilityHints));

    // 恢复工程设置
    processorRef_.setBpm(snapshot.settings.bpm);
    processorRef_.setTimeSignature(snapshot.settings.timeSignatureNumerator,
                                   snapshot.settings.timeSignatureDenominator);

    // 每份内容只发布一次播放源。已恢复的分析直接参与渲染，无分析才请求提取。
    std::set<ContentKey> uniqueKeys;
    for (int trackId = 0; trackId < OpenTuneAudioProcessor::MAX_TRACKS; ++trackId)
    {
        const int placementCount = getStandalonePlacementCount(processorRef_, trackId);
        for (int placementIdx = 0; placementIdx < placementCount; ++placementIdx)
        {
            ContentKey key = getStandaloneContentKey(processorRef_, trackId, placementIdx);
            if (!key.isValid() || !uniqueKeys.insert(key).second) continue;

            if (auto snap = processorRef_.getContentSnapshot(key))
            {
                if (snap->nativeSource.buffer && snap->audioBuffer && snap->audioBuffer->getNumSamples() > 0)
                {
                    auto* crs = processorRef_.getContentRenderService();
                    auto readSource = makePlaybackReadSource(
                        key, snap, snap->nativeSource, snap->audioBuffer, snap->audioSampleRate,
                        snap->firstCanonicalSample,
                        crs->getOrCreateRenderCache(key), crs->getTimeStretchCache());
                    crs->publishPlaybackSource(key, std::move(readSource));
                }
                if (snap->originalF0State == OriginalF0State::Ready) {
                    processorRef_.requestFullContentRender(key);
                    continue;
                }
            }

            OpenTuneAudioProcessor::ContentRefreshRequest refreshRequest;
            refreshRequest.contentKey = key;
            refreshRequest.preserveCorrectionsOutsideChangedRange = true;
            processorRef_.requestContentRefresh(refreshRequest);
        }
    }

    // Restored placements were inserted before their CRS source views existed.
    processorRef_.refreshStandalonePlaybackSnapshot();

    currentProjectFile_ = preparedOpen.projectFile;
    cachedProjectId_ = snapshot.header.projectId;
    cachedCreatedAt_ = snapshot.header.createdAt;
    clearDirty();
    pushRecentProject(preparedOpen.projectFile);

    return Result<OpenedProjectFacts>::success({std::move(preparedOpen.skippedMedia)});
}

// ============================================================================
// 分步保存
// ============================================================================

Result<ProjectSession::SaveTask> ProjectSession::prepareSave(const juce::File& targetFile, SaveTask::Mode mode)
{
    auto snapshot = captureSnapshot(mode);
    if (!snapshot.ok())
        return Result<SaveTask>::failure(snapshot.error());

    SaveTask task;
    task.snapshot = std::move(snapshot).value();
    task.snapshot.header.projectName = targetFile.getFileNameWithoutExtension();
    task.targetFile = targetFile;
#if JUCE_IOS
    // iPadOS 的 Documents 在“文件”App 中可见；以点开头的目录会被隐藏，用户只看到 .otproj。
    const juce::String mediaPrefix = ".";
#else
    const juce::String mediaPrefix;
#endif
    task.mediaDirectory = targetFile.getParentDirectory().getChildFile(
        mediaPrefix + targetFile.getFileNameWithoutExtension() + "_Media");
    task.language = LocalizationManager::getInstance().resolveLanguage();
    task.mode = mode;
    task.dirtyGeneration = dirtyGeneration_;
    return Result<SaveTask>::success(std::move(task));
}

void ProjectSession::commitSave(const juce::File& file, SaveTask::Mode mode, uint64_t snapshotGeneration)
{
    if (mode == SaveTask::Mode::Copy)
        return;

    currentProjectFile_ = file;
    if (dirtyGeneration_ == snapshotGeneration)
        clearDirty();
    pushRecentProject(file);
}

Result<void> ProjectSession::executeSaveToFile(SaveTask& task, SavePolicy policy)
{
    // 1. Copy media files (pure file I/O)
    if (task.targetFile != juce::File{} && task.mediaDirectory != juce::File{}) {
        auto mediaResult = copyMediaToProjectDirectory(task.snapshot, task.mediaDirectory, task.language);
        if (!mediaResult.ok()) {
            return mediaResult;
        }
    }

    // 2. Write .otproj into a temporary file of the target directory, then put it in place: the target keeps its
    // content when anything fails, and NoReplace never replaces one that exists.
    const auto writeFailed = [&task] {
        return Result<void>::failure(
            Error::fromCode(ErrorCode::UnknownError,
                Loc::format(Loc::get(task.language, Loc::Keys::kProjectWriteFailed),
                            task.targetFile.getFullPathName()).toStdString()));
    };
    juce::TemporaryFile temporary(task.targetFile);
    ProjectPersistence persistence(task.language);
    if (!persistence.writeProjectFile(task.snapshot, temporary.getFile()))
        return writeFailed();
    const auto committed = commitFileAtomically(temporary.getFile(), task.targetFile, policy == SavePolicy::Replace);
    if (committed == FileCommitResult::Done)
        return Result<void>::success();
    if (committed == FileCommitResult::TargetExists)
        return Result<void>::failure(
            Error(ErrorCode::UnknownError, "a file exists at the target", "target_exists"));
    return writeFailed();
}

// ============================================================================
// 媒体复制
// ============================================================================

juce::String ProjectSession::generateMediaFileName(const ProjectSourceEntry& source, uint64_t hash)
{
    const auto extension = juce::File(source.originalImportPath).getFileExtension();
    return juce::String(source.sourceId) + "_" + juce::String::toHexString(hash).paddedLeft('0', 16)
        + (extension.isEmpty() ? ".wav" : extension);
}

Result<void> ProjectSession::copyMediaToProjectDirectory(ProjectSnapshot& snapshot,
                                                          const juce::File& mediaDir,
                                                          Language language)
{
    if (mediaDir == juce::File{}) {
        return Result<void>::failure(
            Error::fromCode(ErrorCode::InvalidParameter,
                            Loc::get(language, Loc::Keys::kProjectNoMediaDirectory).toStdString()));
    }

    if (!mediaDir.createDirectory().wasOk()) {
        return Result<void>::failure(
            Error::fromCode(ErrorCode::UnknownError,
                Loc::format(Loc::get(language, Loc::Keys::kProjectMediaDirectoryCreateFailed),
                            mediaDir.getFullPathName()).toStdString()));
    }

    for (auto& srcEntry : snapshot.sources) {
        if (srcEntry.mediaMissing) continue;
        juce::File sourceFile;

        if (srcEntry.originalImportPath.isNotEmpty()) {
            sourceFile = juce::File(srcEntry.originalImportPath);
        }

        if (!sourceFile.existsAsFile()) {
            return Result<void>::failure(
                Error::fromCode(ErrorCode::UnknownError,
                    Loc::format(Loc::get(language, Loc::Keys::kProjectSourceFileNotFoundForCopy),
                                srcEntry.originalImportPath).toStdString()));
        }

        const auto copyFailed = [&](const juce::File& destination) {
            return Result<void>::failure(Error::fromCode(ErrorCode::UnknownError,
                Loc::format(Loc::get(language, Loc::Keys::kProjectMediaCopyFailed),
                            sourceFile.getFullPathName(), destination.getFullPathName()).toStdString()));
        };
        juce::FileInputStream input(sourceFile);
        if (!input.openedOk()) return copyFailed(mediaDir);
        uint64_t hash = 14695981039346656037ULL;
        unsigned char block[65536];
        while (const int count = input.read(block, sizeof(block))) {
            if (count < 0) return copyFailed(mediaDir);
            for (int i = 0; i < count; ++i)
                hash = (hash ^ block[i]) * 1099511628211ULL;
        }
        if (input.getStatus().failed() || input.getPosition() != input.getTotalLength())
            return copyFailed(mediaDir);

        const auto destFileName = generateMediaFileName(srcEntry, hash);
        const auto destFile = mediaDir.getChildFile(destFileName);
        if (!destFile.existsAsFile()) {
            juce::TemporaryFile temporaryFile(destFile);
            if (!sourceFile.copyFileTo(temporaryFile.getFile()) || !temporaryFile.overwriteTargetFileWithTemporary())
                return copyFailed(destFile);
        }

        srcEntry.relativeMediaPath = mediaDir.getFileName() + "/" + destFileName;
    }

    return Result<void>::success();
}

// ============================================================================
// 最近工程管理
// ============================================================================

void ProjectSession::pushRecentProject(const juce::File& file)
{
    appPreferencesRef_.pushRecentProject(file.getFullPathName());
}

std::vector<juce::File> ProjectSession::getRecentProjects() const
{
    std::vector<juce::File> result;
    const auto paths = appPreferencesRef_.getRecentProjects();
    for (const auto& p : paths) {
        juce::File f(p);
        if (f.existsAsFile()) { result.push_back(f); }
    }
    return result;
}

} // namespace OpenTune
