#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <vector>
#include <utility>
#include <memory>
#include <optional>
#include <cstdint>
#include "Utils/Note.h"
#include "Utils/F0Timeline.h"
#include "Utils/AutomationLane.h"
#include "../../../Utils/NoteResizeEdit.h"
#include "UI/ToolIds.h"
#include "Utils/TimeGrid.h"   // vocal-time-stretch §8.3 — Time tool
#include "Utils/PitchCurve.h"
#include "../../../Content/ContentEditCommands.h"   // ContentCorrectionRangesPlan
#include "../../../Content/NoteIndex.h"              // NoteInteractionDraft::noteIndex

namespace OpenTune {

// F0 帧选择：存储选中的帧范围集合（排序、不重叠、不相邻）
struct FrameSelection
{
    std::vector<std::pair<int, int>> ranges;  // {startFrame, endFrameExclusive}，已排序归并

    bool empty() const noexcept { return ranges.empty(); }
    void clear() noexcept { ranges.clear(); }

    // 添加一个帧范围（自动合并重叠/相邻范围）
    void addRange(int startFrame, int endFrameExclusive);

    // 合并另一个 FrameSelection
    void merge(const FrameSelection& other);

private:
    // 排序 + 归并重叠/相邻范围
    void normalize();
};

struct SelectionState
{
    // 框选拖拽中间态（仅拖拽中使用，mouseUp 后清零）
    bool isSelectingArea = false;
    double selectionStartTime = 0.0;
    double selectionEndTime = 0.0;
    float selectionStartMidi = 0.0f;
    float selectionEndMidi = 0.0f;

    // F0 拖拽中间态（仅拖拽中使用，mouseUp 后清零）
    bool isSelectingF0 = false;
    int f0SelectionAnchorFrame = -1;
    int f0SelectionCurrentFrame = -1;
};

struct NoteSelectionState
{
    std::vector<int> selectedIndices;
    int anchorIndex = -1;

    void clear();
    void trimToNoteCount(int noteCount);
    bool isSelected(int noteIndex) const;
    void add(int noteIndex, int noteCount);
    void setSingle(int noteIndex, int noteCount);
    void toggle(int noteIndex, int noteCount);
    void selectAll(int noteCount);
    void selectRange(int startIndex, int endIndex, const std::vector<Note>& notes);
    void setFromIndices(std::vector<int> indices, int noteCount);
    bool empty() const noexcept { return selectedIndices.empty(); }
    bool isAllSelected(int noteCount) const noexcept;
};

struct NoteDragState
{
    std::vector<int> draggedNoteIndices;
    int anchorNoteIndex = -1;
    bool isDraggingNotes = false;
    // 最近一次 pitch 试听的目标频率；0 = 无活动试听。
    float lastAuditionTargetHz = 0.0f;

    void clear();
};

struct NoteResizeState
{
    bool isResizing = false;
    bool isDirty = false;
    int noteIndex = -1;
    NoteResizeEdge edge = NoteResizeEdge::None;
    double clampedTime = 0.0;
    uint64_t expectedNotesRevision = 0;
    
    void clear();
};

// 草稿单次 resize 事件结果：before/after 仅含被改动的目标/让位邻居（≤3 个），供局部失效。
struct NoteResizeDraftEdit
{
    bool changed = false;
    double dirtyStartTime = 0.0;
    double dirtyEndTime = 0.0;
    std::vector<Note> beforeNotes;
    std::vector<Note> afterNotes;
};

struct NoteInteractionDraft
{
    bool active = false;
    uint64_t expectedNotesRevision = 0;
    uint64_t plannedContentRevision = 0;
    // 草稿内容版本：begin/clear 与每次编辑入口调用都会推进（applyResizeEdit 有变化时；
    // applyValueEdits 只要有有效索引即推进，即使值未变化），单调不归零。
    uint64_t notesRevision = 0;
    // 手势基线唯一权威（不可变快照）：热路径复位与 W/N 前值都读 baselineSnapshot->notes。
    std::shared_ptr<const EditableContentSnapshot> baselineSnapshot;
    std::vector<Note> workingNotes;
    // workingNotes 的读索引（命中查询唯一来源）。begin 时共享快照只读索引；
    // 首次改 start/end 时懒复制一份草稿独占副本，此后由唯一编辑入口增量更新。
    std::shared_ptr<const NoteIndex> noteIndex;
    // 当前事件唯一一份规划结果：预览与提交消费同一份。
    std::optional<ContentCorrectionRangesPlan> correctionPlan;

