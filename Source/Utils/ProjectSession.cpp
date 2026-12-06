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

uint64_t ProjectSession::getDirtyGeneration() const noexcept { return dirtyGeneration_; }

// ============================================================================
// 快照抓取
// ============================================================================

ProjectSnapshot ProjectSession::captureSnapshot(SaveTask::Mode mode) const
{
    ProjectSnapshot snap;

    // Header
    snap.header.projectFormatVersion = ProjectPersistence::kCurrentProjectFormatVersion;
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

    // Core stores
    auto* sourceStore = processorRef_.getSourceStore();
    auto* contentRepo = processorRef_.getStandaloneContentRepository();
    auto* arrangement = processorRef_.getStandaloneArrangement();

    // All three stores are essential for a valid snapshot
    if (!sourceStore || !contentRepo || !arrangement) {
        AppLogger::error("ProjectSession: Cannot capture snapshot —one or more core stores are unavailable");
        return ProjectSnapshot{};  // Empty snapshot
    }

    // Clips (from StandaloneContentRepository) —collect all ContentKeys referenced by placements
    std::set<ContentKey> activeContentKeys;
    int numTracks = arrangement->getNumTracks();
    for (int trackId = 0; trackId < numTracks; ++trackId) {
        const int numPlacements = arrangement->getNumPlacements(trackId);
        for (int pi = 0; pi < numPlacements; ++pi) {
            StandaloneArrangement::Placement placement;
            if (!arrangement->getPlacementByIndex(trackId, pi, placement)) { continue; }
            if (placement.isRetired) { continue; }
            if (placement.contentKey.domainKind != DomainKind::StandaloneClip) { continue; }
            activeContentKeys.insert(placement.contentKey);
        }
    }

    for (const auto& key : activeContentKeys) {
        auto* clip = contentRepo->findClip(key);
        if (!clip) { continue; }

        const auto& content = clip->content();

        ProjectContentEntry entry;
        entry.contentKey = key;
        entry.sourceId = content.sourceWindow.sourceId;
        entry.retired = false;
        entry.lineageParentContentKey = ContentKey{}; // Invalid key for no parent
        entry.sourceWindow = content.sourceWindow;
        entry.detectedKey = content.analysis.detectedKey;
        entry.notes = content.notes;
        entry.noteTopologyInitialized = content.noteTopologyInitialized;
        entry.volumeEnvelope = content.volumeEnvelope;

        // Extract corrected segments from pitch curve
        if (content.analysis.pitchCurve) {
            auto pcSnap = content.analysis.pitchCurve->getSnapshot();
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
                entry.correctionSegments.push_back(segEntry);
            }
            entry.erasedRanges = pcSnap->getErasedRanges();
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

        // Reference features
        entry.referenceFeatures.analysisRevision = content.analysis.referenceFeatures.analysisRevision;
        entry.referenceFeatures.status = static_cast<uint8_t>(content.analysis.referenceFeatures.status);
        entry.referenceFeatures.producer = static_cast<uint8_t>(content.analysis.referenceFeatures.producer);
        entry.referenceFeatures.inputFingerprint = content.analysis.referenceFeatures.inputFingerprint;
        entry.referenceFeatures.sourceDurationSeconds = content.analysis.referenceFeatures.sourceDurationSeconds;
        entry.referenceFeatures.errorMessage = content.analysis.referenceFeatures.errorMessage;
        entry.referenceFeatures.pitchNotes = content.analysis.referenceFeatures.pitch.notes;
        for (const auto& anchor : content.analysis.referenceFeatures.timing.anchors) {
            ProjectContentEntry::ReferenceFeatureEntry::TimingAnchorEntry anchorEntry;
            anchorEntry.anchorId = anchor.anchorId;
            anchorEntry.sourceSeconds = anchor.sourceSeconds;
            anchorEntry.strength = anchor.strength;
            anchorEntry.kind = static_cast<uint8_t>(anchor.kind);
            anchorEntry.confidence = anchor.confidence;
            entry.referenceFeatures.timingAnchors.push_back(anchorEntry);
        }

        snap.contents.push_back(entry);
    }

    // Sources (from SourceStore), limited to the SourceWindows in this snapshot's clips.
    std::set<uint64_t> sourceIds;
    for (const auto& content : snap.contents) {
        if (content.sourceWindow.sourceId != 0)
            sourceIds.insert(content.sourceWindow.sourceId);
    }

    for (const auto sourceId : sourceIds) {
        SourceStore::SourceSnapshot srcSnap;
        if (!sourceStore->getSnapshot(sourceId, srcSnap)) { continue; }

        ProjectSourceEntry entry;
        entry.sourceId = srcSnap.sourceId;
        entry.displayName = srcSnap.displayName;
        entry.originalImportPath = srcSnap.sourceFilePath.isNotEmpty()
            ? srcSnap.sourceFilePath
            : srcSnap.displayName;
        entry.sampleRate = srcSnap.sampleRate;
        entry.numChannels = srcSnap.numChannels;
        entry.lengthSamples = srcSnap.numSamples;
        entry.lengthSeconds = (srcSnap.sampleRate > 0.0)
            ? TimeCoordinate::samplesToSeconds(srcSnap.numSamples, srcSnap.sampleRate) : 0.0;
        entry.contentHash = juce::String::toHexString(static_cast<juce::int64>(srcSnap.sourceId));
        entry.fileSizeBytes = 0; // Unknown until file copy

        snap.sources.push_back(entry);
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
            if (!arrangement->getPlacementByIndex(trackId, pi, placement)) { continue; }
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

        snap.tracks.push_back(trackEntry);
    }

    // Selected track/placement for session state
    snap.settings.selectedTrackId = arrangement->getActiveTrackId();
    snap.settings.visibleTrackCount = arrangement->getVisibleTrackCount();

    // Settings
    snap.settings.bpm = processorRef_.getBpm();
    snap.settings.timeSignatureNumerator = processorRef_.getTimeSigNumerator();
    snap.settings.timeSignatureDenominator = processorRef_.getTimeSigDenominator();
    snap.settings.sampleRate = processorRef_.getSampleRate();

    return snap;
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
        preparedSource.displayName = sourceEntry.displayName;
        preparedSource.sourceFilePath = audioFile.getFullPathName();
        preparedSource.audioBuffer = std::move(audioBuffer);
        preparedSource.sampleRate = loadedSampleRate;
        preparedOpen.sources.push_back(std::move(preparedSource));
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
    const auto& snapshot = preparedOpen.snapshot;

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

    for (auto& preparedSource : preparedOpen.sources) {
        preparedSource.importPrepared = processorRef_.prepareImport(
            std::move(*preparedSource.audioBuffer), preparedSource.sampleRate,
            preparedSource.displayName, preparedSource.sourceFilePath,
            preparedSource.preparedImport, "project-open");
        if (!preparedSource.importPrepared) {
            // 文件读到了，但运行时准备拒绝了这个源：媒体事实里记为不可读。
            preparedOpen.skippedMedia.push_back({preparedSource.sourceFilePath, false});
            AppLogger::log("ProjectSession: prepareImport rejected source "
                + juce::String(preparedSource.sourceId) + " (" + preparedSource.displayName + "), skipping");
        }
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

    // 1. 重建 Sources（SourceStore 始终保存原率原始 PCM 与实际采样率）
    for (auto& preparedSource : preparedOpen.sources) {
        if (!preparedSource.importPrepared)
            continue;
        auto& prepared = preparedSource.preparedImport;

        SourceStore::CreateSourceRequest req;
        req.displayName = prepared.displayName;
        req.sourceFilePath = prepared.sourceFilePath;
        req.audioBuffer = prepared.nativeSource.buffer;
        req.sampleRate = prepared.nativeSource.sampleRate;

        if (sourceStore->createSource(req, preparedSource.sourceId) == 0) {
            AppLogger::log("ProjectSession: Failed to create source "
                + juce::String(preparedSource.sourceId) + " (" + prepared.displayName + "), skipping");
            continue;
        }
    }

    // 2. 重建 Clips (from StandaloneContentRepository)
    for (const auto& contentEntry : snapshot.contents) {
        if (contentEntry.sourceId == 0 || !contentEntry.sourceWindow.isValid()) {
            AppLogger::log("ProjectSession: Invalid source window for clip "
                + juce::String(static_cast<juce::int64>(contentEntry.contentKey.objectId)) + ", skipping");
            continue;
        }

        SourceStore::SourceSnapshot sourceSnapshot;
        if (!sourceStore->getSnapshot(contentEntry.sourceId, sourceSnapshot)
            || sourceSnapshot.sampleRate <= 0.0) {
            AppLogger::log("ProjectSession: Source " + juce::String(contentEntry.sourceId)
                + " not found for clip "
                + juce::String(static_cast<juce::int64>(contentEntry.contentKey.objectId)) + ", skipping");
            continue;
        }

        // 复用 prepareImport 准备好的 per-source canonical，而不是每个 clip 重做整段 SRC。
        const auto preparedIt = std::find_if(
            preparedOpen.sources.begin(), preparedOpen.sources.end(),
            [&contentEntry](const PreparedProjectSource& source) {
                return source.sourceId == contentEntry.sourceId && source.importPrepared;
            });
        if (preparedIt == preparedOpen.sources.end()
            || preparedIt->preparedImport.canonicalAudioBuffer == nullptr
            || preparedIt->preparedImport.canonicalSampleRate <= 0.0) {
            AppLogger::log("ProjectSession: Prepared audio missing for source "
                + juce::String(contentEntry.sourceId) + ", skipping");
            continue;
        }

        const auto& prepared = preparedIt->preparedImport;
        const double canonicalRate = prepared.canonicalSampleRate;

        // 与 prepareImport 保持相同的最小存储长度：正时长窗口至少保留一个
        // canonical 样本。全覆盖由 cropCanonicalRange 共享 prepared 存储；秒值保持原样。
        const int64_t canonicalBegin =
            TimeCoordinate::secondsToSamplesNearest(
                contentEntry.sourceWindow.sourceStartSeconds, canonicalRate)
            - prepared.canonicalFirstSample;
        const int64_t canonicalEnd = std::max(canonicalBegin + 1,
            TimeCoordinate::secondsToSamplesNearest(
                contentEntry.sourceWindow.sourceEndSeconds, canonicalRate)
            - prepared.canonicalFirstSample);
        auto windowedBuffer = cropCanonicalRange(
            prepared.canonicalAudioBuffer, canonicalBegin, canonicalEnd);
        if (windowedBuffer == nullptr) {
            AppLogger::log("ProjectSession: Invalid source window for clip "
                + juce::String(static_cast<juce::int64>(contentEntry.contentKey.objectId)) + ", skipping");
            continue;
        }

        ContentKey clipKey = contentRepo->createClip(contentEntry.contentKey.objectId);
        if (!clipKey.isValid()) {
            AppLogger::log("ProjectSession: Failed to create clip " + juce::String(static_cast<juce::int64>(contentEntry.contentKey.objectId)));
            continue;
        }

        auto* clip = contentRepo->findClip(clipKey);
        if (!clip) { continue; }

        // 应用存储元数据与音频数据（保存的窗口秒值与 native 来源原样恢复）
        clip->applyImportedSource(contentEntry.sourceWindow, prepared.nativeSource,
                                  prepared.canonicalFirstSample + canonicalBegin);
        clip->applyAudioBuffer(windowedBuffer, canonicalRate);

        // 应用 notes（持久化 topology 状态随 notes 提交一并恢复）
        clip->applyNotes(contentEntry.notes, contentEntry.noteTopologyInitialized);

        // 恢复 envelope（revision 不落盘，恢复端由 owner 推进新 revision）
        clip->applyVolumeEnvelope(contentEntry.volumeEnvelope);

        // 应用 detectedKey
        clip->applyDetectedKey(contentEntry.detectedKey);

        // 恢复 pitch curve 和corrected segments
        auto pitchCurve = std::make_shared<PitchCurve>();
        for (const auto& seg : contentEntry.correctionSegments) {
            if (!seg.f0Data.empty()) {
                // 此时原始音高尚未重新提取。修音段先按保存的 f0 保留，
                // 提取完成后再按新的有声帧切开。
                PitchCorrectionSegment::ParameterSnapshot snapshot;
                snapshot.retuneSpeed = seg.retuneSpeed;
                snapshot.vibratoDepth = seg.vibratoDepth;
                snapshot.vibratoRate = seg.vibratoRate;
                snapshot.pitchDriftScale = seg.pitchDriftScale;
                pitchCurve->setManualCorrectionRange(
                    seg.startFrame, seg.endFrame, seg.f0Data,
                    static_cast<PitchCorrectionSegment::Source>(seg.source), snapshot);
                if (!seg.baseF0Data.empty()) {
                    auto segments = pitchCurve->copyCorrectionSegments();
                    for (auto& restored : segments) {
                        if (restored.startFrame == seg.startFrame
                            && restored.source == static_cast<PitchCorrectionSegment::Source>(seg.source)) {
                            restored.baseF0Data = seg.baseF0Data;
                        }
                    }
                    pitchCurve->replaceCorrectionSegments(segments);
                }
            }
        }
        if (!contentEntry.erasedRanges.empty()) {
            const auto endFrame = std::max_element(
                contentEntry.erasedRanges.begin(), contentEntry.erasedRanges.end(),
                [](const auto& a, const auto& b) {
                    return a.endFrameExclusive < b.endFrameExclusive;
                })->endFrameExclusive;
            pitchCurve->replaceErasedRangesInRange(0, endFrame, contentEntry.erasedRanges);
        }
        clip->applyPitchCurve(pitchCurve);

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

        // 恢复 Original F0 state — Ready 和 Extracting 都归一化为 NotRequested，
        // 让 F0 提取流程重新分析。
        auto restoredF0State = static_cast<OriginalF0State>(contentEntry.originalF0State);
        if (restoredF0State == OriginalF0State::Ready
            || restoredF0State == OriginalF0State::Extracting)
            restoredF0State = OriginalF0State::NotRequested;
        clip->applyOriginalF0State(restoredF0State);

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
        clip->applySilentGaps(std::move(silentGaps));

        // 恢复 Reference features
        ReferenceFeatureSet refFeatures;
        refFeatures.analysisRevision = contentEntry.referenceFeatures.analysisRevision;
        refFeatures.status = static_cast<ReferenceFeatureStatus>(contentEntry.referenceFeatures.status);
        refFeatures.producer = static_cast<ReferenceFeatureProducer>(contentEntry.referenceFeatures.producer);
        refFeatures.inputFingerprint = contentEntry.referenceFeatures.inputFingerprint;
        refFeatures.sourceDurationSeconds = contentEntry.referenceFeatures.sourceDurationSeconds;
        refFeatures.errorMessage = contentEntry.referenceFeatures.errorMessage;
        refFeatures.pitch.notes = contentEntry.referenceFeatures.pitchNotes;
        for (const auto& anchorEntry : contentEntry.referenceFeatures.timingAnchors) {
            ReferenceTimingAnchor anchor;
            anchor.anchorId = anchorEntry.anchorId;
            anchor.sourceSeconds = anchorEntry.sourceSeconds;
            anchor.strength = anchorEntry.strength;
            anchor.kind = static_cast<ReferenceTimingAnchorKind>(anchorEntry.kind);
            anchor.confidence = anchorEntry.confidence;
            refFeatures.timing.anchors.push_back(anchor);
        }
        clip->applyReferenceFeatures(refFeatures);
    }

    // 3. 重建 Tracks & Placements
    for (const auto& trackEntry : snapshot.tracks) {
        const int trackId = trackEntry.trackId;
        arrangement->setTrackVolume(trackId, trackEntry.gain);
        arrangement->setTrackMuted(trackId, trackEntry.mute);
        arrangement->setTrackSolo(trackId, trackEntry.solo);
        arrangement->setTrackColour(trackId, trackEntry.colour);

        for (const auto& pEntry : trackEntry.placements) {
            // Verify clip exists
            if (!contentRepo->findClip(pEntry.contentKey)) {
                AppLogger::log("ProjectSession: Clip "
                    + juce::String(static_cast<juce::int64>(pEntry.contentKey.objectId))
                    + " not found for placement " + juce::String(pEntry.placementId) + ", skipping");
                continue;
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

            arrangement->insertPlacement(trackId, placement);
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

    // Rehydrate CRS derived truth from restored owner state.
    // Use requestContentRefresh (preserveCorrectionsOutsideChangedRange=true) to
    // trigger F0 analysis for NotRequested content — cannot just NotRequested and
    // never analyze.
    std::set<ContentKey> uniqueKeys;
    for (int trackId = 0; trackId < OpenTuneAudioProcessor::MAX_TRACKS; ++trackId)
    {
        const int placementCount = getStandalonePlacementCount(processorRef_, trackId);
        for (int placementIdx = 0; placementIdx < placementCount; ++placementIdx)
        {
            ContentKey key = getStandaloneContentKey(processorRef_, trackId, placementIdx);
            if (!key.isValid()) continue;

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
            }

            if (uniqueKeys.insert(key).second)
            {
                OpenTuneAudioProcessor::ContentRefreshRequest refreshRequest;
                refreshRequest.contentKey = key;
                refreshRequest.preserveCorrectionsOutsideChangedRange = true;
                processorRef_.requestContentRefresh(refreshRequest);
            }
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

ProjectSession::SaveTask ProjectSession::prepareSave(const juce::File& targetFile, SaveTask::Mode mode)
{
    SaveTask task;
    task.snapshot = captureSnapshot(mode);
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
    return task;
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

juce::String ProjectSession::generateMediaFileName(const ProjectSourceEntry& source)
{
    // Stable naming: sourceId + sanitized display name extension
    juce::String base = juce::String(source.sourceId);

    juce::String extension = ".wav";
    if (source.originalImportPath.isNotEmpty()) {
        extension = juce::File(source.originalImportPath).getFileExtension();
        if (extension.isEmpty()) { extension = ".wav"; }
    }

    return base + extension;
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

        const auto destFileName = generateMediaFileName(srcEntry);
        const auto destFile = mediaDir.getChildFile(destFileName);

        if (sourceFile != destFile) {
            juce::TemporaryFile temporaryFile(destFile);
            const auto& tempFile = temporaryFile.getFile();
            const auto copied = sourceFile.copyFileTo(tempFile);
            const auto replaced = copied && temporaryFile.overwriteTargetFileWithTemporary();

            if (!replaced) {
                return Result<void>::failure(
                    Error::fromCode(ErrorCode::UnknownError,
                        Loc::format(Loc::get(language, Loc::Keys::kProjectMediaCopyFailed),
                                    sourceFile.getFullPathName(),
                                    destFile.getFullPathName()).toStdString()));
            }
        }

        srcEntry.relativeMediaPath = mediaDir.getFileName() + "/" + destFileName;
        srcEntry.fileSizeBytes = destFile.getSize();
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
