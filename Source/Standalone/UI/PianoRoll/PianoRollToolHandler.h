/**
 * PianoRoll 工具交互处理器（PianoRollToolHandler）
 *
 * 将鼠标/键盘事件路由到当前选中的编辑工具（Select / HandDraw / DrawNote /
 * LineAnchor / AutoTune），并通过 Context 回调与 PianoRollComponent 通信。
 * 本类不持有任何音频/编辑数据，只负责交互逻辑的状态机。
 */
#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_basics/juce_audio_basics.h>
#include "Utils/AudioEditingScheme.h"
#include "Utils/F0Timeline.h"
#include "Utils/ContentTimelineProjection.h"
#include "Utils/KeyShortcutConfig.h"
#include "Utils/Note.h"
#include "../../../Utils/AutomationLane.h"
#include "Utils/PitchCurve.h"
#include "Utils/ScaleSnap.h"          // ScaleSnapConfig — OpenDyne Pitch 吸附
#include "UI/ToolIds.h"
#include "PianoRollTimeMap.h"
#include "InteractionState.h"
#include "UI/ViewMapper.h"
#include "../../../Content/ContentEditCommands.h"
#include "../../../Content/EditableContentSnapshot.h"
#include "../../../Utils/SelectedNoteDeleteEdit.h"
#include "../../../Utils/VolumeEnvelopeRegionEdit.h"
#include "../../../Utils/EraserStrokeEdit.h"
#include "../../../Utils/ManualCorrectionEdit.h"
#include "../../../Utils/DrawNoteEdit.h"
#include <vector>
#include <functional>
#include <cstdint>
#include <optional>
#include <chrono>

namespace OpenTune {

// ============================================================================
// SourceEditRange — source-domain 编辑边界
//
// 数据层 Note/F0/curve/anchor 存储 source time。TimeGrid 负责 source <-> output，
// Projection 负责 output <-> timeline。ToolHandler 编辑入口只操作 source-domain，
// 所以编辑范围必须由 TimeGridSnapshot::totalDurationSeconds() 推导，不是 projection。
//
// invalid projection 表示没有 edit target，返回空编辑时间。
// ============================================================================
struct SourceEditRange
{
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    double minDurationSeconds = 0.0;

    static SourceEditRange fromTimeGrid(const TimeGridSnapshot& grid,
                                        double minDurationSeconds = 0.0) noexcept
    {
        return {0.0, grid.totalDurationSeconds(), minDurationSeconds};
    }

    bool contains(double sourceSeconds) const noexcept
    {
        return endSeconds > startSeconds
            && sourceSeconds >= startSeconds
            && sourceSeconds <= endSeconds;
    }

    void normalizeForCommit(double& startSecondsInSource,
                            double& endSecondsInSource) const noexcept
    {
        if (startSecondsInSource > endSecondsInSource)
            std::swap(startSecondsInSource, endSecondsInSource);

        startSecondsInSource = juce::jlimit(startSeconds, endSeconds, startSecondsInSource);
        endSecondsInSource = juce::jlimit(startSeconds, endSeconds, endSecondsInSource);

        if (endSecondsInSource - startSecondsInSource < minDurationSeconds) {
            endSecondsInSource = juce::jmin(endSeconds, startSecondsInSource + minDurationSeconds);
            startSecondsInSource = juce::jmax(startSeconds, endSecondsInSource - minDurationSeconds);
        }
    }
};

class PianoRollToolHandler
{
public:
    using ManualCorrectionOp = OpenTune::ManualCorrectionOp;

