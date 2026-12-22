#include "NoteIndex.h"

#include <algorithm>
#include <cassert>
#include <limits>
#include <numeric>

namespace OpenTune {

NoteIndex NoteIndex::build(const std::vector<Note>& notes)
{
    NoteIndex index;
    const std::size_t count = notes.size();
    index.storageByPosition_.resize(count);
    std::iota(index.storageByPosition_.begin(), index.storageByPosition_.end(), std::size_t{0});
    std::stable_sort(index.storageByPosition_.begin(), index.storageByPosition_.end(),
                     [&notes](std::size_t a, std::size_t b) { return notes[a].startTime < notes[b].startTime; });
    index.positionByStorage_.resize(count);
    index.starts_.resize(count);
    for (std::size_t position = 0; position < count; ++position) {
        const std::size_t storage = index.storageByPosition_[position];
        index.positionByStorage_[storage] = position;
        index.starts_[position] = notes[storage].startTime;
    }

    std::size_t base = 1;
    while (base < count)
        base <<= 1;
    index.treeBase_ = base;
    index.maxEnd_.assign(base * 2, -std::numeric_limits<double>::infinity());
    for (std::size_t position = 0; position < count; ++position)
        index.maxEnd_[base + position] = notes[index.storageByPosition_[position]].endTime;
    for (std::size_t node = base - 1; node > 0; --node)
        index.maxEnd_[node] = std::max(index.maxEnd_[node * 2], index.maxEnd_[node * 2 + 1]);
    return index;
}

void NoteIndex::collectNode(std::size_t node, std::size_t nodeBegin, std::size_t nodeEnd,
                            std::size_t endPosition, double threshold, std::vector<std::size_t>& positions) const
{
    if (nodeBegin >= endPosition || maxEnd_[node] <= threshold)
        return;
    if (nodeEnd - nodeBegin == 1) {
        positions.push_back(nodeBegin);
        return;
    }
    const std::size_t mid = nodeBegin + (nodeEnd - nodeBegin) / 2;
    collectNode(node * 2, nodeBegin, mid, endPosition, threshold, positions);
    collectNode(node * 2 + 1, mid, nodeEnd, endPosition, threshold, positions);
}

void NoteIndex::collectUpTo(std::size_t endPosition, double threshold, std::vector<std::size_t>& positions) const
{
    if (endPosition == 0 || starts_.empty())
        return;
    collectNode(1, 0, treeBase_, endPosition, threshold, positions);
}

void NoteIndex::queryRange(double start, double end, std::vector<std::size_t>& positions) const
{
    // startTime < end: strict prefix in start order; then endTime > start prunes through maxEnd_.
    const auto prefix = std::lower_bound(starts_.begin(), starts_.end(), end) - starts_.begin();
    collectUpTo(static_cast<std::size_t>(prefix), start, positions);
}

void NoteIndex::queryPoint(double t, std::vector<std::size_t>& positions) const
{
    // startTime <= t: prefix in start order; then endTime > t prunes through maxEnd_.
    const auto prefix = std::upper_bound(starts_.begin(), starts_.end(), t) - starts_.begin();
    collectUpTo(static_cast<std::size_t>(prefix), t, positions);
}

std::vector<std::size_t> NoteIndex::positionsInRange(double start, double end) const
{
    std::vector<std::size_t> positions;
    queryRange(start, end, positions);
    return positions;
}

std::vector<std::size_t> NoteIndex::positionsAtPoint(double t) const
{
    std::vector<std::size_t> positions;
    queryPoint(t, positions);
    return positions;
}

void NoteIndex::updateNote(std::size_t storageIndex, double startTime, double endTime)
{
    assert(storageIndex < positionByStorage_.size());
    const std::size_t oldPosition = positionByStorage_[storageIndex];
    if (starts_[oldPosition] == startTime) {
        std::size_t node = treeBase_ + oldPosition;
        maxEnd_[node] = endTime;
        for (node >>= 1; node > 0; node >>= 1)
            maxEnd_[node] = std::max(maxEnd_[node * 2], maxEnd_[node * 2 + 1]);
        return;
    }

    // Stable order is (startTime, storageIndex): erase the entry and reinsert it at that key.
    storageByPosition_.erase(storageByPosition_.begin() + static_cast<std::ptrdiff_t>(oldPosition));
    starts_.erase(starts_.begin() + static_cast<std::ptrdiff_t>(oldPosition));
    std::size_t newPosition = 0;
    while (newPosition < storageByPosition_.size()
           && (starts_[newPosition] < startTime
               || (starts_[newPosition] == startTime
                   && storageByPosition_[newPosition] < storageIndex)))
        ++newPosition;
    storageByPosition_.insert(storageByPosition_.begin() + static_cast<std::ptrdiff_t>(newPosition), storageIndex);
    starts_.insert(starts_.begin() + static_cast<std::ptrdiff_t>(newPosition), startTime);
    const std::size_t firstMoved = std::min(oldPosition, newPosition);
    const std::size_t lastMoved = std::max(oldPosition, newPosition);
    for (std::size_t position = firstMoved; position <= lastMoved; ++position)
        positionByStorage_[storageByPosition_[position]] = position;

    // Shift the affected leaves (their end times follow their storage indices) and set the new end.
    if (newPosition > oldPosition) {
        for (std::size_t position = oldPosition; position < newPosition; ++position)
            maxEnd_[treeBase_ + position] = maxEnd_[treeBase_ + position + 1];
    } else {
        for (std::size_t position = oldPosition; position > newPosition; --position)
            maxEnd_[treeBase_ + position] = maxEnd_[treeBase_ + position - 1];
    }
    maxEnd_[treeBase_ + newPosition] = endTime;
    for (std::size_t node = treeBase_; node-- > 1;)
        maxEnd_[node] = std::max(maxEnd_[node * 2], maxEnd_[node * 2 + 1]);
}

std::shared_ptr<const NoteIndex> NoteIndexCache::indexFor(std::uint64_t notesRevision,
                                                          const std::vector<Note>& notes) const
{
    if (valid_ && notesRevision_ == notesRevision && index_ != nullptr)
        return index_;
    auto built = std::make_shared<const NoteIndex>(NoteIndex::build(notes));
    notesRevision_ = notesRevision;
    valid_ = true;
    index_ = std::move(built);
    return index_;
}

void NoteIndexCache::reset()
{
    valid_ = false;
    notesRevision_ = 0;
    index_.reset();
}

} // namespace OpenTune
