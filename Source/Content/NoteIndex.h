#pragma once
#include "../Utils/Note.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace OpenTune {

/**
 * Immutable index of one notes array in the read order of the protocol: notes sorted by start time,
 * notes that start together in stored order (the stable order of the stored array). It holds only
 * positions and endpoints, never a copy of the notes.
 *
 * Positions are the note indexes control clients see (content.getNotes); storage indexes address the
 * notes array the index was built from. Queries cover arbitrarily overlapping, unordered and zero-length
 * notes without scanning the whole array. Query thresholds are finite; the Control protocol validates
 * them at its boundary.
 */
class NoteIndex
{
public:
    NoteIndex() = default;

    static NoteIndex build(const std::vector<Note>& notes);

    std::size_t size() const noexcept { return storageByPosition_.size(); }
    /** Protocol position (read index) of a note at a storage index. */
    std::size_t positionOf(std::size_t storageIndex) const noexcept { return positionByStorage_[storageIndex]; }
    /** Storage index of the note at a protocol position. */
    std::size_t storageAt(std::size_t position) const noexcept { return storageByPosition_[position]; }

    /** Appends, in ascending position order, every note with note.endTime > start and note.startTime < end. */
    void queryRange(double start, double end, std::vector<std::size_t>& positions) const;
    /** Appends, in ascending position order, every note with note.startTime <= t and note.endTime > t. */
    void queryPoint(double t, std::vector<std::size_t>& positions) const;

    /**
     * Incremental maintenance of an exclusive (unpublished) index: replaces the start/end of the
     * note at a storage index in place, moving it to its stable (startTime, storageIndex) position
     * when the start time changes. Published snapshot indexes are immutable and must be copied first.
     */
    void updateNote(std::size_t storageIndex, double startTime, double endTime);

    std::vector<std::size_t> positionsInRange(double start, double end) const;
    std::vector<std::size_t> positionsAtPoint(double t) const;

private:
    /** Appends, in ascending position order, the positions in [0, endPosition) whose end time is > threshold. */
    void collectUpTo(std::size_t endPosition, double threshold, std::vector<std::size_t>& positions) const;
    void collectNode(std::size_t node, std::size_t nodeBegin, std::size_t nodeEnd, std::size_t endPosition,
                     double threshold, std::vector<std::size_t>& positions) const;

    std::vector<std::size_t> storageByPosition_;
    std::vector<std::size_t> positionByStorage_;
    std::vector<double> starts_;
    // Segment tree over end times in position order: the leaf base + position holds the note's
    // endTime and maxEnd_[node] is the largest end of its range.
    std::size_t treeBase_{1};
    std::vector<double> maxEnd_;
};

/**
 * Owner-held cache of the published NoteIndex, keyed by the owner's notesRevision. Every owner resets
 * it when the content is replaced or its lifecycle resets revisions (the revision can collide then).
 * Lock-free value type: access is serialized by the owner (Standalone snapshotMutex_/message thread,
 * ARA message thread, Capture message thread).
 */
class NoteIndexCache
{
public:
    std::shared_ptr<const NoteIndex> indexFor(std::uint64_t notesRevision, const std::vector<Note>& notes) const;
    void reset();

private:
    mutable bool valid_{false};
    mutable std::uint64_t notesRevision_{0};
    mutable std::shared_ptr<const NoteIndex> index_;
};

} // namespace OpenTune