    // What happened to a note during keyboard editing - drives speech and audition.
    enum class KeyboardNoteEvent
    {
        Selected,    // moved to a note with an arrow, Home or End
        PitchMoved,  // pitch moved with Up/Down
        Info,        // full details requested (I key)
        NoNotes,     // there are no notes at all
        NoSelection, // notes exist but none is selected
        Split,              // X: split at the largest pitch change, index is the left part
        Merged,             // J: note merged with the next one, index is the result
        SplitInHalf,        // X: no clear pitch change, split in the middle
        NoteTooShort,       // X: note shorter than two minimal parts
        SplitAtCursor,      // Shift+X: index is the left part
        CursorUnknown,      // Shift+X: the host edit cursor is not known (not REAPER, or playing)
        CursorOutsideNote,  // Shift+X: the edit cursor is not inside the selected note
        NoAdjacentNote,     // J: no touching next note
        AllSelected,        // Ctrl+A: all notes selected
        ModulationChanged,  // arrows or Enter with the Pitch Modulation tool
        DriftChanged,       // arrows or Enter with the Pitch Drift tool
        Removed,            // Delete or Cut: index is the number of removed notes
        VolumeChanged,      // arrows or Enter with the Volume Envelope tool
        ArrowHint,          // plain Up/Down: say that Ctrl+Up/Down edits (index unused)
        PositionInfo,       // Shift+I: say where in the song the cursor actions work (index unused)
        RangeSelected,      // Shift+Left/Right: index is the note at the moving end
        NoteResized,        // Ctrl(+Shift)+Left/Right: index is the resized note
        SingleNoteNeeded,   // the action works on one selected note only
        EditFailed          // the edit was not committed (e.g. the notes changed meanwhile)
    };

    // PianoRoll 组件提供的回调上下文。
    // 所有数据读写均通过这些 std::function 回调完成，
    // 使 ToolHandler 可独立于具体组件实例进行测试。
    struct Context;
    struct PointerView
    {
        explicit PointerView(const Context& ctx)
            : projection(ctx.getContentProjection()), mapper(ctx.getViewMapper()),
              snapshot(ctx.getEditableContentSnapshot())
        {
            // 投影失效只阻止新增采样，释放时仍可用快照提交已有笔迹。
            if (projection.isValid() && snapshot && snapshot->timeGrid)
                timeMap.emplace(projection, *snapshot->timeGrid, mapper);
        }

        std::optional<double> xToSource(int x) const
        {
            if (!timeMap) return std::nullopt;
            return timeMap->xToSource(x);
        }

        int sourceToX(double seconds) const
        {
            return timeMap ? timeMap->sourceToX(seconds) : mapper.timeToX(0.0);
        }

        SourceEditRange editRange(double minDurationSeconds = 0.0) const
        {
            return SourceEditRange::fromTimeGrid(*timeMap->timeGrid, minDurationSeconds);
        }

        std::optional<double> editTimeAt(int x) const
        {
            const auto time = xToSource(x);
            return time && editRange().contains(*time) ? time : std::nullopt;
        }

        const ContentTimelineProjection projection;
        const ViewMapper mapper;
        // 声明顺序保证先释放借用网格的 map，再释放 owner。
        const std::shared_ptr<const EditableContentSnapshot> snapshot;
        std::optional<PianoRollTimeMap> timeMap;
    };
    PointerView pointerView() const { return PointerView(ctx_); }

    struct Context
    {
        std::function<InteractionState&()> getState;

        // Coordinate mapper — replaces timeToX/xToTime/freqToY/yToFreq callbacks.
        // Returns ViewMapper by value to ensure fresh coordinate state.
        std::function<ViewMapper()> getViewMapper;
        int contentOriginY;

