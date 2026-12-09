// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace OpenTune {

/**
 * The identity of an existing file or directory: on Windows the volume
 * serial number and the file id of a handle opened on the path, on POSIX systems st_dev and st_ino. Two
 * existing files are the same file exactly when their identities are equal, whatever the strings
 * that name them (letter case, short names, links, junctions, mount points, hard links).
 */
struct ControlFileId
{
    std::uint64_t volume = 0;
    std::uint64_t idHigh = 0;
    std::uint64_t idLow = 0;

    bool operator==(const ControlFileId& other) const noexcept
    {
        return volume == other.volume && idHigh == other.idHigh && idLow == other.idLow;
    }
    bool operator!=(const ControlFileId& other) const noexcept { return !(*this == other); }
};

/** How the identity of a path was determined. */
enum class ControlFileIdStatus {
    /** Something exists at the path; its identity is set. */
    Found,
    /** Nothing exists at the path, or a directory on the way does not exist. */
    Missing,
    /** The volume that holds the path is not available (a removed drive or card, a disconnected network
        share, a drive letter that is not assigned). Nothing on that volume can be reached, so a file there
        is not the same file as one on an available volume. */
    Unavailable,
    /** The identity cannot be determined for another reason (for example a directory that cannot be
        opened). */
    Failed
};

/**
 * Sorts an operating system error code of a failed attempt to open or stat a path: Missing for "no such
 * file or directory", Unavailable for "the volume is not there" (Windows ERROR_NOT_READY, ERROR_BAD_NETPATH,
 * ERROR_BAD_NET_NAME, ERROR_INVALID_DRIVE and similar; POSIX ENODEV, ENXIO, ESTALE and similar), Failed for
 * everything else. The code is GetLastError() on Windows and errno elsewhere.
 *
 * Any thread.
 */
ControlFileIdStatus controlClassifyOsError(unsigned long code) noexcept;

/**
 * The identity of the file or directory at an absolute path (UTF-8, already checked with
 * controlCheckAbsolutePath), following symbolic links. Opens the path only to read its identity.
 *
 * Any thread.
 */
ControlFileIdStatus controlFileIdentity(const std::string& utf8Path, ControlFileId& out);

/**
 * Whether two absolute paths name the same file: two existing
 * files by their identities; two paths at which nothing exists when their parent directories exist with
 * equal identities and their last segments are equal as the file system compares names (on Windows without
 * regard to case); an existing file and a path without a file never. nullopt when an identity that the
 * decision needs cannot be determined: the caller refuses with IO_ERROR(read_failed).
 *
 * Any thread.
 */
std::optional<bool> controlSameFile(const std::string& utf8PathA, const std::string& utf8PathB);

} // namespace OpenTune
