#include "Standalone/UI/PianoRoll/PianoRollToolHandler.h"
#include "Utils/F0Timeline.h"
#include "Utils/PitchCurve.h"
#include "Utils/TimeGrid.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <cmath>
#include <iostream>
#include <memory>
#include <utility>
#include <vector>

#include "TestAssert.h"

namespace {

using namespace OpenTune;

constexpr int kContentStartX = 60;
constexpr int kRulerHeight = 30;

bool nearDouble(double actual, double expected, double tolerance = 1.0e-9)
{
    return OpenTune::TestSupport::nearlyEqual(actual, expected, tolerance);
}

// 直接驱动 PianoRollToolHandler 的 Context：真实 InteractionState / ViewMapper，
// 只把内容快照、编辑提交和通知换成记录器。
struct InteractionHarness
{
    InteractionState state;
    std::vector<Note> notes;
    std::vector<float> originalF0{ 100.0f, 100.0f, 0.0f, 0.0f, 200.0f, 200.0f };
    std::shared_ptr<const PitchCurveSnapshot> pitchCurve;
    std::shared_ptr<const EditableContentSnapshot> contentSnapshot;
    std::shared_ptr<const TimeGridSnapshot> timeGrid;

    std::vector<std::pair<double, bool>> playheadChanges;
    int pitchCurveEditedCount = 0;
    int invalidateCount = 0;
    int cursorSetCount = 0;
    juce::MouseCursor lastCursor;
    int editManualCorrectionCount = 0;
    std::vector<ManualCorrectionOp> lastOps;
    ManualCorrectionEditStatus editStatus = ManualCorrectionEditStatus::Applied;

    InteractionHarness()
    {
        pitchCurve = std::make_shared<const PitchCurveSnapshot>(
            originalF0,
            std::vector<float>(originalF0.size(), 1.0f),
            std::vector<PitchCorrectionSegment>{},
            160,
            16000.0);
        // 3 秒 identity 网格：测试要把 x 映射到不同帧。bootstrapIdentity 只有
        // 0.001 秒，会把所有像素夹到同一个源时间。
        timeGrid = TimeGridSnapshot::makeIdentity(3.0);
        auto snapshot = std::make_shared<EditableContentSnapshot>();
        snapshot->notes = notes;
        snapshot->pitchCurve = pitchCurve;
        snapshot->timeGrid = timeGrid;
        contentSnapshot = snapshot;
    }

