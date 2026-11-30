#include "UndoManager.h"

#include <juce_events/juce_events.h>
#include <algorithm>

namespace OpenTune {

std::uint64_t UndoManager::addAction(std::unique_ptr<UndoAction> action)
{
    if (action == nullptr)
        return 0;
    std::vector<std::unique_ptr<UndoAction>> actions;
    actions.push_back(std::move(action));
    return addActions(std::move(actions));
}

std::uint64_t UndoManager::addAction(std::unique_ptr<UndoAction> action, UndoOrigin origin)
{
    if (action == nullptr)
        return 0;
    std::vector<std::unique_ptr<UndoAction>> actions;
    actions.push_back(std::move(action));
    return addActions(std::move(actions), origin);
}

std::uint64_t UndoManager::addActions(std::vector<std::unique_ptr<UndoAction>> actions)
{
    return addActions(std::move(actions), originTag_.value_or(UndoOrigin::Ui));
}

std::uint64_t UndoManager::addActions(std::vector<std::unique_ptr<UndoAction>> actions, UndoOrigin origin)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (isPerformingUndoRedo_ || actions.empty())
        return 0;

    std::unique_ptr<UndoAction> entry = actions.size() == 1
                                            ? std::move(actions.front())
                                            : std::make_unique<CompositeUndoAction>(std::move(actions));

    const bool discardedRedo = cursor_ < static_cast<int>(actions_.size());
    const bool discardedOldest = static_cast<int>(actions_.size()) == maxSize_;
    // Erase anything after cursor (discard redo history)
    actions_.erase(actions_.begin() + cursor_, actions_.end());

    const std::uint64_t id = nextEntryId_++;
    actions_.push_back({std::move(entry), id, origin});

    // Enforce capacity limit
    if (static_cast<int>(actions_.size()) > maxSize_) {
        actions_.erase(actions_.begin());
    } else {
        ++cursor_;
    }

    // cursor_ always points past the last action
    cursor_ = static_cast<int>(actions_.size());
    if ((discardedRedo || discardedOldest) && historyPrunedCallback_)
        historyPrunedCallback_();
    return id;
}

// ---- CompositeUndoAction --------------------------------------------------------------------------

CompositeUndoAction::CompositeUndoAction(std::vector<std::unique_ptr<UndoAction>> actions)
    : description_(actions.front()->getDescription())
    , actions_(std::move(actions))
{
}

void CompositeUndoAction::undo()
{
    for (auto it = actions_.rbegin(); it != actions_.rend(); ++it)
        (*it)->undo();
}

void CompositeUndoAction::redo()
{
    for (auto& action : actions_)
        action->redo();
}

bool CompositeUndoAction::replayStructure(UndoReplayState& state, bool undo) const
{
    UndoReplayState candidate = state;
    if (undo) {
        for (auto it = actions_.rbegin(); it != actions_.rend(); ++it)
            if (!(*it)->replayStructure(candidate, true))
                return false;
    } else {
        for (const auto& action : actions_)
            if (!action->replayStructure(candidate, false))
                return false;
    }
    state = std::move(candidate);
    return true;
}

bool CompositeUndoAction::retainsRetiredPlacement(uint64_t trackIdentity, uint64_t placementId) const
{
    return std::any_of(actions_.begin(), actions_.end(), [trackIdentity, placementId](const auto& action) {
        return action->retainsRetiredPlacement(trackIdentity, placementId);
    });
}

bool CompositeUndoAction::retainsRetiredContent(ContentKey key) const
{
    return std::any_of(actions_.begin(), actions_.end(), [key](const auto& action) {
        return action->retainsRetiredContent(key);
    });
}

bool CompositeUndoAction::dependsOnContent(ContentKey key) const
{
    return std::any_of(actions_.begin(), actions_.end(), [key](const auto& action) {
        return action->dependsOnContent(key);
    });
}

UndoAction* UndoManager::undo()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (!canUndo())
        return nullptr;

    isPerformingUndoRedo_ = true;
    auto* action = actions_[--cursor_].action.get();
    action->undo();
    isPerformingUndoRedo_ = false;
    return action;
}

UndoAction* UndoManager::redo()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (!canRedo())
        return nullptr;

    isPerformingUndoRedo_ = true;
    auto* action = actions_[cursor_++].action.get();
    action->redo();
    isPerformingUndoRedo_ = false;
    return action;
}

