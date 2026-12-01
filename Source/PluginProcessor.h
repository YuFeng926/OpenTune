#pragma once

/**
 * OpenTune 核心音频处理器
 * 
 * OpenTuneAudioProcessor 是 JUCE runtime 外壳，每个最终 wrapper 各编译一份
 * （Standalone / VST3 / AU 单格式 SharedCode）：
 * - Plugin 变体组合 ARA session 与未绑定宿主的 Capture
 * - AU diagnostic 变体复用 ARA processor/editor 与 Capture 路径
 * - Standalone 变体组合 SourceStore、content owner 与 StandaloneArrangement
 * - 公共部分：实时音频播放/混音、AI 推理调度、项目状态序列化
 * 
 * 线程安全说明：
 * - editable truth 由 content owner 管理（Standalone 由 StandaloneContentRepository，
 *   Plugin 由 ARA Session / CaptureSession 管理）
 * - Standalone placement/mix truth 由 StandaloneArrangement 管理
 * - 音频线程只读取 immutable playback snapshot 与 clip core 读取源
 */

#include <juce_audio_processors/juce_audio_processors.h>
#include <memory>
#include <atomic>
#include <cstdint>
#include <vector>
#include <map>
#include <deque>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#if JucePlugin_Build_Standalone
#include "SourceStore.h"
#include "StandaloneArrangement.h"
#include "Utils/PlacementClipboard.h"
#include "Content/StandaloneContentRepository.h"
#endif
#include "DSP/ResamplingManager.h"
#include "DSP/OutputSpectrumAnalyzer.h"
#include "Utils/SpectrumDisplayData.h"
#include "Utils/PitchCurve.h"
#include "Utils/ContentTimelineProjection.h"
#include "Utils/DetectedKey.h"
#include "Inference/RenderCache.h"
#include "Inference/F0InferenceService.h"
#include "Services/F0ExtractionService.h"
#include "Services/ReferenceAnalysisService.h"
#include "Utils/ContentAnalysisState.h"
#include "Utils/SourceWindow.h"
#include "Utils/SilentGapDetector.h"
#include "Utils/TimeCoordinate.h"
#include "Utils/Note.h"
#include "Utils/UndoManager.h"
#include "Plugin/ReaperHostBridge.h"   // declarations only; the .cpp is built for the plugin
#include "Utils/PianoKeyAudition.h"
#include "Utils/NoteAudition.h"
#include "Audio/NotePitchAudition.h"
#include "Utils/AppPreferences.h"
#include "Utils/PlayHeadState.h"
#include "Utils/TrackConstants.h"
#include "Utils/PitchShiftSettings.h"
#include "Utils/LocalizationManager.h"
#include "Utils/PlaybackAudioReader.h"
#include "Content/ContentKey.h"
#include "Content/OriginalF0FailureEvent.h"
#include "Content/ContentEditCommands.h"
#include "Utils/SelectedNoteParameterEdit.h"
#include "Utils/SelectedNoteEqEdit.h"
#include "Utils/SelectedNoteDeleteEdit.h"
#include "Utils/PasteTopologyEdit.h"
#include "Utils/ScissorsTopologyEdit.h"
#include "Utils/VolumeEnvelopeRegionEdit.h"
#include "Utils/EraserStrokeEdit.h"
#include "Utils/ManualCorrectionEdit.h"
#include "Utils/DrawNoteEdit.h"
#include "Utils/NoteResizeEdit.h"
#include "Render/ContentRenderService.h"
#include "Runtime/ProcessRenderRuntime.h"
#include <functional>

namespace juce { class ARAEditorRenderer; }

namespace OpenTune {

// ============================================================================
// Placement Operation Outcome Structures
// ============================================================================

struct SplitOutcome {
    int      trackId{0};
    uint64_t sourceId{0};
    uint64_t originalPlacementId{0};
    ContentKey originalContentKey;
    uint64_t leadingPlacementId{0};
    uint64_t trailingPlacementId{0};
    ContentKey leadingContentKey;
    ContentKey trailingContentKey;
#if JucePlugin_Build_Standalone
    StandaloneArrangement::SelectionState selectionBefore;
    StandaloneArrangement::SelectionState selectionAfter;
#endif
};

struct MergeOutcome {
    int      trackId{0};
    uint64_t sourceId{0};
    uint64_t leadingPlacementId{0};
    uint64_t trailingPlacementId{0};
    ContentKey leadingContentKey;
    ContentKey trailingContentKey;
    uint64_t mergedPlacementId{0};
    ContentKey mergedContentKey;
#if JucePlugin_Build_Standalone
    StandaloneArrangement::SelectionState selectionBefore;
    StandaloneArrangement::SelectionState selectionAfter;
#endif
};

struct DeleteOutcome {
    int      trackId{0};
    uint64_t sourceId{0};
    uint64_t placementId{0};
    ContentKey contentKey;
};

// PlayHeadPresentationProjection and PlayHeadState are defined in Utils/PlayHeadState.h

#if JucePlugin_Enable_ARA
class OpenTuneDocumentController;
struct AuditionRoute;
#endif

// ============================================================================
// PluginPianoRollSessionState — runtime piano roll camera memory (message thread)
// ============================================================================
//
// Processor-owned, editor-visible session memory: the VST3 editor remembers the
// full piano roll camera per placement and restores it when the editor closes
// and reopens within one processor lifetime. Never serialized into host state,
// never locked — all access happens on the message thread.
//
// Placement identity = ContentKey + the four ContentTimelineProjection time
// fields, so different PlaybackRegions of the same AudioModification never share
// an absolute-timeline camera. Only neutral primitives live here — this header
// includes no PianoRoll UI types.

struct PianoRollPlacementIdentity
{
    ContentKey contentKey;
    ContentTimelineProjection projection;

