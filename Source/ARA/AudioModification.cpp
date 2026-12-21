#include "AudioModification.h"
#include "../Content/ContentSnapshotProjection.h"
#include <cmath>
#include <optional>
#include <utility>

namespace OpenTune {

void AudioModification::updateIdentity(juce::ARAAudioModification* modification)
{
    audioModification = modification;
    persistentId = modification != nullptr
        ? juce::String(modification->getPersistentID())
        : juce::String();
}

void AudioModification::attachSource(const AudioSource& source)
{
    const auto& sourcePersistentId = source.getIdentity().persistentId;

    if (content.has_value())
    {
        // 宿主可以合法改写 live source 的 persistentId。窗口里的源声明是存档
        // 绑定，跟随对象而不是保留出生时的字符串。
        content->sourceWindow.sourcePersistentId = sourcePersistentId;
        return;
    }

    // 端点 0.0 / numSamples / sourceSampleRate 本身落在 source sample 网格上，
    // 无需再经 helper 对齐。
    const SourceWindow newWindow{
        0,
        sourcePersistentId,
        0.0,
        source.getShape().durationSeconds()
    };

    const auto grid = TimeGridSnapshot::makeIdentity(newWindow.durationSeconds());
    if (grid == nullptr)
        return;

    ContentState state;
    state.sourceWindow = newWindow;
    state.timeGrid = std::move(grid);
    state.timeGridRevision = 1;
    content.emplace(std::move(state));
    birthState = AudioModificationBirthState::WaitingForSource;
}

void AudioModification::revokeAnalysisReception() noexcept
{
    ++birthRevision;
    // Extracting is stored as a continuation in the archive.
    if (content && content->analysis.originalF0State == OriginalF0State::Extracting) {
        content->analysis.setOriginalF0State(OriginalF0State::NotRequested);
        ++content->analysis.analysisRevision;
    }
}

void AudioModification::suspendAnalysisReception() noexcept
{
    const bool owed = analysisContinuationPending
        || (content && content->analysis.originalF0State == OriginalF0State::Extracting);
    revokeAnalysisReception();
    if (owed)
        analysisContinuationPending = true;
}

void AudioModification::clearOriginalAnalysis()
{
    auto& analysis = content->analysis;
    if (analysis.clearOriginalAnalysis())
        ++content->keyRevision;
    ++analysis.analysisRevision;
    ++content->pitchRevision;
    ++content->contentRevision;
    originalF0InputStamp.reset();
    analysisContinuationPending = false;
    birthState = AudioModificationBirthState::WaitingForSource;
}

void AudioModification::adoptRestoredContent(ContentState restored)
{
    noteIndexCache_.reset();
    content = std::move(restored);
}

void AudioModification::registerNoteTopologyInitialization(bool notesPrimary) noexcept
{
    noteTopologyInitPending = notesPrimary && content.has_value() && !content->noteTopologyInitialized;
}

bool AudioModification::hasReadyOriginalF0() const
{
    return content.has_value()
        && content->analysis.originalF0State == OriginalF0State::Ready
        && content->analysis.pitchCurve != nullptr
        && content->analysis.pitchCurve->hasUsableOriginalF0();
}

bool AudioModification::isRenderable() const noexcept
{
    if (!content.has_value())
        return false;
    if (birthState != AudioModificationBirthState::Ready)
        return false;
    // Only the span matters here; the source alias in the window is the archive
    // declaration and stays out of runtime decisions.
    return content->sourceWindow.durationSeconds() > 0.0;
}

ContentKey AudioModification::contentKey() const noexcept
{
    return contentIdentity;
}

std::shared_ptr<const EditableContentSnapshot> AudioModification::snapshotContent() const
{
    if (!content.has_value())
        return nullptr;

    auto snapshot = std::make_shared<EditableContentSnapshot>(makeContentSnapshot(*content));
    snapshot->noteIndex = noteIndexCache_.indexFor(content->notesRevision, content->notes);
    return snapshot;
}

void AudioModification::applyContent(std::optional<std::vector<Note>> notes,
                                     std::shared_ptr<PitchCurve> curve)
{
    if (!content.has_value())
        return;

    bool changed = false;
    if (notes.has_value()) {
        content->notes = std::move(*notes);
        for (auto& note : content->notes)
            note.outputGainDb = content->volumeEnvelope.evalAt(note.startTime);
        content->noteTopologyInitialized = true;
        noteTopologyInitPending = false;
        ++content->notesRevision;
        changed = true;
    }

    if (curve != nullptr) {
        // 发布边界转交独立对象：提交后经调用方保留句柄改写不影响 owner 内容。
        content->analysis.pitchCurve = curve->deriveCopy();
        ++content->pitchRevision;
        changed = true;
    }

    if (changed)
        ++content->contentRevision;
}

void AudioModification::applyVolumeEnvelope(const AutomationLane& envelope)
{
    content->volumeEnvelope = envelope;
    for (auto& note : content->notes)
        note.outputGainDb = content->volumeEnvelope.evalAt(note.startTime);
    ++content->notesRevision;
}

bool AudioModification::applyTimeGrid(std::shared_ptr<const TimeGridSnapshot> grid)
{
    if (!content.has_value())
        return false;

    const auto& sourceWindow = content->sourceWindow;
    // Same rule as birth: the span decides, the source alias stays a declaration.
    if (sourceWindow.durationSeconds() <= 0.0)
        return false;

    if (grid == nullptr)
        return false;

    const double gridDuration = grid->totalDurationSeconds();
    const double sourceDuration = sourceWindow.durationSeconds();

    if (!grid->isIdentity())
        return false;

    if (std::abs(gridDuration - sourceDuration) > 1e-6)
        return false;

    content->timeGrid = std::move(grid);
    ++content->timeGridRevision;

    return true;
}

bool AudioModification::applyPitchShiftState(const PitchShiftEditState& state)
{
    if (!content.has_value() || content->analysis.pitchCurve == nullptr)
        return false;

    // 曲线不可变别名：修正段写入以新曲线对象整体提交（写时复制）。
    auto next = content->analysis.pitchCurve->deriveCopy();
    next->replaceCorrectionSegments(state.segments);
    content->notes = state.notes;
    content->analysis.pitchCurve = std::move(next);
    if (content->pitchShiftSettings != state.settings)
        ++content->pitchShiftRevision;
    content->pitchShiftSettings = state.settings;
    ++content->notesRevision;
    ++content->pitchRevision;
    ++content->contentRevision;
    return true;
}

void AudioModification::applyDetectedKey(const DetectedKey& key)
{
    if (sameDetectedKey(content->analysis.detectedKey, key))
        return;
    content->analysis.detectedKey = key;
    ++content->keyRevision;
}

void AudioModification::applyOriginalF0(std::shared_ptr<PitchCurve> curve)
{
    // 一次性提交：curve + Ready 状态 + 单次 analysis/content revision。
    // 不调用 applyOriginalF0State，避免同一次提交双 bump。
    // 发布边界转交独立对象：提交后经调用方保留句柄改写不影响 owner 内容。
    content->analysis.pitchCurve = curve ? curve->deriveCopy() : nullptr;
    content->analysis.setOriginalF0State(OriginalF0State::Ready);
    analysisContinuationPending = false;
    ++content->analysis.analysisRevision;
    ++content->pitchRevision;
    ++content->contentRevision;
}

void AudioModification::submitSilentGaps(std::vector<SilentGap> gaps)
{
    if (content->analysis.silentGaps == gaps)
        return;
    content->analysis.silentGaps = std::move(gaps);
    ++content->analysis.analysisRevision;
    ++content->contentRevision;
}

void AudioModification::applyOriginalF0State(OriginalF0State state)
{
    if (!content.has_value())
        return;
    if (state == OriginalF0State::Failed)
        analysisContinuationPending = false;
    const bool reasonCleared = state != OriginalF0State::Failed
        && !content->analysis.originalF0FailureReason.empty();
    if (!content->analysis.setOriginalF0State(state) && !reasonCleared)
        return;
    ++content->analysis.analysisRevision;
}

void AudioModification::applyOriginalF0FailureReason(std::string reason)
{
    if (!content.has_value() || content->analysis.originalF0FailureReason == reason)
        return;
    content->analysis.originalF0FailureReason = std::move(reason);
    ++content->analysis.analysisRevision;
}

} // namespace OpenTune
