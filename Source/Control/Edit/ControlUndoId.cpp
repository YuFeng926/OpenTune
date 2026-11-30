// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ControlUndoId.h"

#include <limits>

namespace OpenTune {

namespace {

bool isLowerHex(const std::string& text, std::size_t begin)
{
    for (std::size_t index = begin; index < begin + 8; ++index)
        if (!((text[index] >= '0' && text[index] <= '9') || (text[index] >= 'a' && text[index] <= 'f')))
            return false;
    return true;
}

/** The entry id text after a prefix: decimal, no leading zero, no overflow. */
bool parseEntryId(const std::string& text, std::size_t begin, std::uint64_t& out)
{
    if (begin >= text.size() || text[begin] == '0')
        return false;
    std::uint64_t entryId = 0;
    for (std::size_t index = begin; index < text.size(); ++index) {
        const char digit = text[index];
        if (digit < '0' || digit > '9')
            return false;
        const auto value = static_cast<std::uint64_t>(digit - '0');
        if (entryId > (std::numeric_limits<std::uint64_t>::max() - value) / 10)
            return false;
        entryId = entryId * 10 + value;
    }
    out = entryId;
    return true;
}

} // namespace

std::string controlUndoId(const std::string& instanceShort, std::uint64_t entryId)
{
    return "u:" + instanceShort + ":" + std::to_string(entryId);
}

bool controlUndoIdHasShape(const std::string& text)
{
    std::uint64_t entryId = 0;
    return text.size() > 12 && text[0] == 'u' && text[1] == ':' && isLowerHex(text, 2) && text[10] == ':'
           && parseEntryId(text, 11, entryId);
}

std::optional<std::uint64_t> controlParseUndoId(const std::string& text, const std::string& instanceShort)
{
    const std::string prefix = "u:" + instanceShort + ":";
    if (text.size() <= prefix.size() || text.compare(0, prefix.size(), prefix) != 0)
        return std::nullopt;
    std::uint64_t entryId = 0;
    if (!parseEntryId(text, prefix.size(), entryId))
        return std::nullopt;
    return entryId;
}

} // namespace OpenTune
