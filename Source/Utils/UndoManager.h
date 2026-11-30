/**
 * 撤销/重做管理器（UndoManager）
 *
 * 基于 Cursor 的线性 Undo 栈，上限 500 层。
 * 每个 UndoAction 负责自身的 undo()/redo() 语义。
 * 每条记录带一个单调 id（addAction()/addActions() 返回），随条目存续，是撤销条目的唯一身份。
 * addAction()/addActions() 会丢弃 Cursor 之后的 redo 历史。
 *
 * 使用方式：Processor 持有唯一实例，双 Editor 共享。
 * 线程安全：仅在 message thread 调用。
 */
#pragma once

#include "../Content/ContentKey.h"
#include <juce_core/juce_core.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace OpenTune {

// 条目来源：产品界面（默认）还是控制 API。随条目存续，搬移条目时不变。
enum class UndoOrigin { Ui, Control };

struct UndoReplayState {
    struct Placement {
        uint64_t ownerTrackIdentity = 0;
        bool active = false;
    };

    std::unordered_set<uint64_t> trackIdentities;
    std::unordered_map<uint64_t, Placement> placements;
};

// 撤销操作基类：子类实现 undo()/redo() 对称操作
class UndoAction {
public:
    virtual ~UndoAction() = default;
    virtual void undo() = 0;
    virtual void redo() = 0;
    virtual juce::String getDescription() const = 0;
    // False leaves state unchanged. Composite actions must simulate on a candidate copy.
    virtual bool replayStructure(UndoReplayState& state, bool undo) const
    {
        juce::ignoreUnused(state, undo);
        return true;
    }
    virtual bool retainsRetiredPlacement(uint64_t trackIdentity, uint64_t placementId) const
    {
        juce::ignoreUnused(trackIdentity, placementId);
        return false;
    }
    virtual bool retainsRetiredContent(ContentKey key) const
    {
        juce::ignoreUnused(key);
        return false;
    }
    virtual bool dependsOnContent(ContentKey key) const
    {
        juce::ignoreUnused(key);
        return false;
    }
};

// 合成动作：把多个内层动作作为同一个撤销条目执行。
// undo() 逆序、redo() 正序；结构重放先在候选副本上依次应用，任一步失败即整体失败且不改 state。
class CompositeUndoAction final : public UndoAction {
public:
    // 描述默认取第一个内层动作的描述。actions 非空（addActions() 只在 N>1 时构造）。
    explicit CompositeUndoAction(std::vector<std::unique_ptr<UndoAction>> actions);
    void undo() override;
    void redo() override;
    bool replayStructure(UndoReplayState& state, bool undo) const override;
    bool retainsRetiredPlacement(uint64_t trackIdentity, uint64_t placementId) const override;
    bool retainsRetiredContent(ContentKey key) const override;
    bool dependsOnContent(ContentKey key) const override;
    juce::String getDescription() const override { return description_; }

private:
    juce::String description_;
    std::vector<std::unique_ptr<UndoAction>> actions_;
};

class UndoManager {
public:
    // 条目身份：每条记录在入栈时取得一个单调递增的 id（从 1 起，clear() 不重置），随条目存续。
    struct Entry {
        std::unique_ptr<UndoAction> action;
        std::uint64_t id = 0;
        UndoOrigin origin = UndoOrigin::Ui;
    };

    // Returns the id of the pushed entry; 0 when the action is refused (undo/redo running, or action is null).
    // 不传 origin 时取执行期标记（UndoOriginScope），没有标记则为 Ui；显式传参优先。
    std::uint64_t addAction(std::unique_ptr<UndoAction> action);
    std::uint64_t addAction(std::unique_ptr<UndoAction> action, UndoOrigin origin);
    // 把 0..N 个动作作为一个撤销条目入栈，返回条目 id。
    // 空输入返回 0 且不改历史；N==1 时直接存该动作，N>1 时用一个 CompositeUndoAction 包裹。
    std::uint64_t addActions(std::vector<std::unique_ptr<UndoAction>> actions);
    std::uint64_t addActions(std::vector<std::unique_ptr<UndoAction>> actions, UndoOrigin origin);
    UndoAction* undo();   // Returns the undone action, or nullptr
    UndoAction* redo();   // Returns the redone action, or nullptr
    bool canUndo() const;
    bool canRedo() const;
    void clear();
    void setHistoryPrunedCallback(std::function<void()> callback)
    {
        historyPrunedCallback_ = std::move(callback);
    }
    bool retainsRetiredPlacement(uint64_t trackIdentity, uint64_t placementId) const;
    bool retainsRetiredContent(ContentKey key) const;
    int settleStructure(const UndoReplayState& currentState);
    int pruneActionsDependingOnContents(const std::vector<ContentKey>& contents);
    // Product commands inspect the settled history before applying an undo or redo.
    UndoAction* peekUndo() const { return canUndo() ? actions_[static_cast<std::size_t>(cursor_ - 1)].action.get() : nullptr; }
    UndoAction* peekRedo() const { return canRedo() ? actions_[static_cast<std::size_t>(cursor_)].action.get() : nullptr; }
    int indexOf(const UndoAction* action) const;
    // The id of the entry at index (0 is the oldest), or 0 beyond the history.
    std::uint64_t entryIdAt(int index) const;
    // The origin of the entry at index (0 is the oldest); Ui beyond the history.
    UndoOrigin entryOriginAt(int index) const;
    // The id of the entry that holds action, or 0 when the action is not in the history.
    std::uint64_t entryIdOf(const UndoAction* action) const;
    int size() const { return static_cast<int>(actions_.size()); }
    int cursor() const { return cursor_; }
    void clearRedo();

private:
    friend class UndoOriginScope;

    std::vector<Entry> actions_;
    int cursor_{0};  // 指向下一个可 redo 的位置（即当前栈顶 + 1）
    static constexpr int maxSize_{500};  // 最大历史层数
    bool isPerformingUndoRedo_{false};  // 防止 undo/redo 执行期间递归 addAction
    std::uint64_t nextEntryId_{1};  // addAction 分配的下一个条目 id
    // 执行期来源标记：addAction()/addActions() 未显式传 origin 时的默认值，由 UndoOriginScope 设置。
    std::optional<UndoOrigin> originTag_;
    std::function<void()> historyPrunedCallback_;
};

// 执行期来源标记（RAII，message thread）：作用域内未显式给 origin 的入栈条目取 origin，
// 离开作用域恢复进入前的标记（可嵌套）。
class UndoOriginScope {
public:
    UndoOriginScope(UndoManager& manager, UndoOrigin origin);
    ~UndoOriginScope();
    UndoOriginScope(const UndoOriginScope&) = delete;
    UndoOriginScope& operator=(const UndoOriginScope&) = delete;

private:
    UndoManager& manager_;
    std::optional<UndoOrigin> previous_;
};

} // namespace OpenTune