        std::function<const std::vector<Note>&()> getCommittedNotes;
        std::function<const std::vector<Note>&()> getDisplayNotes;
        std::function<NoteInteractionDraft&()> getNoteDraft;
        std::function<void()> beginNoteDraft;
        std::function<void()> clearNoteDraft;
        std::function<DrawNoteCommitResult(const DrawNoteEditInput&, uint64_t, juce::String)> commitDrawNote;
        std::function<void(const DrawNoteCommitResult&, const std::vector<Note>&, int)> applyDrawNoteResult;
        // 手势已算好的唯一一份计划：revision 校验后原子提交，提交不再规划。
        std::function<bool(uint64_t expectedNotesRevision,
                           uint64_t plannedContentRevision,
                           std::vector<Note> workingNotes,
                           const ContentCorrectionRangesPlan& plan)> commitNoteCorrectionPlan;
        std::function<bool(uint64_t, int, NoteResizeEdge, double, double, juce::String)>
            commitNoteResize;
        // === OpenDyne（NotesPrimary）提交与配置回调 ===
        // Volume Envelope 事务：Processor 消息线程读 snapshot → planner 校验
        // expectedNotesRevision → commitVolumeEnvelope + undo（固定 ContentKey）。
        // NoChange 不提交/不 undo；StaleRevision 返回 snapshot 供 UI 刷新。
        std::function<VolumeEnvelopeRegionEditResult(const std::vector<int>&, uint64_t, float, juce::String)>
            editVolumeEnvelopeRegions;
        std::function<VolumeEnvelopeRegionEditResult(int, uint64_t, juce::String)>
            resetVolumeEnvelopeRegion;
        // Scissors 事务：Processor 读一次 snapshot 校验 revision → 按实际变动秒区走统一
        // 范围提交（W 空、N 非空）。失败/StaleRevision 返回 false（由 UI 刷新）。
        std::function<bool(const std::vector<Note>& afterNotes, juce::String undoDescription)> commitScissorsNotes;
        // Pitch Tool 拖拽吸附配置；nullopt = 无配置（默认 Chromatic，即 round 半音）。
        std::function<std::optional<ScaleSnapConfig>()> getActiveScaleSnap;
        std::function<bool()> shouldSnapWholeNoteMoveToStandardPitch;

        std::function<std::shared_ptr<const EditableContentSnapshot>()> getEditableContentSnapshot;
        // 唯一音符值编辑原语（就地改字段 + 返回变化索引）。
        std::function<void(std::vector<Note>&,
                           const ContentNoteValueEditRequest&,
                           std::vector<std::size_t>&)> applyNoteValueEditsInPlace;
        std::function<std::optional<ContentCorrectionRangesPlan>(const EditableContentSnapshot&,
                                                                 const std::vector<Note>&,
                                                                 const std::vector<F0FrameRange>&,
                                                                 const std::vector<NoteRangeSeconds>&)>
            planNoteCorrection;
        std::function<bool(const EditableContentSnapshot&, const std::vector<std::size_t>&,
                           const ScaleSnapConfig&, const juce::String&)> applyAutoSnap;
        std::function<uint64_t()> getNotesRevision;
        std::function<SelectedNoteDeleteResult(const std::vector<int>&, uint64_t, juce::String)>
            deleteSelectedPianoRollNotes;
        std::function<EraserStrokeEditResult(F0FrameRange, const std::vector<int>&, uint64_t, juce::String)>
            editEraserStroke;

        std::function<int()> getPianoKeyWidth;
        std::function<ContentTimelineProjection()> getContentProjection;
        std::function<juce::Rectangle<int>(const PointerView&)> getHandDrawPreviewBounds;
        std::function<juce::Rectangle<int>(const PointerView&)> getLineAnchorPreviewBounds;

        std::function<float()> getMinMidi;
        std::function<float()> getMaxMidi;
        std::function<float()> getRetuneSpeed;
        std::function<float()> getVibratoDepth;
        std::function<float()> getVibratoRate;
        std::function<AudioEditingScheme::Scheme()> getAudioEditingScheme;
        std::function<const KeyShortcutConfig::KeyShortcutSettings&()> getShortcutSettings;