    /** 草稿唯一建立入口：物化一次基线 workingNotes，索引共享只读快照（首次编辑懒复制）。 */
    void begin(std::shared_ptr<const EditableContentSnapshot> snapshot);

    /**
     * 唯一 resize 编辑入口：每事件只把目标与相邻音符复位到基线并应用一条边界编辑，
     * 增量更新 noteIndex（不重建整表），返回被改动音符用于局部失效。
     */
    NoteResizeDraftEdit applyResizeEdit(const std::vector<Note>& baselineNotes,
                                        int resizeIndex,
                                        NoteResizeEdge edge,
                                        double clampedTime,
                                        double minDuration);

    /**
     * 唯一音符值编辑入口（pitch/mod/drift）：indices 先复位到基线再就地应用值编辑；
     * 不改 start/end，noteIndex 不变；每次调用推进 notesRevision。
     */
    template <typename ApplyFn>
    void applyValueEdits(const std::vector<int>& indices,
                         const std::vector<Note>& baseline,
                         ApplyFn&& apply,
                         std::vector<Note>& beforeNotes,
                         std::vector<std::size_t>& changedPositions)
    {
        beforeNotes.clear();
        changedPositions.clear();
        beforeNotes.reserve(indices.size());
        for (const int index : indices) {
            if (index < 0 || index >= static_cast<int>(workingNotes.size())
                || index >= static_cast<int>(baseline.size()))
                continue;
            const auto position = static_cast<std::size_t>(index);
            beforeNotes.push_back(workingNotes[position]);
            workingNotes[position] = baseline[position];
        }
        apply(workingNotes, changedPositions);
        if (!beforeNotes.empty() || !changedPositions.empty())
            ++notesRevision;
    }

    void clear();

private:
    /** 草稿独占可变索引：首次边界编辑时从共享快照索引懒复制一次（快照必带索引）。 */
    NoteIndex& mutableNoteIndex();
    std::shared_ptr<NoteIndex> editableIndex_;
};

struct DrawingState
{
    bool isDrawingF0 = false;
    std::vector<float> handDrawBuffer;
    int handDrawStartFrame = -1;
    int handDrawEndFrameExclusive = -1;
    double dirtyStartTime = -1.0;
    double dirtyEndTime = -1.0;
    bool isDrawingNote = false;
    double drawingNoteStartTime = 0.0;
    double drawingNoteEndTime = 0.0;
    float drawingNotePitch = 0.0f;

    bool isPlacingAnchors = false;
    std::vector<LineAnchor> pendingAnchors;
    juce::Point<float> currentMousePos;
    
};

struct EraserState
{
    bool isErasing = false;
    bool hasCursor = false;
    juce::Point<float> cursorPosition;
    int startFrame = -1;
    int endFrameExclusive = -1;
    uint64_t expectedNotesRevision = 0;
    std::vector<int> noteIndices;

    void clear()
    {
        isErasing = false;
        hasCursor = false;
        cursorPosition = {};
        startFrame = -1;
        endFrameExclusive = -1;
        expectedNotesRevision = 0;
        noteIndices.clear();
    }
};

struct EmptySpaceMouseIntent
{
    bool active = false;
    ToolId tool = ToolId::Select;
    juce::Point<int> mouseDownPos;
    double mouseDownTime = 0.0;

    void clear();
};

// vocal-time-stretch §8.3 — Time tool transient interaction state.
//
// Holds drag-time data so the renderer can show a preview while the user
// is mid-drag without committing to content owner until mouseUp.
//
// Selection model:
//   - Single click → selectedHandleId is the primary selection
//   - Shift+click → add/toggle in additionalSelectedIds
// Group drag → all selected handles move by the same delta
// Endpoint handles (ClipStart / ClipEnd) are not selectable / not draggable.
struct TimeToolState
{
    // Hovered handle id under the mouse cursor (0 = none).  Updated by
    // mouseMove for cursor-shape feedback and renderer highlight.
    uint64_t hoveredHandleId = 0;

    // Primary selected handle id (0 = none).  Survives across mouse events;
    // cleared on click-empty or tool change (Escape 是视图切换，不清除选中).
    uint64_t selectedHandleId = 0;

    // Additional handle ids selected via Shift+click.
    // Group drag uses (selectedHandleId ∪ additionalSelectedIds) to compute
    // a uniform output-seconds delta that's applied to every member.
    std::vector<uint64_t> additionalSelectedIds;

    // Active drag state.
    bool   isDraggingHandle = false;
    uint64_t draggedHandleId = 0;

