#pragma once

#include "UndoManager.h"
#include "LocalizationManager.h"
#include "../PluginProcessor.h"
#include "../Content/ContentKey.h"
#include "../Content/EditableContentSnapshot.h"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace OpenTune {

class OpenTuneAudioProcessor;

// Split undo 使用 lineage retire/revive：
// redo 状态 = 原始 retired, leading+trailing active
// undo 状态 = 原始 active, leading+trailing retired
class SplitPlacementAction : public UndoAction {
public:
    SplitPlacementAction(OpenTuneAudioProcessor& processor, const SplitOutcome& outcome);
    void undo() override;
    void redo() override;
    bool replayStructure(UndoReplayState& state, bool undo) const override;
    bool retainsRetiredPlacement(uint64_t trackIdentity, uint64_t placementId) const override;
    bool retainsRetiredContent(ContentKey key) const override;
    bool dependsOnContent(ContentKey key) const override;
    juce::String getDescription() const override { return LOC(kSplitClip); }

private:
    OpenTuneAudioProcessor& processor_;
    uint64_t trackIdentity_;
    uint64_t originalPlacementId_;
    ContentKey originalContentKey_;
    uint64_t leadingPlacementId_;
    ContentKey leadingContentKey_;
    uint64_t trailingPlacementId_;
    ContentKey trailingContentKey_;
    StandaloneArrangement::SelectionState selectionBefore_;
    StandaloneArrangement::SelectionState selectionAfter_;
};

// Merge undo 使用 lineage retire/revive：
// redo 状态 = leading+trailing retired, merged active
// undo 状态 = leading+trailing active, merged retired
class MergePlacementAction : public UndoAction {
public:
    MergePlacementAction(OpenTuneAudioProcessor& processor, const MergeOutcome& outcome);
    void undo() override;
    void redo() override;
    bool replayStructure(UndoReplayState& state, bool undo) const override;
    bool retainsRetiredPlacement(uint64_t trackIdentity, uint64_t placementId) const override;
    bool retainsRetiredContent(ContentKey key) const override;
    bool dependsOnContent(ContentKey key) const override;
    juce::String getDescription() const override { return LOC(kMergeClips); }

private:
    OpenTuneAudioProcessor& processor_;
    uint64_t trackIdentity_;
    uint64_t leadingPlacementId_;
    ContentKey leadingContentKey_;
    uint64_t trailingPlacementId_;
    ContentKey trailingContentKey_;
    uint64_t mergedPlacementId_;
    ContentKey mergedContentKey_;
    StandaloneArrangement::SelectionState selectionBefore_;
    StandaloneArrangement::SelectionState selectionAfter_;
};

// Delete undo 使用 lineage retire/revive：
// redo 状态 = placement+content retired
// undo 状态 = placement+content active
class DeletePlacementAction : public UndoAction {
public:
    DeletePlacementAction(OpenTuneAudioProcessor& processor, std::vector<DeleteOutcome> outcomes,
                          StandaloneArrangement::SelectionState selectionBefore,
                          StandaloneArrangement::SelectionState selectionAfter);
    void undo() override;
    void redo() override;
    bool replayStructure(UndoReplayState& state, bool undo) const override;
    bool retainsRetiredPlacement(uint64_t trackIdentity, uint64_t placementId) const override;
    bool retainsRetiredContent(ContentKey key) const override;
    bool dependsOnContent(ContentKey key) const override;
    juce::String getDescription() const override { return LOC_RAW("Delete Clip"); }

private:
    struct Entry {
        uint64_t trackIdentity;
        uint64_t placementId;
        ContentKey contentKey;
    };

    OpenTuneAudioProcessor& processor_;
    std::vector<Entry> entries_;
    StandaloneArrangement::SelectionState selectionBefore_;
    StandaloneArrangement::SelectionState selectionAfter_;
};

struct PlacementKey {
    int trackId = -1;
    uint64_t placementId = 0;
};

struct PlacementEditPlan {
    enum class Kind { Move, Trim, Gain, Fade };

    Kind kind = Kind::Move;
    bool trimStart = false;
    int trackBefore = 0;
    int trackAfter = 0;
    StandaloneArrangement::Placement before;
    StandaloneArrangement::Placement after;
};

