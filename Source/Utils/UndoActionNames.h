#pragma once

#include "UndoManager.h"

#include <string>

namespace OpenTune {

// 撤销动作类名单点：覆盖产品动作类，未知动作返回 "UndoAction"。
// 实现在 UndoActionNames.cpp（Standalone-only，与 PlacementActions.cpp 同属 OPENTUNE_STANDALONE_SOURCES，
// 避免 VST3 目标缺 typeinfo）。
std::string undoActionName(const UndoAction& action);

} // namespace OpenTune
