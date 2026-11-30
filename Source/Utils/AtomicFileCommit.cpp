// SPDX-License-Identifier: AGPL-3.0-or-later
#include "AtomicFileCommit.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <unistd.h>
#if defined(__APPLE__)
#include <cstdio>
#endif
#endif

namespace OpenTune {

FileCommitResult commitFileAtomically(const juce::File& temporary, const juce::File& destination, bool replace)
{
#if defined(_WIN32)
    const auto from = temporary.getFullPathName();
    const auto to = destination.getFullPathName();
    if (MoveFileExW(from.toWideCharPointer(), to.toWideCharPointer(), replace ? MOVEFILE_REPLACE_EXISTING : 0))
        return FileCommitResult::Done;
    const auto error = GetLastError();
    if (!replace && (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS))
        return FileCommitResult::TargetExists;
    return FileCommitResult::Failed;
#else
    const auto from = temporary.getFullPathName().toStdString();
    const auto to = destination.getFullPathName().toStdString();
    if (replace)
        return std::rename(from.c_str(), to.c_str()) == 0 ? FileCommitResult::Done : FileCommitResult::Failed;
#if defined(__APPLE__)
    if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0)
        return FileCommitResult::Done;
    return errno == EEXIST ? FileCommitResult::TargetExists : FileCommitResult::Failed;
#else
    // A hard link fails with EEXIST when the destination exists, so a copy never replaces a file.
    if (::link(from.c_str(), to.c_str()) != 0)
        return errno == EEXIST ? FileCommitResult::TargetExists : FileCommitResult::Failed;
    ::unlink(from.c_str());
    return FileCommitResult::Done;
#endif
#endif
}

} // namespace OpenTune