// 编排产品完整命令的返回值：一次完成「数据修改 + 条目入栈 + 显轨 + 结构通知」后，GUI 与 API 只读它组织表现层。
// undoEntryId == 0 表示没有入栈的撤销条目；performPlacementCopy 的复制本身不是可撤销操作，成功时仍为 0，
// 复制的成功判定用 copies 非空。
// refusedAfterChange == true 只在 performPlacementEdit 出现：前面的 plan 已生效并入栈，第 k 个 plan 被产品拒绝；
// 此时 undoEntryId 是已生效部分的那一个条目 id。其余命令全有或全无，失败时 undoEntryId=0、
// refusedAfterChange=false。
// revealedTracks 是命令自己把写入的目标轨显示出来后新显示的轨号：显轨规则在命令内部执行一次，调用方只读它。
struct PlacementCommandResult {
    std::uint64_t undoEntryId = 0;
    juce::String description;
    std::vector<std::string> innerNames;
    bool refusedAfterChange = false;
    std::vector<int> revealedTracks;
};

enum class PlacementSplitIssue { None, OutOfRange, ContentUnavailable, TimeGridEdited, F0NotReady,
                                 InvalidSampleRate, BoundaryOutsideAudio };

struct PlacementSplitPlan {
    PlacementSplitIssue issue = PlacementSplitIssue::None;
    double timelineSeconds = 0.0;
    // 规划确定的 F0 帧边界；执行直接使用该边界，不再就近取整。
    int frameBoundary = 0;
};

enum class PlacementMergeIssue { None, SamePlacement, DifferentTracks, NotAdjacent, MetadataMismatch,
                                 DifferentSource, SampleRateMismatch, SourceBoundaryMismatch,
                                 KeyMismatch, F0NotReady, TimeGridUnsupported, AudibleWindowMismatch,
                                 PitchCurveMismatch };

struct PlacementMergePlan {
    PlacementMergeIssue issue = PlacementMergeIssue::None;
    int trackId = -1;
    uint64_t leadingPlacementId = 0;
    uint64_t trailingPlacementId = 0;
};

struct PlacementCopyRequest {
    StandaloneArrangement::Placement source;
    int targetTrackId = 0;
    double targetStartSeconds = 0.0;
    bool fullContent = false;
    bool selectCopies = false;
};

struct PlacementCopyResult {
    ContentKey contentKey;
    StandaloneArrangement::Placement placement;
};

std::optional<PlacementEditPlan> planPlacementMove(const StandaloneArrangement::Placement& placement,
                                                   int trackId, int targetTrackId, double targetStartSeconds);
std::optional<PlacementEditPlan> planPlacementTrim(const StandaloneArrangement::Placement& placement,
                                                   const EditableContentSnapshot& content,
                                                   int trackId, bool trimStart, double targetTimelineSeconds);
std::optional<PlacementEditPlan> planPlacementGain(const StandaloneArrangement::Placement& placement, int trackId,
                                                  double gainLinear);
bool canMergePlacementPitchCurves(const std::shared_ptr<const PitchCurveSnapshot>& leadingCurve,
                                  OriginalF0State leadingState,
                                  const std::shared_ptr<const PitchCurveSnapshot>& trailingCurve,
                                  OriginalF0State trailingState);
PlacementEditPlan planPlacementFade(const StandaloneArrangement::Placement& placement, int trackId,
                                    std::optional<double> fadeInSeconds,
                                    std::optional<double> fadeOutSeconds);
double placementGainFromDb(double gainDb);
double placementGainFromDrag(float startingGain, double deltaY);
PlacementSplitPlan planPlacementSplit(const StandaloneArrangement::Placement& placement,
                                      const EditableContentSnapshot& content, double timelineSeconds);
PlacementMergePlan planPlacementMerge(int leadingTrackId, const StandaloneArrangement::Placement& leading,
                                      const EditableContentSnapshot& leadingContent, int trailingTrackId,
                                      const StandaloneArrangement::Placement& trailing,
                                      const EditableContentSnapshot& trailingContent);
// 数据修改 + 通知（不入栈）：GUI 拖动中的实时预览。
bool applyPlacementEdit(OpenTuneAudioProcessor& processor, const PlacementEditPlan& plan);

class MultiMovePlacementAction : public UndoAction {
public:
    struct Entry {
        int sourceTrackId = -1;
        int targetTrackId = -1;
        uint64_t placementId = 0;
        double oldStartSeconds = 0.0;
        double newStartSeconds = 0.0;
    };

    struct StableEntry {
        uint64_t sourceTrackIdentity = 0;
        uint64_t targetTrackIdentity = 0;
        uint64_t placementId = 0;
        double oldStartSeconds = 0.0;
        double newStartSeconds = 0.0;
    };

    MultiMovePlacementAction(OpenTuneAudioProcessor& processor,
                             std::vector<Entry> entries,
                             StandaloneArrangement::SelectionState selectionBefore,
                             StandaloneArrangement::SelectionState selectionAfter);
    void undo() override;
    void redo() override;
    bool replayStructure(UndoReplayState& state, bool undo) const override;
    juce::String getDescription() const override { return LOC_RAW("Move Clip"); }

private:
    OpenTuneAudioProcessor& processor_;
    std::vector<StableEntry> entries_;
    StandaloneArrangement::SelectionState selectionBefore_;
    StandaloneArrangement::SelectionState selectionAfter_;
};

