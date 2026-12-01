#pragma once

#include "ContentKey.h"
#include "../Utils/F0Timeline.h"
#include "../Utils/Note.h"
#include "../Utils/AutomationLane.h"
#include "../Utils/PitchCurve.h"
#include "../Utils/TimeGrid.h"
#include "../Utils/PitchShiftSettings.h"
#include "../Utils/NoteGeneratorTypes.h"
#include "../Utils/DetectedKey.h"
#include "../DSP/ReferenceFeatures.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace OpenTune {

class PitchShiftEditAction;
class PianoRollEditAction;
class TimeGridEditAction;
struct EditableContentSnapshot;

using ContentCommitSnapshot = std::shared_ptr<const EditableContentSnapshot>;

struct ContentEditRangeFrames {
    int startFrame{0};
    int endFrameExclusive{0};
};

using ContentEditRangeSeconds = NoteRangeSeconds;

struct ContentNoteRangePatch {
    ContentEditRangeSeconds affectedRange;
    std::vector<Note> afterNotesInRange;
};

struct ContentNoteValueEdit {
    enum class Kind { TargetPitch, ShiftCents, SetPitchOffset, Parameters };
    Kind kind = Kind::TargetPitch;
    std::size_t position = 0;
    double targetMidi = 0.0;
    double deltaCents = 0.0;
    double pitchOffset = 0.0;
    std::optional<double> retuneSpeed;
    std::optional<double> vibratoDepth;
    std::optional<double> vibratoRate;
    std::optional<double> pitchDriftScale;
};

struct ContentNoteValueEditRequest {
    std::vector<ContentNoteValueEdit> edits;
};

struct ContentNoteValueEditPlan {
    std::vector<Note> notes;
    std::vector<std::size_t> changedPositions;
};

struct ContentNoteCorrectionPlan {
    F0FrameRange affectedRange;
    std::vector<Note> notes;
    std::vector<PitchCorrectionSegment> segments;
    std::shared_ptr<const PitchCurveSnapshot> correctedCurve;
};

// 逐段曲线重算结果：每段独立重算后合并的曲线快照、只含写区 W 内的修正段、
// 写区 W 列表、音符秒区 N（业务真实变动秒区，旧值 ∪ 新值，由调用方显式传入）
// 与需要重接的边界。
// noteRanges 非空时提交替换音符；为空时是纯曲线提交（不动音符域）。
struct ContentCorrectionRangesPlan {
    std::shared_ptr<const PitchCurveSnapshot> curve;
    std::vector<PitchCorrectionSegment> segments;
    std::vector<F0FrameRange> writes;
    std::vector<NoteRangeSeconds> noteRanges;
    std::vector<int> joinAt;
};

struct ContentAutoSnapPlan {
    enum class Status { NoChange, EmptyRange, Commit };
    Status status = Status::NoChange;
    std::vector<Note> notes;
    ContentCorrectionRangesPlan correction;
};

struct ContentEditCommitResult {
    ContentCommitSnapshot snapshot;
    // Non-owning: the content owner has already pushed this action into UndoManager.
    PianoRollEditAction* undoAction = nullptr;
};

// 帧选区参数烘焙的完整操作结果：规划、比较与提交都在产品命令内完成。
struct ContentFrameParameterBakeResult {
    enum class Status { NoCorrection, NoChange, CommitFailed, Committed };
    Status status = Status::NoCorrection;
    ContentEditCommitResult commit;
};

// 逐段 AUTO 规划的完整结果：notes 是规划后的全量音符，segments 是写区 W 内的
// 曲线段，generatedRanges 是真正生成出音符的请求段，writes 是提交的写区，
// noteRanges 是被替换音符的秒区 N，joinAt 是需要重接的边界。
struct ContentAutoTuneRangesPlan {
    std::vector<Note> notes;
    std::vector<PitchCorrectionSegment> segments;
    std::vector<F0FrameRange> generatedRanges;
    std::vector<F0FrameRange> writes;
    std::vector<NoteRangeSeconds> noteRanges;
    std::vector<int> joinAt;
};

// AUTO regenerate 的完整结果：本次唯一一次规划的完整计划 + 提交结果。
struct ContentAutoTuneRangesCommitResult {
    enum class Status { NothingGenerated, CommitFailed, Committed };
    Status status = Status::NothingGenerated;
    std::optional<ContentAutoTuneRangesPlan> plan;
    ContentEditCommitResult commit;
};

struct ContentDetectedKeyEditResult {
    DetectedKey before;
    bool changed = false;
};