    bool operator==(const PianoRollPlacementIdentity& rhs) const noexcept
    {
        return contentKey == rhs.contentKey
            && projection.timelineStartSeconds == rhs.projection.timelineStartSeconds
            && projection.timelineDurationSeconds == rhs.projection.timelineDurationSeconds
            && projection.contentStartSeconds == rhs.projection.contentStartSeconds
            && projection.contentDurationSeconds == rhs.projection.contentDurationSeconds;
    }
};

/** 完整镜头的四个 primitive：横向 camera 2 项 + 纵向缩放 + 纵向偏移。 */
struct PianoRollViewportPrimitive
{
    double cameraStartSeconds = 0.0;
    double cameraPixelsPerSecond = 100.0;
    float pixelsPerSemitone = 25.0f;
    float verticalScrollOffset = 0.0f;
};

struct PluginPianoRollSessionState
{
    std::vector<std::pair<PianoRollPlacementIdentity, PianoRollViewportPrimitive>> remembered;
};

struct PluginProcessorTransportTestAccessor;  // forward decl for test access to transport fields

#if JucePlugin_Build_Standalone
class StandaloneProcessorControl;
#endif

#if !JucePlugin_Build_Standalone
namespace Capture {
    class CaptureSession;  // forward decl; full type in Source/Plugin/Capture/CaptureSession.h
}
#endif

/**
 * OpenTuneAudioProcessor - 核心音频处理器类
 * 
 * 继承自 juce::AudioProcessor，实现 JUCE 音频插件接口。
 * 管理多轨道、Clip、音高曲线、渲染缓存等核心数据。
 */
struct ExternalEditDocument;

class OpenTuneAudioProcessor : public juce::AudioProcessor
#if JucePlugin_Build_Standalone
                             , public juce::AsyncUpdater
#else
                             , public juce::Timer
#endif
#if JucePlugin_Enable_ARA
                           , public juce::AudioProcessorARAExtension
#endif
                           , public juce::ChangeBroadcaster
{
public:
#if !JucePlugin_Build_Standalone
    struct HostTransportSnapshot {
        double bpm{120.0};
        bool isRecording{false};
        int timeSignatureNumerator{4};
        int timeSignatureDenominator{4};
    };
#endif

    enum class ReferenceAnalysisPreheatStatus : uint8_t {
        AlreadyReady = 0,
        Queued,
        WaitingForSource,
        InvalidContent,
        AnalysisFailed
    };

    static constexpr int MAX_TRACKS = MaxTracks;
public:
    OpenTuneAudioProcessor();
    ~OpenTuneAudioProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void collectPlaybackSnapshots();

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;

    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlock(juce::AudioBuffer<double>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;

    bool supportsDoublePrecisionProcessing() const override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override;

    const juce::String getName() const override;

    bool acceptsMidi() const override;
    bool producesMidi() const override;
    bool isMidiEffect() const override;
    double getTailLengthSeconds() const override;

    int getNumPrograms() override;
    int getCurrentProgram() override;
    void setCurrentProgram(int index) override;
    const juce::String getProgramName(int index) override;
    void changeProgramName(int index, const juce::String& newName) override;

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

#if JucePlugin_Build_Standalone
    // Standalone arrangement reclaim sweep completes on the message thread.
    void handleAsyncUpdate() override;
#endif
#if !JucePlugin_Build_Standalone
    // Host-plugin Capture session tick.
    void timerCallback() override;
#endif

    double getSampleRate() const { return currentSampleRate_.load(std::memory_order_relaxed); }
    
    // 音频以固定 44.1kHz 存储，用于存储音频数据的采样-时间转换
    // 注意：此采样率用于音频数据存储，与设备采样率（currentSampleRate_）可能不同
    static constexpr double getStoredAudioSampleRate() { return TimeCoordinate::kRenderSampleRate; }

    // ============================================================================
    // Import API (Two-phase: prepare in worker thread, commit in main thread)
    // Standalone-only: VST3 content enters through CaptureSession / ARA.
    // ============================================================================
#if JucePlugin_Build_Standalone
    /**
     * PreparedImport - 导入预处理结果（在后台线程完成）
     *
     * nativeSource 保留媒体实际采样率的完整不可变原始 PCM，sourceWindow 的
     * duration 是唯一权威来源时长（由原始帧数/率一次取得）。
     * canonicalAudioBuffer 是 44.1 kHz 编辑输入；实际率与渲染率相同时直接
     * alias nativeSource.buffer。canonicalFirstSample 是 canonical buffer
     * sample 0 在全局 source sample 网格上的位置。
     */
    struct PreparedImport {
        juce::String displayName;
        juce::String sourceFilePath;  // 原始导入文件路径（空字符串表示无文件来源，如 ARA）
        NativePcmSource nativeSource;
        std::shared_ptr<const juce::AudioBuffer<float>> canonicalAudioBuffer;
        double canonicalSampleRate{0.0};
        int64_t canonicalFirstSample{0};
        std::vector<SilentGap> silentGaps;
        SourceWindow sourceWindow;
    };

    struct ImportPlacement {
        int trackId{-1};
        double timelineStartSeconds{0.0};

        bool isValid() const noexcept
        {
            return trackId >= 0 && trackId < MAX_TRACKS && timelineStartSeconds >= 0.0;
        }
    };

    struct CommittedPlacement {
        uint64_t sourceId{0};
        ContentKey contentKey;
        uint64_t placementId{0};

        bool isValid() const noexcept
        {
            return sourceId != 0 && contentKey.isValid() && placementId != 0;
        }
    };

    /** Channels an import accepts: prepareImport() rejects more (multichannel is not supported), and the product
        import operation classifies that rejection as too_many_channels. session.info reports the same value, so
        this is the one source of the rule. */
    static constexpr int kMaxImportChannels = 2;

    static bool prepareImport(juce::AudioBuffer<float>&& inBuffer,
                              double inSampleRate,
                              const juce::String& displayName,
                              const juce::String& sourceFilePath,
                              PreparedImport& out,
                              const char* entrySourceTag = "standalone-import");

    CommittedPlacement commitPreparedImportAsPlacement(PreparedImport&& prepared,
                                                       const ImportPlacement& placement,
                                                       bool selectPlacement);

    // Clipboard for arrangement clip copy/paste
    PlacementClipboard& getClipClipboard() { return clipClipboard_; }

    // Deep copy content audio data for paste/duplicate operations.
    // Creates a new content from a range of an existing one.
    ContentKey cloneContent(ContentKey sourceContentKey,
                            const juce::String& newName = {});

    ContentKey copyContentRange(ContentKey sourceContentKey,
                                double offsetSeconds,
                                double durationSeconds,
                                const juce::String& newName = {});
#endif // JucePlugin_Build_Standalone

    struct ContentRefreshRequest {
        ContentKey contentKey;
        bool preserveCorrectionsOutsideChangedRange{false};
        double changedStartSeconds{0.0};
        double changedEndSeconds{0.0};
        // OpenDyne standalone import: when true, requestContentRefresh also runs
        // a one-shot whole-content note generation once F0 extraction completes.
        // 仅生成音符（不写修正曲线、不吸附），不请求 render。
        bool generateNotesWholeContentOnReady{false};
        NoteGeneratorParams noteGenerationParams;
        // 音符生成成功后的 message-thread completion event.
        std::function<void()> onNotesGenerated;
    };

    bool requestContentRefresh(const ContentRefreshRequest& request);

private:
    static BusesProperties makeBuses();

    std::atomic<double> currentSampleRate_{0.0};
    int currentBlockSize_ = 512;

    friend struct PluginProcessorTransportTestAccessor;
    friend struct PluginProcessorARALifecycleTestAccess;
    static bool releaseOwnedNotePitchMixer(
        std::atomic<juce::ARAEditorRenderer*>& mixer,
        std::atomic<NotePitchAudition*>& audition,
        juce::ARAEditorRenderer* owner) noexcept;

    juce::AudioBuffer<float> doublePrecisionScratch_;
    juce::AudioBuffer<float> trackMixScratch_;
    juce::AudioBuffer<float> clipReadScratch_;

    juce::AudioParameterInt* editVersionParam_{nullptr};
#if JucePlugin_Build_Standalone
    std::atomic<juce::int64> lastControlTimestamp_{0};
    std::atomic<int> lastControlType_{static_cast<int>(DiagnosticControlCall::None)};
#endif

public:
    // ========================================================================
    // Playback Read API Types (Unified read path for Standalone/VST3)

#if JucePlugin_Build_Standalone
    enum class DiagnosticControlCall : uint8_t {
        None = 0,
        Play,
        Pause,
        Stop,
        Seek
    };
#endif

    // Control-thread → audio-thread transport command. Control thread writes
    // the latest command + target cursor; audio thread consumes at block start.
    enum class TransportCommand : uint8_t {
        None = 0,
        Play,
        Pause,
        Stop,
        Seek,
        PauseAtPosition,
        PlayFromLastStart    // 复合产品命令：从当前 playStart 重新起播；运行中/淡入中先淡出落到起点再淡入
    };

    // Audio-thread runtime phase. Only Stopped/Paused/Playing exist.
    enum class RuntimePhase : uint8_t {
        Stopped = 0,
        Paused,
        Playing
    };

#if JucePlugin_Build_Standalone
    struct DiagnosticInfo {
        int editVersion{0};
        ContentKey contentKey;
        uint64_t placementId{0};
        uint64_t publishedRevision{0};
        uint64_t desiredRevision{0};
        juce::String lastControlCall{"none"};
        juce::int64 lastControlTimestamp{0};
        RenderCache::ChunkStats chunkStats;
    };

    /**
     * 统一播放读取 API — 参见 Utils/PlaybackAudioReader.h 自由函数。
     */
    DiagnosticInfo getDiagnosticInfo(int trackId = 0, uint64_t placementId = 0) const;
    void recordControlCall(DiagnosticControlCall controlCall);
#endif

private:
#if JucePlugin_Build_Standalone
    std::shared_ptr<SourceStore> sourceStore_;
#endif
    // Runtime-owned preferences. It is constructed with the other runtime
    // services so scanner-only processor construction remains side-effect free.
    std::unique_ptr<AppPreferences> appPreferences_;
    // 编辑器离散状态置脏位（唯一形态）。owner 在其既有状态变更点 release fetch_or 置位，
    // 编辑器心跳 acquire exchange(0) 一次消费；任意线程（含工作线程/音频线程）可写，
    // 无锁、无分配、不注册回调。mask 由 shared_ptr 持有：render worker 的回调可能在
    // processor 析构后收尾，捕获 shared_ptr 副本即可继续安全写。
    std::shared_ptr<std::atomic<std::uint32_t>> editorDiscreteDirty_ =
        std::make_shared<std::atomic<std::uint32_t>>(0);
    // 宿主循环态观察基线（音频线程）：processBlock 观察权威 PlayHeadState 变化后置 LoopState 位。
    std::atomic<bool> hostLoopStateObserved_{false};
    // Processor-local render path: owned only by instances not bound to ARA
    // (host plugin / Standalone). ARA-bound instances keep this null and render
    // through the DC's CRS.
    std::shared_ptr<ContentRenderService> contentRenderService_;
#if JucePlugin_Build_Standalone
    std::unique_ptr<StandaloneContentRepository> standaloneContentRepository_;
#endif
    std::shared_ptr<ContentEditCommands> contentCommands_;
#if JucePlugin_Build_Standalone
    std::unique_ptr<StandaloneArrangement> standaloneArrangement_;
    PlacementClipboard clipClipboard_;
#endif
    std::unique_ptr<ReferenceAnalysisService> referenceAnalysisService_;

#if !JucePlugin_Build_Standalone
    // Host-plugin Capture state. ARA-capable builds create this only for unbound
    // insert instances; didBindToARA tears down any instance created before binding.
    // nullptr in Standalone instances and plugin instances bound to ARA.
    std::unique_ptr<Capture::CaptureSession> captureSession_;

    // External edit session state (message thread only). Lives on the processor
    // so the check-and-apply flow survives editor destruction (host closing the
    // plugin window) and continues on the processor's existing 30Hz timer.
    juce::File externalEditSessionDir_;
    ContentKey externalEditContentKey_;
    bool externalEditCorruptCurveShown_ = false;
    int externalEditAppliedCount_ = 0;
#endif



#if JucePlugin_Build_Standalone
    // Transport control (Standalone-only helpers; canonical truth is playHeadState_)
    std::atomic<double> playStartPosition_{0.0};  // 播放起始位置（按下 Play 时的绝对秒位置）

    // Standalone canonical BPM and time signature. These are the only owner-truth
    // for Standalone transport metadata. Host plugins read the host snapshot via
    // getHostTransportSnapshot().
    double bpm_{120.0};
    int    timeSigNumerator_{4};
    int    timeSigDenominator_{4};
#endif

    // Processor-owned canonical transport truth for Standalone/non-ARA. In ARA,
    // getPlayHeadState() returns the document-shared state published by the
    // realtime editor renderer.
    PlayHeadState playHeadState_;

    // Plugin piano roll camera session memory (message thread only, no locks).
    PluginPianoRollSessionState pianoRollSession_;

    // ---- Transport ramp (audio-thread only writes) ----
    static constexpr double kTransportRampDurationSeconds = 0.2;
    int64_t audioReadCursor_{0};                                 // 下一段尚未生成的设备样本位置
    int64_t transportCursor_{0};                                 // UI 冻结/恢复/最终落点
    float   currentOutputGain_{0.0f};                            // 块首样本增益
    float   targetOutputGain_{0.0f};                             // ramp 目标增益（0 淡出，1 淡入）
    int     rampSamplesRemaining_{0};                            // ramp 剩余样本数
    int64_t transitionCompletionCursor_{0};                      // transition 完成落点
    RuntimePhase transitionCompletionPhase_{RuntimePhase::Stopped}; // transition 完成后的 phase
    bool    transitionActive_{false};                            // 是否处于 transition
    double  preparedPlaybackSampleRate_{0.0};                    // 首次 prepare 或真实采样率变化触发 CRS prepare

    // ---- Seqlock command dispatch — single control-thread writer ----
    // controlSequence_: even = stable snapshot ready, odd = writer inside.
    // Each control API: fetch_add to odd → write all fields → fetch_add to even.
    // Audio thread reads snapshot at block start when seq is even && seq != applied.
    // No mutex. No CAS-clear. Latest complete snapshot always preserved.
    //
    // Seqlock-protected fields carry control-thread intent in seconds:
    //   pendingCommand_            — the transport operation to apply
    //   pendingPresentationTime_   — UI freeze position (seconds)
    //   pendingCompletionTime_     — transition landing position (seconds)
    //   pendingTerminalPhase_      — target phase after transition completes
    std::atomic<uint64_t> controlSequence_{0};
    std::atomic<TransportCommand> pendingCommand_{TransportCommand::None};
    std::atomic<double> pendingPresentationTime_{0.0};
    std::atomic<double> pendingCompletionTime_{0.0};
    std::atomic<RuntimePhase> pendingTerminalPhase_{RuntimePhase::Stopped};
    uint64_t appliedControlSequence_{0};  // audio-thread only

    // 走带命令统一提交：每条命令一次 seqlock 提交。
    // presentationSeconds = F（受理时的呈现秒或冻结秒；Seek 等于目标秒）
    // completionSeconds   = L（完成秒；Play/Pause 取 F，Stop 取 0，定点暂停取显式秒，Seek 取目标秒）
    // terminalPhase       = Q（命令终态；Seek 取受理时公开的播放态）
    void postTransportCommand(TransportCommand cmd, double presentationSeconds,
                              double completionSeconds, RuntimePhase terminalPhase);

    // 块首命令转移：六命令 × 四状态的唯一实现。
    void applyTransportTransition(TransportCommand cmd, int64_t presentationSample,
                                  int64_t completionSample, RuntimePhase terminalPhase, int rampTotal);

    // 淡出中：读前沿继续推进、冻结游标不动、增益目标为 0。
    bool isFadingOut() const noexcept { return transitionActive_ && targetOutputGain_ == 0.0f; }

    // 对外呈现的播放态：淡出中由完成态决定，否则由音频相位决定。
    bool shouldPresentAsPlaying() const noexcept
    {
        return isFadingOut() ? transitionCompletionPhase_ == RuntimePhase::Playing
                             : phase_ == RuntimePhase::Playing;
    }

    // 本块控制快照未被控制写者打断：命令消费与镜像发布共用同一判据。
    bool controlSnapshotHeld(uint64_t blockSequence, uint64_t blockEpoch) const noexcept
    {
        return controlSequence_.load(std::memory_order_acquire) == blockSequence
            && playHeadState_.presentationEpoch.load(std::memory_order_acquire) == blockEpoch;
    }

    // Audio-thread runtime phase (Standalone only).
    RuntimePhase phase_{RuntimePhase::Stopped};

#if !JucePlugin_Build_Standalone
    // Independent host metadata snapshot (no loop fields; loop truth lives in
    // playHeadState_). BPM/recording/time-signature presentation only.
    // Write-once per processBlock by updateHostTransportSnapshot(); never touched
    // by any setter.
    std::atomic<double> hostTransportBpm_{120.0};
    std::atomic<bool> hostTransportIsRecording_{false};
    std::atomic<int> hostTransportTimeSignatureNumerator_{4};
    std::atomic<int> hostTransportTimeSignatureDenominator_{4};
    // Audio-thread-only dedup baseline for change detection (written and read
    // exclusively inside updateHostTransportSnapshot on the audio thread).
    double lastPushedHostBpm_{120.0};
    int lastPushedHostTimeSigNum_{4};
    int lastPushedHostTimeSigDen_{4};
    // RT-safe change counter: bumped by the audio thread when metadata differs
    // from the pushed baseline. Message thread polls this in the editor
    // heartbeat and refreshes BPM/time-signature UI only on move.
    std::atomic<uint32_t> hostTransportMetadataGeneration_{0};
    HostTransportSnapshot updateHostTransportSnapshot(const juce::AudioPlayHead::PositionInfo& positionInfo);
#endif

    std::shared_ptr<ResamplingManager> resamplingManager_;

    std::unordered_set<ContentKey> pendingTimeToolSeedKeys_; // message-thread only
    std::deque<OriginalF0FailureEvent> pendingF0FailureEvents_; // message-thread only

    // 运行时惰性解析进程级 F0 服务，消除冷启动空快照
    // 仅在 initializeRuntimeState() 中构造，避免 scanner 在构造期间启动线程
    std::unique_ptr<F0ExtractionService> f0ExtractionService_;

    // Completion gate：F0 commit / Reference 分析 completion / 模型切换 completion
    // 回调（均捕获裸 this/processor）与析构互斥的唯一生命周期闸门。析构最先持锁置
    // closed=true：已进入的回调完成后才置位，此后进入者持锁见 closed 即返回，
    // 不再访问 owner。
    std::shared_ptr<ProcessRenderRuntime::CompletionGate> completionGate_{
        std::make_shared<ProcessRenderRuntime::CompletionGate>()};

    // UI state
    bool showWaveform_{true};
    // Discrete UI zoom percentage (75/90/100/110/125/150), per-processor-instance
    // single source of truth. Written via setUiZoomPercent (relaxed store); Editor
    // observes via relaxed load. Persisted in OTST v11 / OTSS v3.
    std::atomic<int> uiZoomPercent_{100};
    int trackHeight_{120};

    // 由宿主生命周期入口（prepareToPlay / createEditor / didBindToARA）调用，
    // 绝不从 processBlock 调用；并发由 call_once 协调。
    // 幂等；抛异常时 once_flag 复位，后续入口可重试。
    bool initializeRuntimeState() noexcept;
    // call_once 事务体：局部构造 → noexcept 发布成员。可抛。
    void initializeRuntimeStateOnce();
    std::atomic<bool> runtimeStateInitialized_{false};
    std::once_flag runtimeInitOnce_;

    // 状态恢复核心：解析并应用完整 raw payload。调用方保证 runtime 已初始化
    // （runtimeStateInitialized_ == true），因此不得触碰 initializeRuntimeState()。
    // 用于 setStateInformation 的立即恢复路径和 deferred replay 路径。
    bool restoreStatePayload(const void* data, int sizeInBytes);
    // 初始化成功后统一 replay 缓存的 deferred state（若有）。
    void replayDeferredState() noexcept;

#if JucePlugin_Build_Standalone
    ContentKey ensureSourceAndCreateStandaloneClip(PreparedImport&& prepared, uint64_t& sourceId);
#endif

    ContentRenderService* resolveMutableLocalContentRenderService(ContentKey key) const noexcept;
    const ContentRenderService* resolveReadableContentRenderService(ContentKey key) const noexcept;

    void analysisFinished(ContentKey key,
                          const ReferenceFeatureSet& result);

    /** 混音全部试听源：pianoKeyAudition 无条件混入；notePitchAudition 仅实时处理时混入。 */
    void mixAuditions(juce::AudioBuffer<float>& buffer, int numSamples, double sampleRate);

public:
    // Track State Management
    // Track height (shared state)
    void setTrackHeight(int height);
    int getTrackHeight() const { return trackHeight_; }

    void setShowWaveform(bool shouldShow) { showWaveform_ = shouldShow; }
    bool getShowWaveform() const { return showWaveform_; }

    /**
     * 重置推理后端（切换 GPU/CPU 时调用，UI 线程）：
     * 向进程寿命 control worker 投递命令（暂停/恢复 render worker、Session 销毁、
     * AccelerationDetector reset/detect、重建全部在其上串行执行）→ 立即返回。
     * worker 完成操作、恢复 render worker 并结算事务后，经消息线程投递 completion。
     * gate 关闭后回调直接丢弃。
     */
    bool resetInferenceBackend(bool forceCpu, ProcessingPreferenceRuntimeCallback completion = {});

    bool setF0ModelType(F0ModelType type, juce::String* failureReason = nullptr);
    ProcessingPreferenceRuntimeOperations getProcessingPreferenceRuntimeOperations();

    /** 清除缓存并重新渲染所有 clip（UI 线程调用）。 */
    void invalidateAllContentCaches();

    bool isVocoderReady() const { return ProcessRenderRuntime::getInstance().isVocoderReady(); }
#if JucePlugin_Build_Standalone
    SourceStore* getSourceStore() noexcept { return sourceStore_.get(); }
    const SourceStore* getSourceStore() const noexcept { return sourceStore_.get(); }
#endif
    ContentRenderService* getContentRenderService() noexcept { return contentRenderService_.get(); }
    const ContentRenderService* getContentRenderService() const noexcept { return contentRenderService_.get(); }
    RenderCache::ChunkStats getReadableContentChunkStats(ContentKey key) const noexcept;

    // ── 编辑器离散状态置脏（唯一形态，A2/F1） ────────────────────────────────
    // owner 在其既有状态变更点 markEditorDiscreteDirty(位)；编辑器心跳一次
    // exchange(0) 消费并按位读取一次对应查询。位与 owner 一一对应：
    //   RenderWork   : 渲染 job 完成 / 每 chunk 结算 / 失败终态 / 内容 revision / 活动内容切换
    //   Analysis     : 原始 F0 与参考特征提取状态（遮罩显隐；编辑器本地 latch 复用同一位）
    //   Capture      : CaptureSession 存在性 / 全局状态 / 片段集合发布 / Failed 迁移
    //   ExternalEdit : 外部编辑应用完成（无障碍播报）
    //   LoopState    : 宿主 transport 循环态（音频线程可写）
    //   DemoTourStep / ActiveContent : 编辑器自有离散状态（编辑器本地位）
    enum class EditorDiscrete : std::uint32_t
    {
        None          = 0,
        RenderWork    = 1u << 0,
        Analysis      = 1u << 1,
        Capture       = 1u << 2,
        ExternalEdit  = 1u << 3,
        LoopState     = 1u << 4,
        DemoTourStep  = 1u << 6,
        ActiveContent = 1u << 7,
    };

    // 置脏必须是 release 发布：编辑器 acquire 消费后可观察到置位前的所有写入
    // （循环态、内容快照指针等），否则存在读到旧值而位已被消费的永久丢更新路径。
    void markEditorDiscreteDirty(EditorDiscrete state) noexcept
    {
        markEditorDiscreteDirtyOnMask(editorDiscreteDirty_, state);
    }

    /** 跨 processor 生命周期的置脏（捕获 mask 的 shared_ptr 副本调用）。 */
    static void markEditorDiscreteDirtyOnMask(const std::shared_ptr<std::atomic<std::uint32_t>>& mask,
                                              EditorDiscrete state) noexcept
    {
        mask->fetch_or(static_cast<std::uint32_t>(state), std::memory_order_release);
    }

    /** 心跳唯一消费点：一次取走全部置位（含编辑器本地位由编辑器自行合并）。 */
    std::uint32_t consumeEditorDiscreteDirty() noexcept
    {
        return editorDiscreteDirty_->exchange(0, std::memory_order_acquire);
    }
#if !JucePlugin_Build_Standalone
    /** Returns the unbound host-plugin Capture session, or nullptr in Standalone/ARA mode. */
    Capture::CaptureSession* getCaptureSession() noexcept;
    const Capture::CaptureSession* getCaptureSession() const noexcept;

    // ── External edit session ownership (message thread only) ──────────────────
    // 会话状态唯一真相在 Processor：Editor 销毁（宿主关窗）不清会话，返回检查与
    // 应用继续在 Processor 的 30Hz timerCallback 内进行；Processor 析构时清理。
    // 启动会话 / 按钮可用性仍由 Editor 委托到 Processor。
    bool externalEditSessionActive() const noexcept
    {
        return externalEditSessionDir_.getFullPathName().isNotEmpty();
    }
    // Accessibility: grows on every applied external edit, so an open editor can speak it.
    int getExternalEditAppliedCount() const noexcept { return externalEditAppliedCount_; }
    // 启动（或重新拉起）外部编辑会话；成功时处理器接管会话状态。
    bool externalEditLaunchRequested(ContentKey key, const EditableContentSnapshot& snapshot);

private:
#if !JucePlugin_Build_Standalone
    /** 30Hz timer 内的返回检查与应用（消息线程唯一所有权）。 */
    void pollReturnedExternalEdit();
#endif
public:
    /** RT-safe host metadata generation counter: bumped by the audio thread in
     *  updateHostTransportSnapshot when BPM/time signature change. The editor
     *  polls this (one acquire load per heartbeat tick) instead of the audio
     *  thread posting messages — no locks or allocations on the real-time path.
     *  Acquire pairs with the release bump so metadata stores are visible. */
    uint32_t getHostTransportMetadataGeneration() const noexcept
    { return hostTransportMetadataGeneration_.load(std::memory_order_acquire); }
#endif
#if JucePlugin_Build_Standalone
    StandaloneArrangement* getStandaloneArrangement() noexcept { return standaloneArrangement_.get(); }
    const StandaloneArrangement* getStandaloneArrangement() const noexcept { return standaloneArrangement_.get(); }
    StandaloneContentRepository* getStandaloneContentRepository() noexcept { return standaloneContentRepository_.get(); }
    const StandaloneContentRepository* getStandaloneContentRepository() const noexcept { return standaloneContentRepository_.get(); }
#endif

#if JucePlugin_Enable_ARA
    OpenTuneDocumentController* getDocumentController() const;
    /** 本插件实例 PlaybackRenderer 绑定的 regions。 */
    std::vector<juce::ARAPlaybackRegion*> getAssignedPlaybackRegions() const;
    void didBindToARA() noexcept override;

    void setNotePitchAuditionTargetRegion(juce::ARAPlaybackRegion* region) noexcept
    { notePitchAuditionTargetRegion_ = region; }
#endif

#if JucePlugin_Build_Standalone
    // Content and placement access (Standalone arrangement truth)
    uint64_t getPlacementId(int trackId, int placementIndex) const;
    int findPlacementIndexById(int trackId, uint64_t placementId) const;
    bool getPlacementByIndex(int trackId, int placementIndex, StandaloneArrangement::Placement& out) const;
    bool getPlacementById(int trackId, uint64_t placementId, StandaloneArrangement::Placement& out) const;
#endif
    PitchShiftSettings getPitchShiftSettings(ContentKey key) const;

    // ========================================================================
    // Plugin piano roll session memory (message thread only; never serialized)
    // ========================================================================
    /** 记住 placement 的最后完整镜头。 */
    void rememberPianoRollViewport(PianoRollPlacementIdentity placement, PianoRollViewportPrimitive viewport);

    /** 读取 placement 记住的镜头；无记录返回 nullopt。 */
    std::optional<PianoRollViewportPrimitive> readPianoRollViewport(const PianoRollPlacementIdentity& placement) const;

    // ⚡️ vocal-time-stretch §3.6 — TimeGrid accessors per content
    bool ensureTimeToolAnchorSeed(ContentKey key);

private:
    void enqueueStage2WhenCanonicalSettled(
        ContentKey key,
        std::shared_ptr<const EditableContentSnapshot> snapshot,
        std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer,
        double audioSampleRate);
    // 纯数据 StandardAuto 特征生产（static：不访问 processor 状态，analysisRevision
    // 由提交方在消息线程固定，worker 只读提交时捕获的不可变 snapshot）。
    static ReferenceFeatureSet buildStandardAutoReferenceFeatureSet(
        const EditableContentSnapshot& snapshot, int analysisRevision);
public:

    std::shared_ptr<ContentEditCommands> getContentCommands() const { return contentCommands_; }

    // Local edits carry their precise ranges; full mutations rebuild all content.
    // 秒域 local-mutation helper：保持现有 ARA/非 ARA 单一 Stage1 调度；
    // 帧域入口只负责按 pitchCurve hop 换算后调用它。
    void onContentLocalMutationCompletedSeconds(ContentKey key,
                                               const std::vector<NoteRangeSeconds>& affectedRanges,
                                               std::shared_ptr<const EditableContentSnapshot> snapshot);
    void onContentLocalMutationCompleted(ContentKey key,
                                         const std::vector<ContentEditRangeFrames>& affectedRanges);
    void onContentFullMutationCompleted(ContentKey key);
    void notifyContentEditCompleted(ContentKey key);

    void requestFullContentRender(ContentKey key);
    // Message thread: invalidates owner-derived content after a shared backend
    // change. Reached once per change through the CRS execution lease.
    void handleSharedBackendChanged();

    void handleStage1ChunkSettled(
        ContentKey key,
        std::shared_ptr<const EditableContentSnapshot> snapshot,
        std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer,
        double audioSampleRate);

    // ── ContentKey-based mutation and snapshot APIs (Phase 4.3) ─────────────────
    std::shared_ptr<const EditableContentSnapshot> getContentSnapshot(ContentKey key) const;

    bool setContentReferenceFeatures(ContentKey key, const ReferenceFeatureSet& features);

    bool replaceContentNotesForFullMutation(ContentKey key, std::vector<Note> notes);
    // Applies notes and the pitch curve from an external editor. The content
    // audio buffer is left in place and the existing renderer is asked to run.
    bool applyReturnedExternalEdit(ContentKey key, const ExternalEditDocument& document);
    // 写区 W（帧域）与音符秒区 N（秒域，可空）显式提交：N 非空按 N 替换音符，
    // N 为空是纯曲线提交（不动音符域）；joinAt 是写回后需要手工重接的段边界。
    ContentCommitSnapshot commitContentNotesAndSegments(ContentKey key,
                                        std::vector<Note> notes,
                                        std::vector<PitchCorrectionSegment> segments,
                                        ContentEditRangeFrames write,
                                        std::vector<NoteRangeSeconds> noteRanges,
                                        std::vector<int> joinAt = {});
    ContentCommitSnapshot commitContentNotesAndSegmentsInRanges(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        const std::vector<ContentEditRangeFrames>& writes,
        std::vector<NoteRangeSeconds> noteRanges,
        std::vector<int> joinAt = {});
    ContentCommitSnapshot commitContentNotesAndSegmentsWithOriginalF0(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        ContentEditRangeFrames write,
        std::vector<NoteRangeSeconds> noteRanges,
        std::vector<float> originalF0InRange,
        std::optional<std::vector<F0FrameRange>> erasedRanges = std::nullopt,
        std::vector<int> joinAt = {});
    // Message-thread transaction for selected-note Retune/Vibrato parameter edits.
    SelectedNoteParameterEditResult editSelectedNoteParameter(
        ContentKey key,
        const std::vector<int>& selectedNoteIndices,
        uint64_t expectedNotesRevision,
        AudioEditingScheme::ParameterId parameterId,
        float value,
        float retuneSpeedDefault,
        float vibratoDepthDefault,
        float vibratoRateDefault,
        juce::String undoDescription = "Edit note");
    struct SelectedNoteEqEditResult
    {
        SelectedNoteEqEditStatus status = SelectedNoteEqEditStatus::Failed;
        ContentCommitSnapshot contentSnapshot;
    };
    SelectedNoteEqEditResult editSelectedNoteEq(
        ContentKey key,
        const std::vector<int>& selectedNoteIndices,
        uint64_t expectedNotesRevision,
        const std::optional<EqSettings>& settings,
        juce::String undoDescription);
    // Message-thread transaction for ordinary Piano Roll selected-note deletion.
    SelectedNoteDeleteResult deleteSelectedPianoRollNotes(
        ContentKey key,
        const std::vector<int>& selectedNoteIndices,
        uint64_t expectedNotesRevision,
        juce::String undoDescription);
    // Message-thread transaction for Piano Roll note paste. The UI resolves the
    // paste start (source seconds) and passes the clipboard verbatim; the plan
    // (translation + topology) is computed here against one snapshot read.
    struct PasteNotesResult
    {
        PasteNotesStatus status = PasteNotesStatus::Failed;
        ContentCommitSnapshot contentSnapshot;
        std::vector<Note> pastedNotes;
    };
    PasteNotesResult pasteNotesAt(
        ContentKey key,
        const std::vector<Note>& clipboardNotes,
        double pasteStartTime,
        uint64_t expectedNotesRevision,
        juce::String undoDescription);
    enum class NoteDraftCommitStatus
    {
        Failed,
        StaleRevision,
        NoChange,
        Applied
    };
    struct NoteDraftCommitResult
    {
        NoteDraftCommitStatus status = NoteDraftCommitStatus::Failed;
        ContentCommitSnapshot contentSnapshot;
    };
    // Message-thread note-only transaction; patches and undo retain absolute seconds and ContentKey.
    NoteDraftCommitResult commitNoteDraft(
        ContentKey key,
        uint64_t expectedNotesRevision,
        const std::vector<Note>& workingNotes,
        juce::String undoDescription);
    NoteDraftCommitResult commitNoteBasedCorrectionDraft(
        ContentKey key,
        uint64_t expectedNotesRevision,
        const std::vector<Note>& workingNotes,
        const std::vector<F0FrameRange>& ranges,
        NoteGeneratorParams params,
        juce::String undoDescription);
    DrawNoteCommitResult drawNote(
        ContentKey key,
        const DrawNoteEditInput& input,
        uint64_t expectedNotesRevision,
        juce::String undoDescription);
    // Message-thread resize transaction: validate the mouse-down revision, then commit one scoped patch and undo action.
    enum class NoteResizeCommitStatus
    {
        Failed,
        StaleRevision,
        Applied
    };
    struct NoteResizeCommitResult
    {
        NoteResizeCommitStatus status = NoteResizeCommitStatus::Failed;
        ContentCommitSnapshot contentSnapshot;
        F0FrameRange affectedRange;
        bool pitchCurveEdited = false;
    };
    NoteResizeCommitResult resizePianoRollNote(
        ContentKey key,
        int noteIndex,
        NoteResizeEdge edge,
        double clampedTime,
        double minDuration,
        uint64_t expectedNotesRevision,
        const std::vector<PitchCorrectionSegment>& segments,
        F0FrameRange affectedRange,
        juce::String undoDescription);
    // Message-thread transaction for Scissors split/merge. The UI resolves the
    // split time and tolerance (pixel-faithful) and computes the pure planner plan;
    // stale check runs on the pre-commit snapshot revision only. Full note replace
    // + republish + undo (postcommit snapshot as undo after), zero render.
    ScissorsCommitResult applyScissorsNotes(
        ContentKey key,
        const std::vector<Note>& afterNotes,
        uint64_t expectedNotesRevision,
        juce::String undoDescription);
    EraserStrokeEditResult editEraserStroke(
        ContentKey key,
        F0FrameRange brushRange,
        const std::vector<int>& noteIndices,
        uint64_t expectedNotesRevision,
        juce::String undoDescription);
    ManualCorrectionEditResult applyManualCorrection(
        ContentKey key,
        const std::vector<ManualCorrectionOp>& ops,
        int dirtyStartFrame,
        int dirtyEndFrame,
        juce::String undoDescription);
    ContentCommitSnapshot commitContentNoteTopologyPatch(ContentKey key, ContentNoteRangePatch patch);
    // 一次替换整个 VolumeEnvelope，推进 notesRevision（owner 的 applyVolumeEnvelope
    // 只 ++notesRevision，不推进 contentRevision——gain 仅 playback 读 late apply，
    // 不使 render cache 失效），只走 republishPlaybackSource()（零 render enqueue）。
    ContentCommitSnapshot commitVolumeEnvelope(ContentKey key, AutomationLane envelope);
    // Message-thread transaction for VolumeEnvelope tool region-gain drag commit.
    // Reads one snapshot, plans region deltas against the baseline envelope with
    // expectedNotesRevision validation, commits via commitVolumeEnvelope, records
    // undo (fixed ContentKey). NoChange does not commit/undo.
    VolumeEnvelopeRegionEditResult editVolumeEnvelopeRegions(
        ContentKey key,
        const std::vector<int>& selectedNoteIndices,
        uint64_t expectedNotesRevision,
        float deltaGainDb,
        juce::String undoDescription);
    // Message-thread transaction for VolumeEnvelope tool double-click region reset.
    VolumeEnvelopeRegionEditResult resetVolumeEnvelopeRegion(
        ContentKey key,
        int noteIndex,
        uint64_t expectedNotesRevision,
        juce::String undoDescription);
    // 无渲染发布入口：按 content domain 调现有装配函数，只读最新 snapshot、
    // 发布携带该 snapshot（AutomationLane/TimeGrid/revision）的不可变播放源。
    void republishPlaybackSource(ContentKey key);
#if JucePlugin_Build_Standalone
    // 来源发布完成后重建 Standalone 编排快照中的冻结来源视图与固定几何。
    void refreshStandalonePlaybackSnapshot();
#endif
    bool setContentTimeGrid(ContentKey key,
                            std::shared_ptr<const TimeGridSnapshot> grid);
    bool applyTimeGridEdit(ContentKey key,
                           std::shared_ptr<const TimeGridSnapshot> before,
                           std::shared_ptr<const TimeGridSnapshot> after,
                           juce::String description);
    bool setContentDetectedKey(ContentKey key, const DetectedKey& detectedKey);
    bool setContentOriginalF0State(ContentKey key, OriginalF0State state);
    bool setContentOriginalF0FailureReason(ContentKey key, std::string reason);
    void recordOriginalF0FailureEvent(ContentKey key, const juce::String& reason);
    std::deque<OriginalF0FailureEvent> takeOriginalF0FailureEvents();
    bool applyContentPitchShiftState(ContentKey key, const PitchShiftEditState& state);
    PitchShiftEditAction* commitPitchShiftEdit(
        ContentKey key,
        const PitchShiftSettings& newSettings);
private:
    VolumeEnvelopeRegionEditResult commitVolumeEnvelopeRegionPlan(
        ContentKey key,
        ContentCommitSnapshot snapshot,
        VolumeEnvelopeRegionEditPlan plan,
        juce::String undoDescription);
    ContentCommitSnapshot commitContentNotesAndSegmentsInternal(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        std::vector<ContentEditRangeFrames> writes,
        std::vector<NoteRangeSeconds> noteRanges,
        std::vector<int> joinAt,
        std::vector<float> originalF0InRange,
        std::optional<std::vector<F0FrameRange>> erasedRanges);
    // 调式检测唯一入口（F0 提交成功链调用）：origin==Manual 的内容永不自动覆盖
    void updateContentKeyFromOriginalF0(ContentKey key);

public:
    void initializeLocalNoteTopology(ContentKey key, const NoteGeneratorParams& params);

    ReferenceAnalysisPreheatStatus preheatReferenceFeatures(ContentKey key);

#if JucePlugin_Build_Standalone
    // 三个数据函数不发结构通知：调用方的产品命令在条目入栈后统一发一次。
    std::optional<SplitOutcome> splitPlacementAtSeconds(int trackId, int placementIndex, double splitSeconds);
    std::optional<MergeOutcome> mergePlacements(int trackId, uint64_t leadingPlacementId, uint64_t trailingPlacementId, int targetPlacementIndex);
    std::optional<DeleteOutcome> deletePlacement(int trackId, int placementIndex);
    bool deleteTrack(int trackId, int visibleTrackCount);
    void runReclaimSweepOnMessageThread();   // public for test synchronous invocation
    void scheduleReclaimSweep();
#endif

    // Rendering & Buffering

    // Standalone transport control API — thin accessors over processor-owned
    // PlayHeadState. Host plugins/ARA use getPlayHeadState() const reference for UI.
    // Writes only via Standalone setter methods (play/pause/stop/setPosition/setLoopEnabled).
#if JucePlugin_Build_Standalone
    void play();
    void pause();
    void stop();
    void pauseAtPosition(double targetSeconds);
    void setPosition(double seconds);
    void setLoopEnabled(bool enabled);
#endif
    bool isPlaying() const noexcept { return getPlayHeadState().isPlaying.load(std::memory_order_relaxed); }

    /// 从 OutputSpectrumAnalyzer 复制最新 684 个对数频段：spectrum = 主频谱线，peaks = 峰值线（UI 线程调用）。
    void copyOutputSpectrum(SpectrumArray& spectrum,
                            SpectrumArray& peaks) const noexcept;
    bool isLoopEnabled() const noexcept { return getPlayHeadState().isLooping.load(std::memory_order_relaxed); }
    double getPosition() const { return getPlayHeadState().getPresentedPositionSeconds(); }
#if !JucePlugin_Build_Standalone
    HostTransportSnapshot getHostTransportSnapshot() const;
#endif

    /** Canonical transport truth; UI binds a const non-owning reference.
     *  In ARA mode, returns the document-level shared state published by the
     *  realtime editor renderer; every role/view reads the same current truth.
     *  In Standalone/non-ARA VST3, returns this processor's local state.
     *  Defined in PluginProcessor.cpp (requires complete OpenTuneDocumentController type). */
    const PlayHeadState& getPlayHeadState() const noexcept;

#if JucePlugin_Build_Standalone
    double getPlayStartPosition() const { return playStartPosition_.load(); }

    // 「从上次起点播放」：一次受理、一个位置、一次状态发布、一次诊断。
    // 起点取受理时刻的 playStartPosition_，公开播放位置与冻结秒同为该位置。
    void playFromLastStart();

    // 走带状态机的块级内部状态快照。仅用于测试与故障定位：调用方与 processBlock 同在
    // 一个线程时读到的是一次完整块后的确定状态；本访问器不做跨线程同步。
    struct TransportStateDiagnostics
    {
        RuntimePhase phase{RuntimePhase::Stopped};
        int64_t audioReadCursor{0};
        int64_t transportCursor{0};
        int64_t transitionCompletionCursor{0};
        RuntimePhase transitionCompletionPhase{RuntimePhase::Stopped};
        float currentOutputGain{0.0f};
        float targetOutputGain{0.0f};
        int rampSamplesRemaining{0};
        bool transitionActive{false};
    };
    TransportStateDiagnostics getTransportStateDiagnostics() const;

    // Standalone canonical BPM setter. Validates 1..999 range and writes only
    // the processor-owned canonical bpm_.
    void setBpm(double bpm);

    // Standalone canonical time signature setter. Validates numerator 1..64
    // and denominator in {1,2,4,8,16,32,64}; writes processor-owned canonical
    // state only.
    void setTimeSignature(int numerator, int denominator);
#endif

    // Each SharedCode target is single-format: the host-snapshot read path only
    // exists in host-plugin variants; Standalone reads its own canonical state.
#if JucePlugin_Build_Standalone
    double getBpm() const { return bpm_; }
    int getTimeSigNumerator() const { return timeSigNumerator_; }
    int getTimeSigDenominator() const { return timeSigDenominator_; }
#else
    double getBpm() const { return getHostTransportSnapshot().bpm; }
    int getTimeSigNumerator() const { return getHostTransportSnapshot().timeSignatureNumerator; }
    int getTimeSigDenominator() const { return getHostTransportSnapshot().timeSignatureDenominator; }
#endif

    /** Discrete UI zoom percentage; invalid values are rejected (state unchanged). */
    void setUiZoomPercent(int percent) noexcept;
    int getUiZoomPercent() const noexcept;

    SnapSettings getSnapSettings() const;
    void setSnapSettings(const SnapSettings& snap);

    /** Valid after runtime initialization. ARA shares the document's preferences. */
    AppPreferences& getAppPreferences() noexcept;
    const AppPreferences& getAppPreferences() const noexcept;

    UndoManager& getUndoManager() { return undoManager_; }
    PianoKeyAudition& getPianoKeyAudition() { return pianoKeyAudition_; }
    NoteAudition& getNoteAudition() { return *noteAudition_; }
    /** Message-thread terminal render notification (complete/failure/cancel). */
    using RenderTerminalCallback = std::function<void(ContentKey, bool)>;
    void setRenderTerminalCallback(RenderTerminalCallback callback);
    using PlacementChangedCallback = std::function<void()>;
    void setPlacementChangedCallback(PlacementChangedCallback callback);
    void notifyPlacementChanged();
#if JucePlugin_Build_Standalone
    /** Invalidation hint only; consumers must read the latest state after the current commit stack returns. */
    using ContentChangedCallback = std::function<void(ContentKey)>;
    void setContentChangedCallback(ContentChangedCallback callback);
    using ContentEditCompletedCallback = std::function<void(ContentKey)>;
    void setContentEditCompletedCallback(ContentEditCompletedCallback callback);
    using ExportReadinessChangedCallback = std::function<void()>;
    void setExportReadinessChangedCallback(ExportReadinessChangedCallback callback);
#endif
#if !JucePlugin_Build_Standalone
    // Accessibility: REAPER's transport state and positions (see ReaperHostBridge).
    juce::VST3ClientExtensions* getVST3ClientExtensions() override { return &reaperHost_; }
    std::optional<ReaperHostBridge::Transport> getReaperTransport() const { return reaperHost_.getTransport(); }
#else
    std::optional<ReaperHostBridge::Transport> getReaperTransport() const { return std::nullopt; }
#endif
    // Rendered (corrected) audio of a content. In ARA it is owned by the DocumentController,
    // not by this plugin instance, so resolve it through the shared service lookup.
    std::shared_ptr<const RenderCache> getReadableRenderCache(ContentKey key) const
    {
        const auto* renderService = resolveReadableContentRenderService(key);
        return renderService != nullptr ? renderService->getRenderCache(key) : nullptr;
    }

    /**
     * 音符移调试听（UI 线程调用）：按给定时间窗与目标频率请求一次
     * NotePitchAudition 预览；偏好关闭、key 无效或 targetHz 非法时停止试听。
     */
    void auditionNotePitch(ContentKey key, double startSeconds, double endSeconds, float targetHz);
    /** 停止当前音符移调试听（UI 线程调用，任意时刻调用均安全）。 */
    void stopNotePitchAudition();

private:
    void notifyContentChanged(ContentKey key);
#if JucePlugin_Build_Standalone
    UndoReplayState captureStandaloneReplayState() const;
    void settleStandaloneHistory();
#endif
    UndoManager undoManager_;
    PianoKeyAudition pianoKeyAudition_;
    std::shared_ptr<NoteAudition> noteAudition_ = std::make_shared<NoteAudition>();
    NotePitchAudition notePitchAudition_;
    PlacementChangedCallback placementChangedCallback_;
#if JucePlugin_Build_Standalone
    ContentChangedCallback contentChangedCallback_;
    ContentEditCompletedCallback contentEditCompletedCallback_;
    ExportReadinessChangedCallback exportReadinessChangedCallback_;
    void updateContentRenderStateChangedCallback();
#endif
    struct RenderTerminalSink { RenderTerminalCallback callback; };
    std::shared_ptr<RenderTerminalSink> renderTerminalSink_ = std::make_shared<RenderTerminalSink>();
    // Message-thread only: render generation of the last
    // successful terminal per content. A multi-chunk render settles every
    // queued chunk callback against the same fully settled cache, so success is
    // claimed once per key+render generation.
    std::unordered_map<ContentKey, uint64_t> lastCompletedRenderGeneration_;
    void notifyRenderTerminal(ContentKey key, bool completed, uint64_t renderGeneration = 0);
    void mixDocumentAuditions(juce::AudioBuffer<float>& buffer, int numSamples, double sampleRate) noexcept;
#if !JucePlugin_Build_Standalone
    ReaperHostBridge reaperHost_;
#endif
#if JucePlugin_Enable_ARA
    juce::ARAPlaybackRegion* notePitchAuditionTargetRegion_ = nullptr;
    std::atomic<AuditionRoute*> auditionRoute_{nullptr};
    std::atomic<PlayHeadState*> sharedPlayHeadStateForAudio_{nullptr};
    uint64_t renderTerminalSubscription_{0};
#endif
    OutputSpectrumAnalyzer outputSpectrumAnalyzer_;

    // Hard-cut render mutation request primitive (local owner). Range mapping stays
    // here; RenderJob assembly and enqueue are owned by the single
    // ContentRenderService::submitRenderRequest used by both owners.
    void requestRenderForLocalMutationRanges(
        ContentKey key,
        const std::vector<NoteRangeSeconds>& affectedRanges,
        std::shared_ptr<const EditableContentSnapshot> snapshot);

    // Owner-truth-only write helpers. These update the underlying content stores without triggering
    // immediate render. They are designed for write-back mutation paths (Correction/Final F0) and are
    // paired with onContentFullMutationCompleted() to trigger batch rendering.
    // 两个助手对称：曲线落在 applyPitchCurve，音符落在 applyNotes；提交核心按
    // 「写曲线 / 写音符」两个布尔组合出纯曲线、纯音符、混合三种提交，通知由核心统一发一次。
    bool writePitchCurveToOwner(ContentKey key, std::shared_ptr<PitchCurve> curve);
    bool writeNotesToOwner(ContentKey key, std::vector<Note> notes);
    // For OriginalF0 analysis data only — does NOT trigger audio rendering, only updates analysis state.
    bool writeOriginalF0ToOwner(ContentKey key, std::shared_ptr<PitchCurve> curve);

    // Cached pre-init state payload for deferred restore.
    // Scanner may perform a state round-trip (getStateInformation ->
    // setStateInformation) before prepareToPlay / createEditor / didBindToARA
    // complete runtime init. setStateInformation never triggers
    // initializeRuntimeState(); instead it caches the complete raw payload here
    // and replayDeferredState() restores it once init has succeeded.
    // Message-thread only: setStateInformation and the replay entry points all
    // run on the message thread, so no locking is required.
    juce::MemoryBlock pendingState_;

#if JucePlugin_Build_Standalone
public:
    // External Control API lifecycle.
    // Message thread. The sequence of the host entry points: initialise, then replay the deferred state.
    bool ensureRuntimeInitialized() noexcept
    {
        const bool ready = initializeRuntimeState();
        if (ready)
            replayDeferredState();
        return ready;
    }
    /** The control API of this build and run; null when the build has none or its run-time switch is off, and then
        every lifecycle call and every event hook that goes through it does nothing. */
    StandaloneProcessorControl* controlHost() const noexcept { return controlHost_.get(); }
    void setControlJobWakeCallback(std::function<void()> callback);

private:
    std::function<void()> controlJobWakeCallback_;
    std::unique_ptr<StandaloneProcessorControl> controlHost_;
#endif

#if JucePlugin_Build_Standalone
public:
    // Standalone export busy state, shared by the editor's export and (with the Control API)
    // export.start (Source/Control/Ops/ExportOps.cpp). One export of either side at a time, held
    // from the last admission before a worker starts to the moment its file is written or the
    // attempt fails. Message thread only — every tryBeginExport / finishExport / query runs on the
    // message thread; a plain bool, not a lock, so a repeated finishExport or a finish without a
    // begin is an assertable contract breach. Not gated by the control API, so UI-only builds share
    // the same state.
    bool tryBeginExport() noexcept
    {
        jassert(juce::MessageManager::existsAndIsCurrentThread());
        if (exportBusy_)
            return false;
        exportBusy_ = true;
        return true;
    }
    void finishExport() noexcept
    {
        jassert(juce::MessageManager::existsAndIsCurrentThread());
        jassert(exportBusy_);
        exportBusy_ = false;
    }
    bool isExportBusy() const noexcept
    {
        jassert(juce::MessageManager::existsAndIsCurrentThread());
        return exportBusy_;
    }

private:
    bool exportBusy_ = false;
#endif

public:
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(OpenTuneAudioProcessor)
};

} // namespace OpenTune