        // === 精确 invalidation ===
        // 拖拽/缩放 note 内容变化时调用
        std::function<void(const std::vector<Note>&, const std::vector<Note>&,
                           const EditableContentSnapshot*)> invalidateLiveNotes;
        // 仅选择变化（Ctrl+A、点击选择、框选），不涉及 note 内容变化
        std::function<void()> invalidateSelectionFeedback;
        std::function<void()> parameterTargetWillChange;
        std::function<void()> parameterTargetDidChange;
        // 交互预览区域变化（hand draw、line anchor、draw note cursor preview）
        std::function<void(const juce::Rectangle<int>&)> invalidateInteractionPreview;
        std::function<void(const juce::MouseCursor&)> setMouseCursor;
        std::function<void()> grabKeyboardFocus;
        std::function<void(ToolId)> setCurrentTool;
        std::function<void()> showToolSelectionMenu;
        // timeSeconds, commit. commit == false is a scrub preview.
        std::function<void(double, bool)> notifyPlayheadChange;
        std::function<void(int, int)> notifyPitchCurveEdited;
        std::function<void()> notifyAutoTuneRequested;
        std::function<void()> notifyPlayPauseToggle;
        std::function<void()> notifyStopPlayback;
        bool transportShortcutsEnabled = true;
        // Returns false when Esc is not used here and should go on to the host.
        std::function<bool()> notifyEscapeKey;
        // notes is the current list (after a move it already holds the new pitch), index is a note or -1.
        std::function<void(KeyboardNoteEvent, const std::vector<Note>&, int)> notifyKeyboardNote;
        // Accessibility mode gate for the PR-added keyboard note navigation/editing.
        std::function<bool()> accessibilityModeEnabled;
        // Accessibility: REAPER's edit cursor in source seconds while the transport is stopped.
        std::function<std::optional<double>()> getEditCursorSourceTime;
        // Tool switched by a key: the screen reader announces the new tool.
        std::function<void(ToolId)> notifyToolChangedFromKeyboard;

        // === Note pitch audition (piano roll trigger/lifecycle) ===
        // startSeconds/endSeconds/targetHz: anchor note range + adjusted pitch.
        std::function<void(double, double, float)> auditionNotePitch;
        std::function<void()> stopNotePitchAudition;

        // === EQ Tool ===
        // 打开 EQ 弹窗预览：参数为主音符 index（纯点击 = mouseDown 记录的 pending
        // 主音符；框选 = 完成选择后的 anchor 音符）。只打开弹窗，不改 Note 数据。
        std::function<void(int)> openEqPreview;
        // Accessibility: Enter with the EQ tool opens the full EQ window with keyboard focus.
        std::function<void(int)> openEqFromKeyboard;
        // EQ 工具专属光标（组件侧构造一次，值拷贝共享 handle）。
        juce::MouseCursor eqCursor;

        std::function<ManualCorrectionEditResult(
            std::vector<ManualCorrectionOp>, int, int, juce::String)> editManualCorrection;
        std::function<bool(int, int)> selectNotesOverlappingFrames;
        std::function<std::shared_ptr<const PitchCurveSnapshot>()> getPitchCurve;
        std::function<F0Timeline()> getF0Timeline;

        std::function<void(juce::String)> setUndoDescription;

        // ============================================================
        // ⚡️ vocal-time-stretch §8.4/8.7 — Time tool / TimeGrid integration
        //
        // Component injects these for the Time tool to read/publish the
        // current content's TimeGrid snapshot.  All four callbacks
        // are optional: if the content has none (e.g., loose source
        // not yet bound), Time tool drag is suppressed by ToolHandler.
        // ============================================================
        std::function<std::shared_ptr<const TimeGridSnapshot>()> getActiveContentTimeGrid;
        // commitTimeGrid: publish (newSnapshot) and record undo with
        // (oldSnapshot) supplied by caller.  Returns true when the processor
        // accepted the snapshot (validation passed).
        std::function<bool(std::shared_ptr<const TimeGridSnapshot> /*newSnapshot*/,
                            std::shared_ptr<const TimeGridSnapshot> /*oldSnapshot*/,
                            juce::String /*description*/)> commitTimeGrid;
        // repaintTimeGridHandles: visual-only repaint for hover/select/drag
        // (handles are in the transparent overlay, not in the retained cache).
        std::function<void()> repaintTimeGridHandles;
    };