// ---- 产品完整命令：数据修改 + 条目入栈（一次）+ 显轨 + 结构通知（一次），返回值即表现层输入 --------
// 把 clip 写入隐藏轨的命令自己显示目标轨（与 ImportOperation 同一规则：可见轨数增长到最高目标轨 + 1），
// 并把新显示的轨号放进 revealedTracks；调用方不再计算轨号。
// 失败时（非法 plan / 空 outcome / 复制失败）不改数据、不入栈、不通知，返回 undoEntryId == 0。
// 只有 performPlacementEdit 可能部分生效：后面的 plan 被拒绝时为 refusedAfterChange == true。
PlacementCommandResult performPlacementEdit(OpenTuneAudioProcessor& processor,
                                            const std::vector<PlacementEditPlan>& plans);
PlacementCommandResult performPlacementSplit(OpenTuneAudioProcessor& processor, int trackId,
                                             uint64_t placementId, const PlacementSplitPlan& plan,
                                             SplitOutcome& outcome);
PlacementCommandResult performPlacementMerge(OpenTuneAudioProcessor& processor, const PlacementMergePlan& plan,
                                             MergeOutcome& outcome);
PlacementCommandResult performPlacementDelete(OpenTuneAudioProcessor& processor,
                                              const std::vector<PlacementKey>& placements,
                                              std::vector<DeleteOutcome>& outcomes);
PlacementCommandResult performPlacementMove(OpenTuneAudioProcessor& processor,
                                            const std::vector<MultiMovePlacementAction::Entry>& entries,
                                            PlacementKey primaryAfter);
PlacementCommandResult performPlacementCopy(OpenTuneAudioProcessor& processor,
                                            const std::vector<PlacementCopyRequest>& requests,
                                            std::vector<PlacementCopyResult>& copies);

// Gain undo: 恢复原始增益
class GainChangeAction : public UndoAction {
public:
    GainChangeAction(OpenTuneAudioProcessor& processor,
                     int trackId, uint64_t placementId,
                     float oldGain, float newGain);
    void undo() override;
    void redo() override;
    bool replayStructure(UndoReplayState& state, bool undo) const override;
    juce::String getDescription() const override { return LOC_RAW("Adjust Gain"); }

private:
    OpenTuneAudioProcessor& processor_;
    uint64_t trackIdentity_;
    uint64_t placementId_;
    float oldGain_;
    float newGain_;
};

// Trim undo: 恢复原始 clipInSeconds、durationSeconds 和 timelineStartSeconds
class TrimPlacementAction : public UndoAction {
public:
    TrimPlacementAction(OpenTuneAudioProcessor& processor,
                        int trackId, uint64_t placementId,
                        double oldClipInSeconds, double oldDurationSeconds,
                        double newClipInSeconds, double newDurationSeconds,
                        double oldTimelineStart, double newTimelineStart,
                        double oldFadeIn, double oldFadeOut,
                        double newFadeIn, double newFadeOut);
    void undo() override;
    void redo() override;
    bool replayStructure(UndoReplayState& state, bool undo) const override;
    juce::String getDescription() const override { return LOC_RAW("Trim Clip"); }

private:
    OpenTuneAudioProcessor& processor_;
    uint64_t trackIdentity_;
    uint64_t placementId_;
    double oldClipInSeconds_;
    double oldDurationSeconds_;
    double newClipInSeconds_;
    double newDurationSeconds_;
    double oldTimelineStart_;  // left trim also shifts timeline start
    double newTimelineStart_;
    double oldFadeIn_;
    double oldFadeOut_;
    double newFadeIn_;
    double newFadeOut_;
};

// Fade undo: 恢复原始 fadeIn/fadeOut duration
class FadeChangeAction : public UndoAction {
public:
    FadeChangeAction(OpenTuneAudioProcessor& processor,
                     int trackId, uint64_t placementId,
                     double oldFadeIn, double oldFadeOut,
                     double newFadeIn, double newFadeOut);
    void undo() override;
    void redo() override;
    bool replayStructure(UndoReplayState& state, bool undo) const override;
    juce::String getDescription() const override { return LOC_RAW("Adjust Fade"); }

private:
    OpenTuneAudioProcessor& processor_;
    uint64_t trackIdentity_;
    uint64_t placementId_;
    double oldFadeIn_;
    double oldFadeOut_;
    double newFadeIn_;
    double newFadeOut_;
};

} // namespace OpenTune
