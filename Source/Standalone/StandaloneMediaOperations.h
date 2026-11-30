// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "PluginProcessor.h"
#include "StandaloneArrangement.h"
#include "Content/EditableContentSnapshot.h"
#include "Utils/NoteGeneratorTypes.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace OpenTune::StandaloneMediaOperations {

enum class ImportLayout {
    Single,
    Sequential,
    SeparateTracks
};

/** Channels an import accepts: OpenTuneAudioProcessor::prepareImport() rejects more (multichannel is not
    supported), and ImportOperation classifies that rejection as too_many_channels. session.info reports the
    same value, so the rule has one source (SessionOps.cpp). */
inline constexpr int kMaxImportChannels = 2;

// ============================================================================
// Import pipeline (plan §4.1): one product operation shared by the GUI and the
// Control API. Every placement/track/decoding rule is evaluated here exactly
// once; callers only build ImportRequest and read ImportItem results.
// ============================================================================

struct ImportRequest {
    std::vector<juce::File> files;
    ImportLayout layout = ImportLayout::Single;
    std::optional<int> trackId;                 // 显式目标轨
    bool newTrack = false;                      // 取下一个可见槽
    std::optional<double> startTimelineSec;
    bool focus = true;
    bool generateNotes = false;
    std::optional<NoteGeneratorParams> noteParams;  // 隐式生成时的 UI 当前值
};

struct ImportError {                     // 产品侧错误，API 映射为作业错误对象
    std::string kind;                    // NOT_FOUND | UNSUPPORTED | IO_ERROR | INVALID_ARGUMENT | INTERNAL
    std::string reason;                  // file_not_found | unsupported_format | read_failed | too_many_channels |
                                         // track_capacity | unknown_handle | import_failed
    std::string detail;                  // 固定英文短语，不含文件内容
};

struct ImportPlan {                      // 预览与执行共用，提交前一次求值
    int firstTrackId = 0;
    int acceptedCount = 0;               // 将被接受的文件数
    int trimmedCount = 0;                // 因容量被截断的文件数
    std::optional<ImportError> rejection;  // 首个文件即不可接受时的原因
};

ImportPlan planImport(const OpenTuneAudioProcessor& processor, const ImportRequest& request);

struct ImportItem {
    juce::File file;
    bool imported = false;
    bool trimmed = false;
    std::optional<ImportError> error;
    int trackId = -1;
    std::uint64_t placementId = 0;
    ContentKey contentKey{};
    double startTimelineSec = 0.0;
    double durationSec = 0.0;
    int channelCount = 0;
    double sampleRateHz = 0.0;
    bool analysisRequested = false;
    bool notesRequested = false;
    const char* notesBy = nullptr;       // "request" | "focus" | null
};

/** Owns the import lifecycle: one decode at a time on the product decoder thread,
    one commit at a time on the message thread, in `files` order. */
class ImportOperation {
public:
    ImportOperation(OpenTuneAudioProcessor& processor, ImportRequest request,
                    std::function<void()> busyChanged = {});
    ~ImportOperation();

    ImportOperation(const ImportOperation&) = delete;
    ImportOperation& operator=(const ImportOperation&) = delete;

    void start();                       // 消息线程：求 planImport，按判定启动首个解码；拒绝时 finished() 立即为 true
    void step();                        // 消息线程：提交已完成解码的项，再启动下一项
    void cancel();                      // 消息线程：两次提交之间生效
    bool finished() const;
    const std::vector<ImportItem>& items() const;
    int importedCount() const;
    int failedCount() const;
    int trimmedCount() const;
    std::vector<int> revealedTracks() const;
    const std::optional<ImportError>& rejection() const;
    void setWakeCallback(std::function<void()> wake);

private:
    struct State;
    std::unique_ptr<State> state_;
};

enum class ExportKind {
    Clip,
    Track,
    Master
};

struct ExportTarget {
    ExportKind kind = ExportKind::Master;
    int trackId = 0;
    std::uint64_t placementId = 0;
};

struct ExportClip {
    int trackId = 0;
    std::uint64_t placementId = 0;
    float trackVolume = 1.0f;
    StandaloneArrangement::PlaybackPlacement playback;
};