    explicit PianoRollToolHandler(Context context);

    void setTool(ToolId tool);
    void setPitchGridMode(PitchGridMode mode) { pitchGridMode_ = mode; }
    void mouseMove(const juce::MouseEvent& e);
    void mouseDown(const juce::MouseEvent& e, const PointerView* hitView = nullptr);
    void mouseDrag(const juce::MouseEvent& e);
    void mouseUp(const juce::MouseEvent& e);
    // ⚡️ §8.4 — double-click insert (Time tool only)
    void mouseDoubleClick(const juce::MouseEvent& e);

    bool keyPressed(const juce::KeyPress& key,
                    const KeyShortcutConfig::KeyBinding* pointerShortcut = nullptr);
    // 删除键命令入口（Delete/Backspace/'1'/Cut 共用）：删除选中音符与选区内容
    void handleDeleteKey();

    // 收集完整 F0 选择范围（音符派生 + 显式帧选择，排序归并）。
    // 唯一派生路径：渲染高亮、参数操作、auto-tune 都从这里取范围；
    // committed 由调用方取得一次传入，空内容只贡献显式帧选择。
    FrameSelection collectSelectedFrameRanges(const EditableContentSnapshot* committed) const;

    // 唯一纯瞬态清理入口：清理 InteractionState::resetTransient 覆盖的全部拖拽/绘制/选择瞬态
    // （含 note draft 与 note/frame drag 状态），不触 seek 与参数完成。
    void resetTransientInteraction() noexcept;

private:
    struct ParameterTargetSelection
    {
        std::vector<int> noteIndices;
        std::vector<std::pair<int, int>> frameRanges;
    };

    ParameterTargetSelection beginParameterTargetChange();
    void finishParameterTargetChange(const ParameterTargetSelection& before, bool forceSync = false);
    void beginMouseParameterTargetChange();
    void finishMouseParameterTargetChange();

    // === 各工具的 mouseDown/mouseDrag/mouseUp 分派 ===
    void handleSelectTool(const juce::MouseEvent& e, const PointerView& view, int f0Frame);
    void beginAreaSelection(const juce::MouseEvent& e, const PointerView& view);
    void handleDrawCurveTool(const juce::MouseEvent& e, const PointerView& view);
    void handleDrawNoteTool(const juce::MouseEvent& e, const PointerView& view);
    void handleDrawNoteMouseDown(const juce::MouseEvent& e, const PointerView& view);
    void handleAutoTuneTool();
    void handleLineAnchorMouseDown(const juce::MouseEvent& e, const PointerView& view);
    void updateLineAnchorPreview(const juce::MouseEvent& e);
    void clearLineAnchorPreview(const PointerView& view);
    void handleEraserTool(const juce::MouseEvent& e, const PointerView& view);
    void handleEraserUp();
    void updateEraserCursor(const juce::MouseEvent& e);

    // === OpenDyne（NotesPrimary）工具 ===
    // 唯一 pitch-drag 内部流程：OpenTune Select 与 OpenDyne Pitch 共用。
    void beginNotePitchDrag(const std::vector<Note>& notes, int anchorNoteIndex);
    void dragNotePitch(const juce::MouseEvent& e, const PointerView& view, bool allowAudition = true);
    bool endNotePitchDrag(const juce::MouseEvent& e);
    void handlePitchToolMouseDown(const juce::MouseEvent& e, const PointerView& view);
    void handlePitchToolDoubleClick(const juce::MouseEvent& e);
    void handlePitchToolMouseUp(const juce::MouseEvent& e);
    void handleVolumeEnvelopeToolMouseDown(const juce::MouseEvent& e, const PointerView& view);
    void handleVolumeEnvelopeToolDrag(const juce::MouseEvent& e);
    void handleVolumeEnvelopeToolUp(const juce::MouseEvent& e);
    void handleVolumeEnvelopeToolDoubleClick(const juce::MouseEvent& e);
    AutomationLane buildVolumeEnvelopeDragPreview(const std::vector<Note>& notes,
                                                   float deltaGainDb);
    void updateScissorsPreview(const juce::MouseEvent& e);
    void handleScissorsToolMouseDown(const juce::MouseEvent& e);
    void handleScissorsToolUp(const juce::MouseEvent& e);
    static std::vector<float> loadEffectiveF0(const EditableContentSnapshot* contentSnapshot,
                                               const F0Timeline& f0tl);

