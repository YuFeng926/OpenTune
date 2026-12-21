#pragma once

#include "ContentKey.h"
#include "NoteIndex.h"
#include "../Utils/F0Timeline.h"
#include "../Utils/Note.h"
#include "../Utils/AudioEditingScheme.h"
#include "../Utils/AutomationLane.h"
#include "../Utils/PitchCurve.h"
#include "../Utils/TimeGrid.h"
#include "../Utils/PitchShiftSettings.h"
#include "../Utils/NoteGeneratorTypes.h"
#include "../Utils/ScaleSnap.h"
#include "../Utils/DetectedKey.h"
#include "../DSP/ReferenceFeatures.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <cstddef>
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

struct ContentNoteRangePatch {
    NoteRangeSeconds affectedRange;
    std::vector<Note> afterNotesInRange;
};

/** One note a commit of note seconds ranges replaced: the note before at its storage position and the note
    that took its place after, either side empty when a range holds a different number of notes on the two
    sides. Positions index the before and after note arrays; a same-sized replacement pairs the k-th note of
    each side in start-time order, notes that start together in end-time order. */
struct ContentNoteChange {
    std::optional<std::size_t> before;
    std::optional<std::size_t> after;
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

// 逐段曲线重算结果：每段独立重算后合并的曲线快照、只含写区 W 内的修正段、
// 写区 W 列表、音符秒区 N（业务真实变动秒区，旧值 ∪ 新值，由调用方显式传入）。
// noteRanges 非空时提交替换音符；为空时是纯曲线提交（不动音符域）。
struct ContentCorrectionRangesPlan {
    std::shared_ptr<const PitchCurveSnapshot> curve;
    std::vector<PitchCorrectionSegment> segments;
    std::vector<F0FrameRange> writes;
    std::vector<NoteRangeSeconds> noteRanges;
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
    // The notes the commit replaced: every note overlapping the commit's note seconds ranges.
    std::vector<ContentNoteChange> noteChanges;
};

// 帧选区参数烘焙的完整操作结果：规划、比较与提交都在产品命令内完成。
struct ContentFrameParameterBakeResult {
    enum class Status { NoCorrection, NoChange, CommitFailed, Committed };
    Status status = Status::NoCorrection;
    ContentEditCommitResult commit;
};

// 逐段 AUTO 规划的完整结果：notes 是规划后的全量音符，segments 是写区 W 内的
// 曲线段，generatedRanges 是真正生成出音符的请求段，writes 是提交的写区，
// noteRanges 是被替换音符的秒区 N。没有生成音符的请求段不产生曲线写入。
struct ContentAutoTuneRangesPlan {
    std::vector<Note> notes;
    std::vector<PitchCorrectionSegment> segments;
    std::vector<F0FrameRange> generatedRanges;
    std::vector<F0FrameRange> writes;
    std::vector<NoteRangeSeconds> noteRanges;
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

    // 内容提交的唯一入口族：写区 W（帧域）与音符秒区 N（秒域，可空）显式传入。
    // N 非空按 N 替换音符；N 为空是纯曲线提交，不动音符域。
    // 两者同时为空才早退。
    virtual ContentCommitSnapshot commitNotesAndSegmentsInRanges(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        const std::vector<F0FrameRange>& writes,
        std::vector<NoteRangeSeconds> noteRanges) = 0;

    virtual ContentCommitSnapshot commitNotesAndSegmentsWithOriginalF0(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        F0FrameRange write,
        std::vector<NoteRangeSeconds> noteRanges,
        std::vector<float> originalF0InRange,
        std::optional<std::vector<F0FrameRange>> erasedRanges = std::nullopt) = 0;

    virtual ContentEditCommitResult commitNotesAndSegmentsUndoableInRanges(
        ContentKey key,
        std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        const std::vector<F0FrameRange>& writes,
        std::vector<NoteRangeSeconds> noteRanges,
        const juce::String& description) = 0;

    virtual std::unique_ptr<PianoRollEditAction> createPianoRollEditAction(
        ContentKey key,
        const std::vector<Note>& beforeNotes,
        const std::vector<PitchCorrectionSegment>& beforeSegments,
        ContentCommitSnapshot after,
        const std::vector<F0FrameRange>& writes,
        std::vector<NoteRangeSeconds> noteRanges,
        const juce::String& description) const = 0;

    // 每个音符各自的精确帧界（排序并合并重叠/相邻），不做首尾包络。
    static std::vector<F0FrameRange> noteFrameRanges(
        const PitchCurveSnapshot& curve,
        const std::vector<Note>& notes,
        const std::vector<std::size_t>& positions);