struct ExportPlan {
    ExportTarget target;
    bool targetGone = false;
    int clipTrackId = 0;
    double clipStartSec = 0.0;
    double outputEndSec = 0.0;
    std::vector<ExportClip> clips;
    std::vector<ContentKey> contents;
    struct ContentInput {
        ContentKey key;
        std::uint64_t contentRevision = 0;
        std::uint64_t notesRevision = 0;
        std::uint64_t pitchRevision = 0;
        std::uint64_t timeGridRevision = 0;
        OriginalF0State originalF0State = OriginalF0State::NotRequested;
        bool hasUsableOriginalF0 = false;
        bool available = false;
    };
    std::vector<ContentInput> contentInputs;
};

enum class ExportPlanStatus {
    Current,
    Changed,
    TargetGone,
    ContentUnavailable
};

/** Build and validate plans on the message thread. Current means the plan still matches
    the live target, mix, contents and the exact source/content inputs captured for playback. */
ExportPlan buildExportPlan(OpenTuneAudioProcessor& processor, const ExportTarget& target);
ExportPlanStatus validateExportPlan(OpenTuneAudioProcessor& processor, const ExportPlan& plan);
bool writeExportWav(const ExportPlan& plan,
                    const juce::File& file,
                    Language language,
                    juce::String& error);

enum class ExportFailure {
    None,
    ContentUnavailable,
    AnalysisFailed,
    RenderChunkFailed,
    RenderUnavailable,
    StretchFailed,
    DryStretched,
    Busy,
    TargetGone,
    NothingToExport,
    Changed,
    LoadedMedia,
    FileIdentity,
    DestinationUnavailable,
    TargetExists,
    WriteFailed
};

struct ExportReadiness {
    enum class State {
        Wait,
        Ready,
        Dry,
        Fail
    };
    State state = State::Wait;
    const char* dryReason = "";
    ExportFailure failure = ExportFailure::None;
};

class ExportReadinessTracker {
public:
    explicit ExportReadinessTracker(bool allowDry);
    ~ExportReadinessTracker();

    ExportReadinessTracker(const ExportReadinessTracker&) = delete;
    ExportReadinessTracker& operator=(const ExportReadinessTracker&) = delete;

    ExportReadiness classify(OpenTuneAudioProcessor& processor, ContentKey key);

private:
    struct State;
    std::unique_ptr<State> state_;
};

enum class ExportDestinationPolicy {
    FailIfExists,
    Rename,
    Overwrite
};

struct ExportDryContent {
    ContentKey key;
    const char* reason = "";
};

enum class ExportOperationState {
    NotStarted,
    Waiting,
    Writing,
    Succeeded,
    Failed,
    Cancelled
};

struct ExportOperationProgress {
    ExportOperationState state = ExportOperationState::NotStarted;
    ExportFailure failure = ExportFailure::None;
    int readyContents = 0;
    int totalContents = 0;
    std::vector<ExportDryContent> dryContents;
};

struct ExportWavInfo {
    int channelCount = 0;
    double sampleRateHz = 0.0;
    std::int64_t frameCount = 0;
    std::string sampleFormat;
};

/** Owns the message-thread export lifecycle and the worker that writes and commits its WAV. */
class ExportOperation {
public:
    ExportOperation(OpenTuneAudioProcessor& processor,
                    ExportTarget target,
                    juce::File destination,
                    ExportDestinationPolicy destinationPolicy,
                    bool allowDry,
                    Language language,
                    std::function<void()> busyChanged = {});
    ~ExportOperation();

    ExportOperation(const ExportOperation&) = delete;
    ExportOperation& operator=(const ExportOperation&) = delete;

    ExportFailure start();
    ExportOperationProgress advance(bool cancelRequested,
                                    std::function<bool()> beforeCommit = {});
    void setWakeCallback(std::function<void()> wake);

    const ExportPlan& plan() const noexcept;
    const ExportWavInfo& wavInfo() const noexcept;
    const juce::File& destination() const noexcept;
    const juce::String& error() const noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace OpenTune::StandaloneMediaOperations