class ContentEditCommands
{
public:
    virtual ~ContentEditCommands() = default;

    virtual bool replaceContentNotesForFullMutation(ContentKey key,
                                                     std::vector<Note> notes) = 0;

    // 只替换 notes（mergeNotesRange 合并入 affectedRange）、推进 notesRevision/contentRevision、
    // 发布新 snapshot；调用方统一按 affectedRange 调度局部 Stage1 重渲染；
    // 不推进 pitchRevision、不写 correction segments。
    virtual ContentCommitSnapshot commitNoteTopologyPatch(ContentKey key,
                                                          ContentNoteRangePatch patch) = 0;

    // 内容提交的唯一入口族：写区 W（帧域）与音符秒区 N（秒域，可空）显式传入。
    // N 非空按 N 替换音符；N 为空是纯曲线提交，不动音符域。
    // 两者同时为空才早退。
    // joinAt 是提交后需要手工重接的段边界（W 端点被手工段严格跨过时登记）。
    virtual ContentCommitSnapshot commitNotesAndSegments(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        ContentEditRangeFrames write,
        std::vector<NoteRangeSeconds> noteRanges,
        std::vector<int> joinAt = {}) = 0;

    virtual ContentCommitSnapshot commitNotesAndSegmentsInRanges(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        const std::vector<ContentEditRangeFrames>& writes,
        std::vector<NoteRangeSeconds> noteRanges,
        std::vector<int> joinAt = {}) = 0;

    virtual ContentCommitSnapshot commitNotesAndSegmentsWithOriginalF0(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        ContentEditRangeFrames write,
        std::vector<NoteRangeSeconds> noteRanges,
        std::vector<float> originalF0InRange,
        std::optional<std::vector<F0FrameRange>> erasedRanges = std::nullopt,
        std::vector<int> joinAt = {}) = 0;

    virtual ContentEditCommitResult commitNotesAndSegmentsUndoable(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        ContentEditRangeFrames write,
        std::vector<NoteRangeSeconds> noteRanges,
        std::vector<int> joinAt,
        const juce::String& description) = 0;

    virtual ContentEditCommitResult commitNotesAndSegmentsUndoableInRanges(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        const std::vector<ContentEditRangeFrames>& writes,
        std::vector<NoteRangeSeconds> noteRanges,
        const juce::String& description,
        std::vector<int> joinAt = {}) = 0;

    // 唯一共享提交核心：提交、按各自快照的曲线几何建 undo action、入栈；
    // 不通知完成（通知归 commitNotesAndSegmentsUndoableInRanges）。
    // writes 与 noteRanges 同时为空才早退：只给 noteRanges 是纯音符提交。
    virtual ContentEditCommitResult commitNotesAndSegmentsWithUndoInRanges(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        const std::vector<ContentEditRangeFrames>& writes,
        std::vector<NoteRangeSeconds> noteRanges,
        const juce::String& description,
        std::vector<int> joinAt = {}) = 0;

    // before/after 的重接边界各按自身快照的修正段与写区求，不共用同一份。
    virtual std::unique_ptr<PianoRollEditAction> createPianoRollEditAction(
        ContentKey key,
        const std::vector<Note>& beforeNotes,
        const std::vector<PitchCorrectionSegment>& beforeSegments,
        ContentCommitSnapshot after,
        const std::vector<ContentEditRangeFrames>& writes,
        std::vector<NoteRangeSeconds> noteRanges,
        const juce::String& description) const = 0;

    // 每个音符各自的精确帧界（排序并合并重叠/相邻），不做首尾包络。
    static std::vector<F0FrameRange> noteFrameRanges(
        const PitchCurveSnapshot& curve,
        const std::vector<Note>& notes,
        const std::vector<std::size_t>& positions);

    // 逐段重算曲线：每段独立在 scratch 曲线上重算，最后只投影各段 ±16 帧扩区
    // 与相交手工段覆盖的帧。段间空档保持原样。
    // noteRanges 是本次业务真实变动的音符秒区（旧值 ∪ 新值），由调用方显式传入：
    // planner 不再按写区扫描音符反推 N。纯曲线调用点传空。
    static std::optional<ContentCorrectionRangesPlan> planNoteCorrectionInRanges(
        const EditableContentSnapshot& before,
        const std::vector<Note>& notes,
        const std::vector<F0FrameRange>& ranges,
        std::vector<NoteRangeSeconds> noteRanges,
        const NoteGeneratorParams& params);