    // === EQ Tool ===
    void handleEqToolMouseDown(const juce::MouseEvent& e, const PointerView& view);
    void handleEqToolMouseDrag(const juce::MouseEvent& e);
    void handleEqToolMouseUp();

    // ⚡️ §8.4 — Time tool handlers (drag math, double-click insert,
    // Alt-snap-disable, group multi-handle drag, output spacing clamp).
    void handleTimeToolMouseMove(const juce::MouseEvent& e);
    void handleTimeToolMouseDown(const juce::MouseEvent& e, const PointerView& view);
    void handleTimeToolMouseDrag(const juce::MouseEvent& e);
    void handleTimeToolMouseUp(const juce::MouseEvent& e);
    // §8.4: double-click empty area to insert UserAdded handle.
    void handleTimeToolMouseDoubleClick(const juce::MouseEvent& e);
    // §8.4: Delete key removes selected handle (non-endpoint).
    bool handleTimeToolDeleteSelected();
    bool handleNoteArrowKey(const juce::KeyPress& key);
    bool handleNoteArrowKeyPreAccessibility(const juce::KeyPress& key);
    void moveSelectedNotesPitchByKeyboard(int direction, bool fineCents = false, bool resetToSung = false,
                                          bool semitoneIgnoringScale = false);
    void selectNoteFromKeyboard(const std::vector<Note>& notes, int index);
    void extendSelectionByKeyboard(bool moveRight);
    void resizeSelectedNoteByKeyboard(bool startEdge, int direction);
    void notifyKeyboardNote(KeyboardNoteEvent event, const std::vector<Note>& notes, int index);
    void splitSelectedNoteByKeyboard(bool atEditCursor = false);
    void mergeSelectedNoteWithNext();
    void adjustSelectedNotesModDriftByKeyboard(int direction, bool fine);
    void adjustSelectedNotesVolumeByKeyboard(int direction, bool fine);
    void resetSelectedNotesVolumeByKeyboard();
    bool applyNoteDefaultActionByKeyboard();
    void switchToolFromKeyboard(ToolId tool);
    // 唯一拖动骨架：本次事件只改变化索引，派生一份 W/N 并只规划一次；
    // 预览与松手提交消费同一份 correctionPlan。
    void applyNoteEditsToGesture(const ContentNoteValueEditRequest& request, const PointerView& view);
    // 键盘编辑：同一 begin → 派生 W/N → 一次规划 → 提交 → clear 流程。
    bool commitNoteCorrectionFromChange(std::vector<Note> afterNotes,
                                        const std::vector<int>& changedIndices,
                                        const juce::String& undoDescription);
    // Hit-test handles within ±5 px of a TimeGrid handle's output_seconds.
    // Returns 0 if no hit.
    static uint64_t hitTestTimeGridHandle(const juce::MouseEvent& e, const PointerView& view);

    void handleSelectDrag(const juce::MouseEvent& e, const PointerView& view);
    void handleDrawNoteDrag(const juce::MouseEvent& e, const PointerView& view);

    void handleSelectUp(const juce::MouseEvent& e);
    void handleDrawCurveUp(const juce::MouseEvent& e);
    void handleDrawNoteUp(const juce::MouseEvent& e);

    void showToolContextMenu();