    // 目标帧区间的候选音符存储索引：以 PitchCurve::correctionCalculationRange
    // 的唯一计算区为时间窗，向 notesIndex 查询后映射为存储索引（按查询位置顺序，
    // 核心按存储索引升序归一）。notesIndex 必须描述与 curve 同帧轴的 notes 数组。
    static std::vector<std::size_t> candidateNoteStorageIndicesForCorrection(
        const NoteIndex& notesIndex,
        const PitchCurveSnapshot& curve,
        int startFrame,
        int endFrameExclusive);

    // 逐段重算曲线：每个请求段独立在 scratch 曲线上重算，写区 W 就是该请求段本身，
    // 只投影范围内的修正段。段间空档保持原样。
    // noteRanges 是本次业务真实变动的音符秒区（旧值 ∪ 新值），由调用方显式传入：
    // planner 不再按写区扫描音符反推 N。纯曲线调用点传空。
    // notesIndex 必须描述传入的 notes 数组（同规模、同起止/顺序）；值编辑可直接复用
    // 快照索引。候选按每个 merged range 各自查询，不做远距离写区并集。
    // 音符自身存储参数是权威，planner 不施加任何参数覆盖；
    // followGlobalRetuneSpeed 只解析 retuneSpeed<0 的遗留哨兵。
    // SNAP 只授权本次明确指定的音符所生成的段。
    static std::optional<ContentCorrectionRangesPlan> planNoteCorrectionInRanges(
        const EditableContentSnapshot& before,
        const std::vector<Note>& notes,
        const NoteIndex& notesIndex,
        const std::vector<F0FrameRange>& ranges,
        std::vector<NoteRangeSeconds> noteRanges,
        float followGlobalRetuneSpeed,
        const std::vector<std::size_t>& snapTargets = {});

    // F0 选区参数编辑：只命中已有修正段，更新段参数快照后从段自身重算。
    // 无段命中返回 NoCorrection，不创建任何修正段。
    // displayedNotesIndex 必须描述 displayedNotes（同规模、同起止/顺序）。
    static ContentFrameParameterBakeResult commitSegmentParameterEdit(
        ContentEditCommands* commands,
        ContentKey key,
        std::shared_ptr<const PitchCurveSnapshot> displayedCurve,
        const std::vector<Note>& displayedNotes,
        const NoteIndex& displayedNotesIndex,
        const std::vector<F0FrameRange>& ranges,
        AudioEditingScheme::ParameterId parameterId,
        float value,
        float pitchRatio,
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
    // The result is the content snapshot after the command; null when it changed nothing.
    virtual ContentCommitSnapshot generateNotesOnly(ContentKey key, const NoteGeneratorParams& params) = 0;
    virtual ContentCommitSnapshot commitGeneratedNotesOnly(ContentKey key, ContentNoteRangePatch patch) = 0;

    // The notes a commit of noteSecondsRanges replaces: before and after notes strictly overlapping any
    // range, paired as ContentNoteChange describes. This is the single rule for the notes of a committed
    // range replacement, shared by commits, dryRun predictions and Control's note listing.
    static std::vector<ContentNoteChange> contentNoteChanges(
        const std::vector<Note>& before,
        const std::vector<Note>& after,
        const std::vector<NoteRangeSeconds>& noteRanges);

    // 唯一音符值编辑原语：按请求就地改音符字段并返回本次实际变化的索引。
    static void applyNoteValueEditsInPlace(
        std::vector<Note>& notes,
        const ContentNoteValueEditRequest& request,
        std::vector<std::size_t>& changedPositions);

    // Shared note-field rules used by editor tools and Control API operation planning.
    ContentNoteValueEditPlan planNoteValueEdit(
        std::vector<Note> notes,
        const ContentNoteValueEditRequest& request) const;

    // TimeGrid anchor seed entry (async preheat + seed). Actual grid changes are
    // finalized by the processor owner, including redo invalidation and edit notification.
    virtual bool ensureTimeToolAnchorSeed(ContentKey key) = 0;

    // 一次替换整个 AutomationLane，只推进 notesRevision（gain 仅 playback 读
    // late apply，不推进 contentRevision、不使 RenderCache 失效）；由 Processor
    // 事务末尾 republish，不 enqueue render。
    virtual ContentCommitSnapshot commitVolumeEnvelope(ContentKey key,
                                                       AutomationLane envelope) = 0;
};

} // namespace OpenTune