bool UndoManager::canUndo() const
{
    return cursor_ > 0;
}

bool UndoManager::canRedo() const
{
    return cursor_ < static_cast<int>(actions_.size());
}

void UndoManager::clearRedo()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (!isPerformingUndoRedo_ && cursor_ < static_cast<int>(actions_.size())) {
        actions_.erase(actions_.begin() + cursor_, actions_.end());
        if (historyPrunedCallback_)
            historyPrunedCallback_();
    }
}

void UndoManager::clear()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const bool hadActions = !actions_.empty();
    actions_.clear();
    cursor_ = 0;
    if (hadActions && historyPrunedCallback_)
        historyPrunedCallback_();
}

bool UndoManager::retainsRetiredPlacement(uint64_t trackIdentity, uint64_t placementId) const
{
    for (const auto& entry : actions_)
        if (entry.action->retainsRetiredPlacement(trackIdentity, placementId))
            return true;
    return false;
}

bool UndoManager::retainsRetiredContent(ContentKey key) const
{
    for (const auto& entry : actions_)
        if (entry.action->retainsRetiredContent(key))
            return true;
    return false;
}

int UndoManager::indexOf(const UndoAction* action) const
{
    for (int index = 0; index < static_cast<int>(actions_.size()); ++index)
        if (actions_[static_cast<std::size_t>(index)].action.get() == action)
            return index;
    return -1;
}

std::uint64_t UndoManager::entryIdAt(int index) const
{
    if (index < 0 || index >= static_cast<int>(actions_.size()))
        return 0;
    return actions_[static_cast<std::size_t>(index)].id;
}

std::uint64_t UndoManager::entryIdOf(const UndoAction* action) const
{
    const int index = indexOf(action);
    return index < 0 ? 0 : entryIdAt(index);
}

UndoOrigin UndoManager::entryOriginAt(int index) const
{
    if (index < 0 || index >= static_cast<int>(actions_.size()))
        return UndoOrigin::Ui;
    return actions_[static_cast<std::size_t>(index)].origin;
}

int UndoManager::settleStructure(const UndoReplayState& currentState)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    std::vector<bool> keep(actions_.size(), false);
    UndoReplayState undoState = currentState;
    int undoCount = 0;
    for (int index = cursor_ - 1; index >= 0; --index) {
        if (actions_[static_cast<std::size_t>(index)].action->replayStructure(undoState, true)) {
            keep[static_cast<std::size_t>(index)] = true;
            ++undoCount;
        }
    }

    UndoReplayState redoState = currentState;
    for (int index = cursor_; index < static_cast<int>(actions_.size()); ++index) {
        if (actions_[static_cast<std::size_t>(index)].action->replayStructure(redoState, false))
            keep[static_cast<std::size_t>(index)] = true;
    }

    const int removed = static_cast<int>(std::count(keep.begin(), keep.end(), false));
    if (removed == 0)
        return 0;

    std::vector<Entry> compacted;
    compacted.reserve(actions_.size());
    for (std::size_t index = 0; index < actions_.size(); ++index) {
        if (keep[index])
            compacted.push_back(std::move(actions_[index]));
    }
    actions_ = std::move(compacted);
    cursor_ = undoCount;
    return removed;
}

int UndoManager::pruneActionsDependingOnContents(const std::vector<ContentKey>& contents)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (contents.empty())
        return 0;
    int removed = 0;
    for (int index = 0; index < static_cast<int>(actions_.size());) {
        const auto& action = *actions_[static_cast<std::size_t>(index)].action;
        const bool dependsOnReleasedContent = std::any_of(contents.begin(), contents.end(), [&action](ContentKey key) {
            return action.dependsOnContent(key);
        });
        if (!dependsOnReleasedContent) {
            ++index;
            continue;
        }
        if (index < cursor_)
            --cursor_;
        actions_.erase(actions_.begin() + index);
        ++removed;
    }
    return removed;
}

// ---- UndoOriginScope ------------------------------------------------------------------------------

UndoOriginScope::UndoOriginScope(UndoManager& manager, UndoOrigin origin)
    : manager_(manager)
    , previous_(manager.originTag_)
{
    manager_.originTag_ = origin;
}

UndoOriginScope::~UndoOriginScope()
{
    manager_.originTag_ = previous_;
}

} // namespace OpenTune