    PianoRollToolHandler::Context makeContext()
    {
        PianoRollToolHandler::Context ctx;
        ctx.getState = [this]() -> InteractionState& { return state; };
        ctx.getViewMapper = []() {
            ViewMapper mapper;
            mapper.visibleStartSeconds = 0.0;
            mapper.pixelsPerSecond = 100.0;
            mapper.contentStartX = kContentStartX;
            mapper.contentWidth = 600;
            mapper.contentHeight = 600;
            mapper.pixelsPerSemitone = 10.0f;
            mapper.verticalScrollOffset = 0.0f;
            mapper.maxMidi = 127.0f;
            return mapper;
        };
        ctx.contentOriginY = kRulerHeight;
        ctx.getCommittedNotes = [this]() -> const std::vector<Note>& { return notes; };
        ctx.getDisplayNotes = [this]() -> const std::vector<Note>& { return notes; };
        ctx.clearNoteDraft = []() {};
        ctx.parameterTargetWillChange = []() {};
        ctx.getEditableContentSnapshot = [this]() { return contentSnapshot; };
        ctx.getPianoKeyWidth = []() { return kContentStartX; };
        ctx.getContentProjection = []() {
            return ContentTimelineProjection{ 0.0, 3.0, 0.0, 3.0 };
        };
        ctx.getLineAnchorPreviewBounds = [this](const PianoRollToolHandler::PointerView& view) {
            const auto& drawing = state.drawing;
            if (!view.timeMap || drawing.pendingAnchors.empty())
                return juce::Rectangle<int>{};
            const int anchor = view.sourceToX(drawing.pendingAnchors.back().time);
            const int cursor = juce::roundToInt(drawing.currentMousePos.x);
            return juce::Rectangle<int>(std::min(anchor, cursor), kRulerHeight,
                                        std::abs(anchor - cursor) + 1, view.mapper.contentHeight);
        };
        ctx.getRetuneSpeed = []() { return 0.73f; };
        ctx.getVibratoDepth = []() { return 0.2f; };
        ctx.getVibratoRate = []() { return 5.5f; };
        ctx.getAudioEditingScheme = []() {
            return AudioEditingScheme::Scheme::CorrectedF0Primary;
        };
        ctx.invalidateInteractionPreview = [this](const juce::Rectangle<int>&) { ++invalidateCount; };
        ctx.setMouseCursor = [this](const juce::MouseCursor& cursor) {
            lastCursor = cursor;
            ++cursorSetCount;
        };
        ctx.grabKeyboardFocus = []() {};
        ctx.notifyPlayheadChange = [this](double time, bool commit) {
            playheadChanges.emplace_back(time, commit);
        };
        ctx.notifyPitchCurveEdited = [this](int, int) { ++pitchCurveEditedCount; };
        ctx.editManualCorrection = [this](std::vector<ManualCorrectionOp> ops,
                                          int, int, juce::String) {
            ++editManualCorrectionCount;
            lastOps = std::move(ops);
            return ManualCorrectionEditResult{ editStatus, {} };
        };
        ctx.getPitchCurve = [this]() { return pitchCurve; };
        ctx.getF0Timeline = [this]() { return F0Timeline::forCurve(*pitchCurve); };
        ctx.getActiveContentTimeGrid = [this]() { return timeGrid; };
        return ctx;
    }
};

juce::MouseEvent makeMouseEvent(juce::Component& component, int x, int y, int numberOfClicks = 1)
{
    const auto source = juce::Desktop::getInstance().getMainMouseSource();
    const juce::Point<float> position(static_cast<float>(x), static_cast<float>(y));
    const juce::Time now = juce::Time::getCurrentTime();
    return juce::MouseEvent(source, position, juce::ModifierKeys::leftButtonModifier, 1.0f,
                            0.0f, 0.0f, 0.0f, 0.0f, &component, &component, now, position, now,
                            numberOfClicks, false);
}

bool checkPointerHits(juce::Component& component)
{
    InteractionHarness harness;
    auto ctx = harness.makeContext();
    const auto mapper = ctx.getViewMapper();
    const auto projection = ctx.getContentProjection();
    int views = 0, projections = 0, snapshots = 0, gridReads = 0;
    ctx.getViewMapper = [&] { ++views; return mapper; };
    ctx.getContentProjection = [&] { ++projections; return projection; };
    ctx.getEditableContentSnapshot = [&] { ++snapshots; return harness.contentSnapshot; };
    ctx.getActiveContentTimeGrid = [&] { ++gridReads; return harness.timeGrid; };
    const auto revision = harness.contentSnapshot->notesRevision;
    ctx.getNotesRevision = [revision] { return revision; };
    const auto oneReadPerEvent = [&](int events) {
        return views == events && projections == events && snapshots == events && gridReads == 0;
    };

    // 同一音高、乱序且重叠。展示列表先命中窄音符，实际选择应按已提交列表
    // 的首个命中处理；反向音符的屏幕左端对应源时间右边缘。
    Note note;
    note.pitch = mapper.yToFreq(200.0f);
    note.startTime = 1.0;
    note.endTime = 1.5;
    harness.notes.assign(64, note);
    note.startTime = 0.75;
    note.endTime = 0.25;
    harness.notes.push_back(note);
    note.startTime = 0.0;
    note.endTime = 0.5;
    harness.notes.push_back(note);
    note.startTime = 0.25;
    note.endTime = 0.38;
    std::vector<Note> display{note};
    ctx.getDisplayNotes = [&]() -> const std::vector<Note>& { return display; };
    PianoRollToolHandler handler(std::move(ctx));
    const auto atEdge = makeMouseEvent(component, 85, kRulerHeight + 200);
    handler.mouseMove(atEdge);
    if (!oneReadPerEvent(1) || harness.lastCursor != juce::MouseCursor::UpDownLeftRightResizeCursor)
        return false;
    // 组件先判定 Ctrl 是否开始平移，再将同一份视图交给工具。
    const auto hitView = handler.pointerView();
    handler.mouseDown(atEdge, &hitView);
    const auto& resize = harness.state.noteResize;
    if (!oneReadPerEvent(2) || !resize.isResizing || resize.noteIndex != 64 || resize.edge != NoteResizeEdge::Right)
        return false;

    // 新事件要读取新网格。缺网格时 sourceToX 保持 timeToX(0) 的旧语义。
    harness.contentSnapshot.reset();
    handler.mouseMove(makeMouseEvent(component, kContentStartX, kRulerHeight + 200));
    return oneReadPerEvent(3) && harness.lastCursor == juce::MouseCursor::UpDownLeftRightResizeCursor;
}

bool checkPreviewViews(juce::Component& component)
{
    InteractionHarness harness;
    auto ctx = harness.makeContext();
    const auto mapper = ctx.getViewMapper();
    auto projection = ctx.getContentProjection();
    int views = 0, projections = 0, snapshots = 0, gridReads = 0;
    ctx.getViewMapper = [&] { ++views; return mapper; };
    ctx.getContentProjection = [&] { ++projections; return projection; };
    ctx.getEditableContentSnapshot = [&] { ++snapshots; return harness.contentSnapshot; };
    ctx.getActiveContentTimeGrid = [&] { ++gridReads; return harness.timeGrid; };
    const auto oneReadPerEvent = [&](int events) {
        return views == events && projections == events && snapshots == events && gridReads == 0;
    };

    juce::Rectangle<int> dirty;
    ctx.invalidateInteractionPreview = [&](const juce::Rectangle<int>& rect) { dirty = rect; };
    ctx.getHandDrawPreviewBounds = [&](const PianoRollToolHandler::PointerView& view) {
        const auto& drawing = harness.state.drawing;
        if (!drawing.isDrawingF0 || !view.timeMap)
            return juce::Rectangle<int>{};
        const int left = view.sourceToX(drawing.dirtyStartTime);
        const int right = view.sourceToX(drawing.dirtyEndTime);
        return juce::Rectangle<int>(left, kRulerHeight, right - left + 1, view.mapper.contentHeight);
    };
    bool snapped = false;
    ctx.applyAutoSnap = [&](const EditableContentSnapshot& snapshot, const std::vector<std::size_t>& targets,
                            const ScaleSnapConfig&, const juce::String&) {
        snapped = &snapshot == harness.contentSnapshot.get() && targets == std::vector<std::size_t>{0};
        return snapped;
    };
    ctx.getAudioEditingScheme = [] { return AudioEditingScheme::Scheme::NotesPrimary; };
    PianoRollToolHandler handler(std::move(ctx));
    auto& note = harness.notes.emplace_back();
    note.pitch = mapper.yToFreq(200.0f);
    note.startTime = 0.0;
    note.endTime = 0.5;
    handler.setTool(ToolId::Pitch);
    handler.mouseDoubleClick(makeMouseEvent(component, 85, kRulerHeight + 200, 2));
    if (!snapped || !oneReadPerEvent(1)) return false;

    handler.setTool(ToolId::LineAnchor);
    handler.mouseDown(makeMouseEvent(component, 64, 200));
    if (!oneReadPerEvent(2) || dirty.getX() != 64) return false;
    handler.mouseMove(makeMouseEvent(component, 80, 200));
    if (!oneReadPerEvent(3) || dirty.getRight() != 81) return false;
    handler.mouseDrag(makeMouseEvent(component, 61, 200));
    if (!oneReadPerEvent(4) || dirty.getX() != 61 || dirty.getRight() != 81) return false;
    handler.mouseDown(makeMouseEvent(component, 61, 200, 2));
    if (!oneReadPerEvent(5) || dirty.getX() != 61 || dirty.getRight() != 65
        || harness.state.drawing.isPlacingAnchors) return false;

    // 首次拖拽补采按下点。释放时投影失效，仍应提交此前已录的笔迹。
    handler.setTool(ToolId::HandDraw);
    handler.mouseDown(makeMouseEvent(component, 60, 200));
    if (!oneReadPerEvent(6)) return false;
    handler.mouseDrag(makeMouseEvent(component, 65, 180));
    if (!oneReadPerEvent(7) || !harness.state.drawing.isDrawingF0 || dirty.getX() != 60
        || dirty.getRight() != 66) return false;
    projection = {};
    handler.mouseUp(makeMouseEvent(component, 65, 160));
    return oneReadPerEvent(8) && !harness.state.drawing.isDrawingF0
        && harness.editManualCorrectionCount == 1 && !harness.lastOps.empty()
        && harness.lastOps.front().startFrame == 0 && harness.lastOps.back().endFrameExclusive == 6;
}

bool checkNoteDragPreview(juce::Component& component)
{
    if (!checkPointerHits(component)) {
        std::cerr << "pointer hit semantics or per-event snapshot reads changed\n";
        return false;
    }
    if (!checkPreviewViews(component)) {
        std::cerr << "preview bounds, snap or hand-draw event reads changed\n";
        return false;
    }
    InteractionHarness harness;
    auto ctx = harness.makeContext();
    ctx.getAudioEditingScheme = [] { return AudioEditingScheme::Scheme::NotesPrimary; };
    auto& state = harness.state;
    auto& draft = state.noteDraft;
    auto& note = harness.notes.emplace_back();
    note.startTime = 0.0;
    note.endTime = 0.5;
    note.pitch = ctx.getViewMapper().yToFreq(200.0f);
    uint64_t revision = 17;
    ctx.getNotesRevision = [&] { return revision; };
    ctx.getNoteDraft = [&]() -> NoteInteractionDraft& { return draft; };
    ctx.getDisplayNotes = [&]() -> const std::vector<Note>& {
        return state.displaysNoteDraft(revision, harness.pitchCurve.get()) ? draft.workingNotes : harness.notes;
    };
    ctx.beginNoteDraft = [&] { draft = {true, revision, harness.notes, harness.notes}; };
    ctx.clearNoteDraft = [&] { draft.clear(); };
    ctx.setUndoDescription = [](juce::String) {};
    ctx.planNoteValueEdit = [](const auto& notes, const ContentNoteValueEditRequest& request) {
        ContentNoteValueEditPlan plan;
        plan.notes = notes;
        for (const auto& edit : request.edits)
            plan.notes[edit.position].pitchOffset = static_cast<float>(edit.pitchOffset);
        return plan;
    };
    int snapshotReads = 0, invalidations = 0;
    ctx.getEditableContentSnapshot = [&] { ++snapshotReads; return harness.contentSnapshot; };
    ctx.invalidateLiveNotes = [&](const auto&, const auto&, const EditableContentSnapshot* snapshot) {
        if (snapshot == harness.contentSnapshot.get()) ++invalidations;
    };
    std::shared_ptr<const PitchCurveSnapshot> planned;
    ctx.planNoteCorrection = [&](const EditableContentSnapshot& snapshot, const auto& notes,
                                 const auto& ranges, const auto& seconds) {
        auto plan = ContentEditCommands::planNoteCorrectionInRanges(
            snapshot, notes, ranges, seconds, 1.0f, {});
        planned = plan && &snapshot == harness.contentSnapshot.get() ? plan->curve : nullptr;
        return plan;
    };
    int commits = 0;
    uint64_t submittedRevision = 0;
    ctx.commitNoteCorrectionDraft = [&](uint64_t expected, const auto&, const auto&) {
        ++commits;
        if (!state.noteDrag.previewCurve)
            submittedRevision = expected;
        return expected == revision;
    };
    PianoRollToolHandler handler(std::move(ctx));
    handler.setTool(ToolId::Select);
    handler.setPitchGridMode(PitchGridMode::NoSnap);
    const auto down = makeMouseEvent(component, 85, kRulerHeight + 200);
    const auto moved = makeMouseEvent(component, 85, kRulerHeight + 180);
    handler.mouseDown(down);
    handler.mouseDrag(moved);
    if (!planned || state.noteDrag.previewCurve != planned || !draft.active
        || snapshotReads != 2 || invalidations != 1)
        return false;
    handler.mouseDrag(down);
    if (state.noteDrag.previewCurve) return false;
    handler.mouseDrag(moved);
    handler.setTool(ToolId::LineAnchor);
    if (state.noteDrag.previewCurve || draft.active || commits != 0) return false;

    handler.setTool(ToolId::Select);
    handler.mouseDown(down);
    handler.mouseDrag(moved);
    ++revision;
    handler.mouseUp(moved);
    return commits == 1 && submittedRevision == 17 && !state.noteDrag.previewCurve && !draft.active
        && snapshotReads == 7 && invalidations == 6;
}

bool checkSeekBelowRuler(juce::Component& component)
{
    InteractionHarness harness;
    PianoRollToolHandler handler(harness.makeContext());
    handler.setTool(ToolId::LineAnchor);
    const juce::Point<float> mousePosBefore = harness.state.drawing.currentMousePos;

    handler.mouseDown(makeMouseEvent(component, 200, 45));
    if (harness.playheadChanges.size() != 1
        || harness.playheadChanges[0].second
        || !nearDouble(harness.playheadChanges[0].first, 1.4)) {
        std::cerr << "extended seek band mouseDown must preview the playhead once at x->time\n";
        return false;
    }
    if (harness.state.drawing.isPlacingAnchors
        || !harness.state.drawing.pendingAnchors.empty()) {
        std::cerr << "extended seek band mouseDown must not place an anchor\n";
        return false;
    }
    if (harness.state.drawing.currentMousePos != mousePosBefore) {
        std::cerr << "seek mouseDown must not move the anchor preview cursor\n";
        return false;
    }

    handler.mouseUp(makeMouseEvent(component, 200, 45));
    if (harness.playheadChanges.size() != 2
        || !harness.playheadChanges[1].second
        || !nearDouble(harness.playheadChanges[1].first, 1.4)) {
        std::cerr << "extended seek band mouseUp must commit the playhead once\n";
        return false;
    }

    // 带内的锚点工具 hover 是普通光标，不是编辑十字。
    handler.mouseMove(makeMouseEvent(component, 200, 45));
    if (harness.lastCursor != juce::MouseCursor::NormalCursor
        || harness.cursorSetCount != 1) {
        std::cerr << "line-anchor hover inside the seek band must use NormalCursor\n";
        return false;
    }
    return true;
}

bool checkSeekInsideRuler(juce::Component& component)
{
    InteractionHarness harness;
    PianoRollToolHandler handler(harness.makeContext());
    handler.setTool(ToolId::LineAnchor);

    handler.mouseDown(makeMouseEvent(component, 200, 10));
    handler.mouseUp(makeMouseEvent(component, 200, 10));
    if (harness.playheadChanges.size() != 2
        || harness.playheadChanges[0].second
        || !harness.playheadChanges[1].second
        || !nearDouble(harness.playheadChanges[0].first, 1.4)
        || !nearDouble(harness.playheadChanges[1].first, 1.4)) {
        std::cerr << "ruler click must preview then commit the playhead\n";
        return false;
    }
    return !harness.state.drawing.isPlacingAnchors
        && harness.state.drawing.pendingAnchors.empty();
}

bool checkVoicedFramePlacesFirstAnchor(juce::Component& component)
{
    InteractionHarness harness;
    PianoRollToolHandler handler(harness.makeContext());
    handler.setTool(ToolId::LineAnchor);

    // y=50 恰好超出 ruler + 20px 的 seek 带 1px；x=64 -> 0.04s，落在 voiced 帧 4（200Hz）。
    handler.mouseDown(makeMouseEvent(component, 64, 50));
    if (!harness.state.drawing.isPlacingAnchors
        || harness.state.drawing.pendingAnchors.size() != 1) {
        std::cerr << "click just below the seek band must start the anchor chain\n";
        return false;
    }
    if (harness.editManualCorrectionCount != 0) {
        std::cerr << "first anchor must not submit a correction\n";
        return false;
    }
    if (harness.invalidateCount < 1) {
        std::cerr << "first anchor must invalidate the preview\n";
        return false;
    }

    handler.mouseMove(makeMouseEvent(component, 64, 50));
    if (harness.lastCursor != juce::MouseCursor::CrosshairCursor) {
        std::cerr << "line-anchor hover outside the seek band must use CrosshairCursor\n";
        return false;
    }
    return harness.state.drawing.pendingAnchors.size() == 1;
}

bool checkUvFramePlacesFirstAnchor(juce::Component& component)
{
    InteractionHarness harness;
    PianoRollToolHandler handler(harness.makeContext());
    handler.setTool(ToolId::LineAnchor);

    // x=62 -> t=0.02s -> 帧 2，originalF0 中该帧是 UV。
    handler.mouseDown(makeMouseEvent(component, 62, 200));
    if (!harness.state.drawing.isPlacingAnchors
        || harness.state.drawing.pendingAnchors.size() != 1) {
        std::cerr << "UV frame click must still start the anchor chain\n";
        return false;
    }
    if (harness.editManualCorrectionCount != 0) {
        std::cerr << "UV frame first anchor must not submit a correction\n";
        return false;
    }
    return harness.invalidateCount >= 1;
}

bool checkUvToVoicedSpanCommitsOnlyVoicedFrames(juce::Component& component)
{
    InteractionHarness harness;
    PianoRollToolHandler handler(harness.makeContext());
    handler.setTool(ToolId::LineAnchor);

    handler.mouseDown(makeMouseEvent(component, 62, 200));   // 帧 2（UV）
    // x=66 -> 0.06s 是六帧曲线的尾端帧 6 边界；区间 [2,6) 只提交 voiced 帧 4..5。
    handler.mouseDown(makeMouseEvent(component, 66, 200));

    if (harness.editManualCorrectionCount != 1) {
        std::cerr << "UV-to-voiced span must submit the voiced sub-span once\n";
        return false;
    }
    if (harness.lastOps.size() != 1
        || harness.lastOps[0].startFrame != 4
        || harness.lastOps[0].endFrameExclusive != 6
        || harness.lastOps[0].f0Data.size() != 2) {
        std::cerr << "submitted op must cover exactly the voiced frames 4..5\n";
        return false;
    }
    if (harness.lastOps[0].source != PitchCorrectionSegment::Source::LineAnchor
        || harness.lastOps[0].parameterSnapshot.retuneSpeed != 0.73f
        || harness.lastOps[0].parameterSnapshot.vibratoDepth != 0.2f
        || harness.lastOps[0].parameterSnapshot.vibratoRate != 5.5f) {
        std::cerr << "submitted op must carry the anchor source and editor parameters\n";
        return false;
    }
    if (harness.pitchCurveEditedCount != 1) {
        std::cerr << "applied anchor correction must notify the pitch curve once\n";
        return false;
    }
    return harness.state.drawing.pendingAnchors.size() == 2;
}

bool checkAllUvSpanOnlyAdvancesChain(juce::Component& component)
{
    InteractionHarness harness;
    PianoRollToolHandler handler(harness.makeContext());
    handler.setTool(ToolId::LineAnchor);

    handler.mouseDown(makeMouseEvent(component, 62, 200));   // 帧 2（UV）
    handler.mouseDown(makeMouseEvent(component, 63, 200));   // 帧 3（UV），区间 [2,3)

    if (harness.editManualCorrectionCount != 0) {
        std::cerr << "all-UV span must not submit a correction\n";
        return false;
    }
    return harness.state.drawing.pendingAnchors.size() == 2;
}

bool checkDoubleClickInBandKeepsChain(juce::Component& component)
{
    InteractionHarness harness;
    PianoRollToolHandler handler(harness.makeContext());
    handler.setTool(ToolId::LineAnchor);

    handler.mouseDown(makeMouseEvent(component, 62, 200));   // 起链
    if (harness.state.drawing.pendingAnchors.size() != 1) {
        std::cerr << "fixture must start with one pending anchor\n";
        return false;
    }

    handler.mouseDown(makeMouseEvent(component, 200, 45, 2));
    if (harness.playheadChanges.size() != 1 || harness.playheadChanges[0].second) {
        std::cerr << "double click inside the seek band must seek only\n";
        return false;
    }
    return harness.state.drawing.isPlacingAnchors
        && harness.state.drawing.pendingAnchors.size() == 1;
}

bool checkFailedCommitDoesNotAdvanceChain(juce::Component& component)
{
    InteractionHarness harness;
    PianoRollToolHandler handler(harness.makeContext());
    handler.setTool(ToolId::LineAnchor);

    handler.mouseDown(makeMouseEvent(component, 62, 200));   // 帧 2（UV）起锚
    harness.editStatus = ManualCorrectionEditStatus::Failed;
    const int invalidateBefore = harness.invalidateCount;

    handler.mouseDown(makeMouseEvent(component, 66, 200));   // 段提交失败

    if (harness.editManualCorrectionCount != 1
        || harness.pitchCurveEditedCount != 0
        || harness.state.drawing.pendingAnchors.size() != 1) {
        std::cerr << "failed anchor commit must not advance the chain or notify the curve\n";
        return false;
    }
    if (harness.invalidateCount != invalidateBefore) {
        std::cerr << "failed anchor commit must not refresh the preview\n";
        return false;
    }
    return harness.state.drawing.isPlacingAnchors;
}

} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    juce::Component component;

    struct TestCase
    {
        const char* name;
        bool (*run)(juce::Component&);
        const char* failure;
    };
    const TestCase cases[] = {
        { "note drag preview", checkNoteDragPreview,
          "note drag must discard stale curves and submit the original draft revision" },
        { "seek below ruler", checkSeekBelowRuler,
          "line-anchor seek below ruler check failed" },
        { "seek inside ruler", checkSeekInsideRuler,
          "line-anchor seek inside ruler check failed" },
        { "voiced first anchor", checkVoicedFramePlacesFirstAnchor,
          "line-anchor voiced first anchor check failed" },
        { "UV first anchor", checkUvFramePlacesFirstAnchor,
          "line-anchor UV first anchor check failed" },
        { "UV to voiced span", checkUvToVoicedSpanCommitsOnlyVoicedFrames,
          "line-anchor UV to voiced span check failed" },
        { "all-UV span", checkAllUvSpanOnlyAdvancesChain,
          "line-anchor all-UV span check failed" },
        { "double click in band", checkDoubleClickInBandKeepsChain,
          "line-anchor double click in seek band check failed" },
        { "failed commit", checkFailedCommitDoesNotAdvanceChain,
          "line-anchor failed commit check failed" },
    };

    for (const auto& testCase : cases) {
        if (!testCase.run(component)) {
            std::cerr << testCase.failure << "\n";
            return 1;
        }
    }

    std::cout << "PianoRoll line-anchor interaction tests passed\n";
    return 0;
}