    // Alt modifier at drag start disables output-spacing clamp + future
    // snap-to-grid behavior.
    bool dragSnapDisabled = false;

    // Snapshot of the TimeGrid at drag start — used to recompute working
    // snapshot from drag delta (idempotent) instead of accumulating.
    std::shared_ptr<const TimeGridSnapshot> dragOriginalSnapshot;
    double dragStartOutputSeconds = 0.0;
    juce::Point<int> dragStartPixel;

    // Working snapshot during drag (preview).  Published to processor on
    // mouseUp via TimeGridEditAction.
    std::shared_ptr<const TimeGridSnapshot> dragWorkingSnapshot;

    // 拖动待定状态。handleMouseDown 命中 handle 后设为 true，
    // 但直到 mouseDrag 距离超过阈值才进入 isDraggingHandle。如果 mouseUp 时仍
    // 处于 dragPending（未越过阈值），则仅保留 selection 不提交 undo。
    bool dragPending = false;

    void clear()
    {
        hoveredHandleId = 0;
        selectedHandleId = 0;
        additionalSelectedIds.clear();
        isDraggingHandle = false;
        draggedHandleId = 0;
        dragSnapDisabled = false;
        dragOriginalSnapshot.reset();
        dragStartOutputSeconds = 0.0;
        dragStartPixel = {};
        dragWorkingSnapshot.reset();
        dragPending = false;
    }

    bool isSelected(uint64_t id) const
    {
        if (id == 0) return false;
        if (id == selectedHandleId) return true;
        for (uint64_t s : additionalSelectedIds) if (s == id) return true;
        return false;
    }
};

// 轴锁定状态：用于 pan/zoom 拖拽时防止正交轴抖动
struct AxisLockState {
    enum class Axis { None, Horizontal, Vertical };
    Axis lockedAxis = Axis::None;
    bool decided = false;

    void reset() { lockedAxis = Axis::None; decided = false; }

    // 返回应应用的轴。仍在死区内返回 None（调用方应跳过）。
    Axis resolve(int dx, int dy, int threshold) {
        if (decided) return lockedAxis;
        if (std::abs(dx) > threshold || std::abs(dy) > threshold) {
            lockedAxis = std::abs(dx) >= std::abs(dy) ? Axis::Horizontal : Axis::Vertical;
            decided = true;
            return lockedAxis;
        }
        return Axis::None;
    }
};

class InteractionState
{
public:
    SelectionState selection;
    NoteSelectionState noteSelection;
    FrameSelection frameSelection;        // F0 帧选择（独立于音符选择）
    NoteInteractionDraft noteDraft;
    NoteDragState noteDrag;

    // 修音预览的音符与曲线成对使用；无曲线的普通草稿仍可独立显示。
    bool displaysNoteDraft(uint64_t notesRevision, const PitchCurveSnapshot* curve) const noexcept
    {
        if (!noteDraft.active)
            return false;
        if (!noteDraft.correctionPlan || !noteDraft.correctionPlan->curve)
            return true;
        return noteDraft.expectedNotesRevision == notesRevision
            && curve
            && noteDraft.correctionPlan->curve->getOriginalF0Ref() == curve->getOriginalF0Ref();
    }
    NoteResizeState noteResize;
    DrawingState drawing;
    EraserState eraser;
    TimeToolState timeTool;          // ⚡️ §8.3 — Time tool

    // OpenDyne（NotesPrimary）瞬态：
    // Scissors 预览切点（content-local 绝对秒），-1 = 无预览。
    double scissorsPreviewTime = -1.0;
    // Volume Envelope Tool 拖拽预览。
    bool isVolumeDragging = false;
    float volumePreviewDeltaDb = 0.0f;  // 新增：当前拖拽的 dB 偏移值
    AutomationLane volumePreviewEnvelope;
    // Modulation / Drift Tool 拖拽预览：参数值 + 哪个工具
    bool isModDriftDragging = false;
    float modDriftPreviewValue = 0.0f;
    ToolId modDriftTool = ToolId::PitchModulation;

    bool isPanning = false;
    AxisLockState panAxisLock;
    juce::Point<int> dragStartPos;
    
    bool drawNoteToolPendingDrag = false;
    juce::Point<int> drawNoteToolMouseDownPos;
    bool handDrawPendingDrag = false;
    EmptySpaceMouseIntent emptySpaceIntent;

    // 清除全部瞬态（drag/resize/drawing/框选矩形/anchors/预览/工具状态），
    // 保留已提交的 noteSelection 与 frameSelection。
    void resetTransient() noexcept;
};

} // namespace OpenTune
