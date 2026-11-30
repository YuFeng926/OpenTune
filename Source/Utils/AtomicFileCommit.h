// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <juce_core/juce_core.h>

namespace OpenTune {

/** How putting a fully written temporary file in place ended. */
enum class FileCommitResult {
    Done,
    /** replace was false and the destination exists; the destination is untouched. */
    TargetExists,
    /** The temporary file and the destination are both untouched. */
    Failed
};

/**
 * Puts a fully written temporary file at its destination in one step.
 * replace true replaces an existing destination; replace false fails with TargetExists instead of replacing it.
 * A failed commit leaves the destination as it was, so a save never truncates the file it writes.
 */
FileCommitResult commitFileAtomically(const juce::File& temporary, const juce::File& destination, bool replace);

} // namespace OpenTune
