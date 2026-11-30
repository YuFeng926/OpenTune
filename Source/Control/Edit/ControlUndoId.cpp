// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ControlUndoId.h"

#include <limits>

namespace OpenTune {

std::string controlUndoId(const std::string& instanceShort, std::uint64_t entryId)
{
    return "u:" + instanceShort + ":" + std::to_string(entryId);
}

std::optional<std::uint64_t> controlParseUndoId(const std::string& text, const std::string& instanceShort)
{
    const std::string prefix = "u:" + instanceShort + ":";
    if (text.size() <= prefix.size() || text.compare(0, prefix.size(), prefix) != 0)
        return std::nullopt;
    if (text[prefix.size()] == '0')
        return std::nullopt;
    std::uint64_t entryId = 0;
    for (std::size_t index = prefix.size(); index < text.size(); ++index) {
        const char digit = text[index];
        if (digit < '0' || digit > '9')
            return std::nullopt;
        const auto value = static_cast<std::uint64_t>(digit - '0');
        if (entryId > (std::numeric_limits<std::uint64_t>::max() - value) / 10)
            return std::nullopt;
        entryId = entryId * 10 + value;
    }
    return entryId;
}

} // namespace OpenTune