    // 帧选区参数烘焙的完整操作：按选择顺序在同一个 scratch 上逐段重算，
    // 只烘焙 displayedCurve 上原有修正的段，无变化不提交，需要时一次性撤销提交。
    // displayedCurve/displayedNotes/presentedSnapshot 由调用方各取一次，命令内不再重读。
    static ContentFrameParameterBakeResult commitFrameParameterBake(
        ContentEditCommands* commands,
        ContentKey key,
        std::shared_ptr<const PitchCurveSnapshot> displayedCurve,
        const std::vector<Note>& displayedNotes,
        const std::vector<F0FrameRange>& ranges,
        const EditableContentSnapshot& presentedSnapshot,
        float retuneSpeed,
        float vibratoDepth,
        float vibratoRate,
        const juce::String& description);

    virtual ContentAutoSnapPlan planAutoSnap(
        const EditableContentSnapshot& snapshot,
        const std::optional<std::vector<std::size_t>>& targets,
        const ScaleSnapConfig& scaleSnap,
        const NoteGeneratorParams& params) const = 0;

    static std::optional<ContentAutoTuneRangesPlan> planAutoTuneRanges(
        const EditableContentSnapshot& snapshot,
        const std::vector<F0FrameRange>& ranges,
        const NoteGeneratorParams& params,
        const std::optional<ScaleSnapConfig>& scaleSnap);

    static bool canGenerateNotesOnly(const EditableContentSnapshot& snapshot);
    static std::optional<ContentNoteRangePatch> planGenerateNotesOnly(
        const EditableContentSnapshot& snapshot, const NoteGeneratorParams& params);
    static std::optional<ContentNoteRangePatch> planInitialNotesOnly(
        const EditableContentSnapshot& snapshot, const NoteGeneratorParams& params);

    virtual bool setTimeGrid(ContentKey key,
                             std::shared_ptr<const TimeGridSnapshot> grid) = 0;

    // Commits the grid and pushes the action; the returned pointer is non-owning.
    virtual TimeGridEditAction* commitTimeGridEdit(
        ContentKey key,
        std::shared_ptr<const TimeGridSnapshot> before,
        std::shared_ptr<const TimeGridSnapshot> after,
        const juce::String& description) = 0;

    virtual std::optional<ContentDetectedKeyEditResult> setDetectedKey(
        ContentKey key, const DetectedKey& detectedKey) = 0;

    virtual bool applyPitchShiftState(ContentKey key,
                                      const PitchShiftEditState& state) = 0;

    // Commits the shift and pushes the action; the returned pointer is non-owning.
    virtual PitchShiftEditAction* commitPitchShiftEdit(
        ContentKey key,
        const PitchShiftSettings& newSettings) = 0;

    // AUTO regenerate 的完整内容提交、owner 入栈原生 action 与编辑完成通知。
    // 只规划一次；plan 即本次提交实际使用的计划。
    virtual ContentAutoTuneRangesCommitResult commitAutoTuneRangesUndoable(
        ContentKey key,
        const std::vector<F0FrameRange>& ranges,
        const NoteGeneratorParams& params,
        const std::optional<ScaleSnapConfig>& scaleSnap,
        const juce::String& description) = 0;

    // Whole-content notes-only command. The content owner submits the topology and
    // handles render, dirty and redo. Generating notes leaves corrections untouched.
    virtual bool generateNotesOnly(ContentKey key, const NoteGeneratorParams& params) = 0;
    virtual bool commitGeneratedNotesOnly(ContentKey key, ContentNoteRangePatch patch) = 0;

    // Shared note-field rules used by editor tools and Control API operation planning.
    ContentNoteValueEditPlan planNoteValueEdit(
        const std::vector<Note>& notes,
        const ContentNoteValueEditRequest& request) const;

    // TimeGrid anchor seed entry (async preheat + seed). Actual grid changes are
    // finalized by the processor owner, including redo invalidation and edit notification.
    virtual bool ensureTimeToolAnchorSeed(ContentKey key) = 0;

    // 一次替换整个 AutomationLane，只推进 notesRevision（gain 仅 playback 读
    // late apply，不推进 contentRevision、不使 RenderCache 失效），调用
    // republishPlaybackSource()；不 enqueue render。
    virtual ContentCommitSnapshot commitVolumeEnvelope(ContentKey key,
                                                       AutomationLane envelope) = 0;

    // 无渲染发布入口：按 content domain 调现有装配函数，只读最新 snapshot、
    // 发布包含最新 AutomationLane 与 TimeGrid 的不可变播放源。
    virtual void republishPlaybackSource(ContentKey key) = 0;
};

} // namespace OpenTune
