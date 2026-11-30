// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace OpenTune {

/**
 * The wire identity of an undo entry: u:<instanceShort>:<entryId>. The entry id is the one OpenTune's
 * UndoManager assigns to the entry when it is pushed, so the shape is the only thing this side owns.
 *
 * Threading: pure functions, any thread.
 */
std::string controlUndoId(const std::string& instanceShort, std::uint64_t entryId);

/**
 * Whether text has the shape u:<8 lowercase hex>:<positive decimal without leading zeros>. The instance
 * is not compared: this is the shape check of a client-supplied expectedUndoId, the single implementation
 * of the form controlUndoId() writes.
 */
bool controlUndoIdHasShape(const std::string& text);

/**
 * The entry id an undoId names, when the text is an undoId of this instance: the instance prefix of the
 * instance and a positive decimal entry id without leading zeros. nullopt for another instance and for any
 * other text.
 */
std::optional<std::uint64_t> controlParseUndoId(const std::string& text, const std::string& instanceShort);

} // namespace OpenTune