    bool hitTestF0Curve(const juce::MouseEvent& e, const PointerView& view, int& frameIndex) const;
    void updateF0SelectionDrag(const juce::MouseEvent& e, const PointerView& view);
    void beginEmptySpaceIntent(const juce::MouseEvent& e, const PointerView& view);
    void cancelActiveMouseGesture();


    // === Note 选择辅助 ===
    struct NoteHitResult
    {
        int noteIndex = -1;
        NoteResizeEdge edge = NoteResizeEdge::None;
    };

    NoteHitResult hitTestNoteAt(const std::vector<Note>& notes, const juce::MouseEvent& e,
                                const PointerView& view) const;
    static int findNoteIndexAt(const std::vector<Note>& notes, double time, float targetPitchHz,
                               float pitchToleranceSemitones, const ViewMapper& mapper);
    std::vector<int> collectSelectedNoteIndices(const std::vector<Note>& notes);
    void deselectAllNotes();
    void selectAllNotes(const std::vector<Note>& notes);
    int findLastSelectedNoteIndex(const std::vector<Note>& notes);
    void selectNotesBetween(const std::vector<Note>& notes, int startIndex, int endIndex);
    // 收集指定时间范围内所有有效 F0 帧的连续段（committed 由调用方取得一次传入）
    static void collectF0StretchesInRange(const PointerView& view, const F0Timeline& f0tl,
                                          double startTime, double endTime, FrameSelection& out);
    static void collectF0StretchesInFrames(const EditableContentSnapshot& committed,
                                           int startFrame, int endFrameExclusive, FrameSelection& out);
    static bool findF0ContiguousStretch(const EditableContentSnapshot& contentSnapshot,
                                        int frame, int& outStart, int& outEndExclusive);

    // 键盘调整不依赖屏幕坐标。
    SourceEditRange sourceEditRange(double minDurationSeconds = 0.0) const;

    Context ctx_;
    ToolId currentTool_ = ToolId::Select;
    PitchGridMode pitchGridMode_ = PitchGridMode::KeyScale;

    // Accessibility: the edit cursor (source seconds) at the last Left/Right press.
    std::optional<double> lastArrowCursor_;
    // Scissors 自定义双击检测：记录上一次点击的时间戳和位置
    // 在 handleScissorsToolUp 中检测：800ms / 30px 内的同位置点击触发合并。
    std::chrono::steady_clock::time_point scissorsLastClickTime_{};
    juce::Point<int> scissorsLastClickPos_{};
    static constexpr int kScissorsDoubleClickMs = 800;  // 800ms 双击阈值
    static constexpr int kScissorsDoubleClickMaxDistPx = 30;  // 30像素位置容差
    // 分离线容差（像素）：鼠标在分离线 ±10px 内 → 不显示竖虚线、单击无效、双击合并。
    static constexpr int kScissorsSeparatorTolerancePx = 10;
    static constexpr float kEraserBrushRadiusPx = 18.0f;

    void armTimelineSeek(const juce::MouseEvent& e, bool commit, const ViewMapper* mapper = nullptr);
    bool timelineSeekActive_ = false;
    double timelineSeekTime_ = -1.0;

    juce::Point<int> dragStartPos_;
    // EQ 工具：mouseDown 命中的 pending 主音符 index（纯点击 mouseUp 时消费一次）。
    // 拖拽超过阈值转为框选时、setTool/cancelActiveMouseGesture 时清理。
    int pendingEqPrimaryIndex_ = -1;
    // Shift+Left/Right range: the fixed end and the moving end (note indices).
    int keyboardRangeAnchor_ = -1;
    int keyboardRangeActive_ = -1;
    int lastDrawFrame_ = -1;
    float lastDrawF0_ = 0.0f;
    AutomationLane volumeDragBaselineEnvelope_;
    std::vector<int> volumeDragSelectedIndices_;
    uint64_t volumeDragExpectedNotesRevision_ = 0;
    std::optional<ParameterTargetSelection> mouseParameterTargetBefore_;
};

} // namespace OpenTune
