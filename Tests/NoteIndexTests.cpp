#include "../Source/Content/NoteIndex.h"
#include "TestAssert.h"

#include <algorithm>
#include <memory>
#include <numeric>
#include <vector>

using namespace OpenTune;

namespace {

Note makeNote(double start, double end)
{
    Note note;
    note.startTime = start;
    note.endTime = end;
    return note;
}

std::vector<std::size_t> bruteRange(const std::vector<Note>& notes, double start, double end, const NoteIndex& index)
{
    std::vector<std::size_t> positions;
    for (std::size_t position = 0; position < index.size(); ++position) {
        const auto& note = notes[index.storageAt(position)];
        if (note.endTime > start && note.startTime < end)
            positions.push_back(position);
    }
    return positions;
}

std::vector<std::size_t> brutePoint(const std::vector<Note>& notes, double t, const NoteIndex& index)
{
    std::vector<std::size_t> positions;
    for (std::size_t position = 0; position < index.size(); ++position) {
        const auto& note = notes[index.storageAt(position)];
        if (note.startTime <= t && note.endTime > t)
            positions.push_back(position);
    }
    return positions;
}

void testEmpty()
{
    const auto index = NoteIndex::build({});
    check(index.size() == 0, "empty index has size 0");
    check(index.positionsInRange(-1.0, 1.0).empty(), "empty index range query is empty");
    check(index.positionsAtPoint(0.0).empty(), "empty index point query is empty");
}

void testOrderAndRoundtrip()
{
    const std::vector<Note> notes{makeNote(5.0, 6.0), makeNote(1.0, 3.0), makeNote(5.0, 7.0), makeNote(2.0, 4.0),
                                  makeNote(2.5, 2.5)};
    const auto index = NoteIndex::build(notes);
    check(index.size() == notes.size(), "size matches note count");
    const std::size_t expectedOrder[] = {1, 3, 4, 0, 2};
    for (std::size_t position = 0; position < index.size(); ++position) {
        check(index.storageAt(position) == expectedOrder[position], "stable start-time order by storage index");
        check(index.positionOf(expectedOrder[position]) == position, "positionOf is inverse of storageAt");
    }
}

void testPredicatesAndOrder()
{
    const std::vector<Note> notes{makeNote(5.0, 6.0), makeNote(1.0, 3.0), makeNote(5.0, 7.0), makeNote(2.0, 4.0),
                                  makeNote(2.5, 2.5)};
    const auto index = NoteIndex::build(notes);

    // Range [1, 5): overlaps 1-3, 2-4 and the zero-length note at 2.5 inside the range; start at 5 is excluded.
    const auto range = index.positionsInRange(1.0, 5.0);
    check(range == std::vector<std::size_t>({0, 1, 2}), "range query hits zero-length note inside range in order");

    // endTime > start is strict: the note ending exactly at 3 is not in [3, 4).
    check(index.positionsInRange(3.0, 4.0) == std::vector<std::size_t>({1}), "range excludes notes ending at start");
    // startTime < end is strict: the note starting exactly at 1 is not in [0, 1).
    check(index.positionsInRange(0.0, 1.0).empty(), "range excludes notes starting at end");

    // Point query: startTime <= t < endTime; a zero-length note never contains a point.
    check(index.positionsAtPoint(1.0) == std::vector<std::size_t>({0}), "point includes note starting at t");
    check(index.positionsAtPoint(2.5) == std::vector<std::size_t>({0, 1}), "point excludes zero-length note");
    check(index.positionsAtPoint(3.0) == std::vector<std::size_t>({1}), "point excludes notes ending at t");
    check(index.positionsAtPoint(5.5) == std::vector<std::size_t>({3, 4}), "point hits equal-start notes in order");
}

void testMatchesBruteForce()
{
    std::vector<Note> notes;
    for (int i = 0; i < 300; ++i) {
        const double start = static_cast<double>((i * 37) % 100) * 0.25;
        const double length = static_cast<double>((i * 11) % 5) * 0.25; // includes zero-length notes
        notes.push_back(makeNote(start, start + length));
    }
    notes.push_back(makeNote(7.0, 9.0));
    notes.push_back(makeNote(7.0, 7.0));
    const auto index = NoteIndex::build(notes);

    for (int i = 0; i <= 48; ++i) {
        const double t = static_cast<double>(i) * 0.5;
        check(index.positionsAtPoint(t) == brutePoint(notes, t, index), "point query matches brute force");
        for (int j = i; j <= 48; ++j) {
            const double end = static_cast<double>(j) * 0.5;
            check(index.positionsInRange(t, end) == bruteRange(notes, t, end, index),
                  "range query matches brute force");
        }
    }
}

void testLargeIndexPagingAndQueries()
{
    constexpr int noteCount = 2000;
    constexpr std::size_t pageSize = 200;
    std::vector<Note> notes;
    notes.reserve(noteCount);
    for (int i = 0; i < noteCount; ++i) {
        const double start = static_cast<double>((i * 7919) % noteCount) * 0.01;
        const double length = static_cast<double>((i * 13) % 7) * 0.01;
        notes.push_back(makeNote(start, start + length));
    }
    const auto index = NoteIndex::build(notes);
    check(index.size() == static_cast<std::size_t>(noteCount), "2000-note index keeps every note");

    std::vector<std::size_t> expectedOrder(static_cast<std::size_t>(noteCount));
    std::iota(expectedOrder.begin(), expectedOrder.end(), std::size_t{0});
    std::stable_sort(expectedOrder.begin(), expectedOrder.end(), [&notes](std::size_t a, std::size_t b) {
        return notes[a].startTime < notes[b].startTime;
    });
    bool sameOrder = true;
    for (std::size_t position = 0; position < index.size(); ++position)
        sameOrder = sameOrder && index.storageAt(position) == expectedOrder[position];
    check(sameOrder, "2000-note protocol order matches stable start-time brute force");

    for (int i = 0; i <= 40; ++i) {
        const double t = static_cast<double>(i) * 0.5;
        check(index.positionsAtPoint(t) == brutePoint(notes, t, index),
              "2000-note point query matches brute force");
    }
    for (int i = 0; i <= 40; ++i) {
        for (int j = i; j <= 40; ++j) {
            const double start = static_cast<double>(i) * 0.5;
            const double end = static_cast<double>(j) * 0.5;
            check(index.positionsInRange(start, end) == bruteRange(notes, start, end, index),
                  "2000-note range query matches brute force");
        }
    }

    // content.getNotes without range: a page slices protocol positions offset..offset+count.
    for (std::size_t offset = 0; offset < index.size(); offset += pageSize) {
        const std::size_t count = std::min(pageSize, index.size() - offset);
        std::vector<std::size_t> page;
        page.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            page.push_back(index.storageAt(offset + i));
        const std::vector<std::size_t> expected(expectedOrder.begin() + static_cast<std::ptrdiff_t>(offset),
                                                expectedOrder.begin() + static_cast<std::ptrdiff_t>(offset + count));
        check(page == expected, "2000-note offset/limit page matches brute-force order");
    }

    // content.getNotes with range: queryRange collects all hit positions, then a page slices them.
    const auto expectedHits = bruteRange(notes, 2.0, 8.0, index);
    const auto hits = index.positionsInRange(2.0, 8.0);
    check(hits == expectedHits, "2000-note range hits match brute force before paging");
    check(hits.size() > pageSize, "2000-note range hits span several 200-note pages");
    for (std::size_t offset = 0; offset < hits.size(); offset += pageSize) {
        const std::size_t count = std::min(pageSize, hits.size() - offset);
        const std::vector<std::size_t> page(hits.begin() + static_cast<std::ptrdiff_t>(offset),
                                            hits.begin() + static_cast<std::ptrdiff_t>(offset + count));
        const std::vector<std::size_t> expected(
            expectedHits.begin() + static_cast<std::ptrdiff_t>(offset),
            expectedHits.begin() + static_cast<std::ptrdiff_t>(offset + count));
        check(page == expected, "2000-note range hit page slice matches brute force");
    }
}

// 增量维护与整表 build 的 oracle 对拍：每一步 updateNote 后顺序/位置映射/查询逐值一致。
void testIncrementalUpdateMatchesBuild()
{
    std::vector<Note> notes;
    for (int i = 0; i < 64; ++i) {
        const double start = static_cast<double>((i * 37) % 50) * 0.1;
        const double length = static_cast<double>((i * 7) % 4) * 0.1;  // includes zero-length
        notes.push_back(makeNote(start, start + length));
    }

    NoteIndex incremental = NoteIndex::build(notes);
    unsigned state = 123456789u;
    const auto next = [&state]() {
        state = state * 1664525u + 1013904223u;
        return state;
    };
    const auto sameAsBuild = [&notes, &incremental]() {
        const NoteIndex built = NoteIndex::build(notes);
        if (incremental.size() != built.size())
            return false;
        for (std::size_t position = 0; position < built.size(); ++position) {
            if (incremental.storageAt(position) != built.storageAt(position)
                || incremental.positionOf(built.storageAt(position)) != position)
                return false;
        }
        for (int i = 0; i <= 30; ++i) {
            const double t = static_cast<double>(i) * 0.25;
            if (incremental.positionsAtPoint(t) != built.positionsAtPoint(t))
                return false;
            if (incremental.positionsInRange(t, t + 1.0) != built.positionsInRange(t, t + 1.0))
                return false;
            if (incremental.positionsAtPoint(t) != brutePoint(notes, t, built))
                return false;
            if (incremental.positionsInRange(t, t + 1.0) != bruteRange(notes, t, t + 1.0, built))
                return false;
        }
        return true;
    };

    bool ok = sameAsBuild();
    for (int step = 0; ok && step < 200; ++step) {
        const std::size_t storage = next() % notes.size();
        const double start = static_cast<double>(next() % 60) * 0.1;
        const double length = static_cast<double>(next() % 5) * 0.1;
        incremental.updateNote(storage, start, start + length);
        notes[storage].startTime = start;
        notes[storage].endTime = start + length;
        ok = sameAsBuild();
    }
    check(ok, "incremental update matches full build oracle after every change");
}

void testNoteIndexCache()
{
    NoteIndexCache cache;
    const std::vector<Note> notes{makeNote(0.0, 1.0), makeNote(0.5, 2.0)};
    const auto first = cache.indexFor(1, notes);
    check(first != nullptr && first->size() == 2, "cache builds index");
    check(cache.indexFor(1, notes) == first, "same notesRevision returns the same index");

    std::vector<Note> more = notes;
    more.push_back(makeNote(3.0, 4.0));
    const auto second = cache.indexFor(2, more);
    check(second != first && second->size() == 3, "new notesRevision rebuilds the index");
    check(cache.indexFor(2, more) == second, "new revision is cached");

    cache.reset();
    const auto afterReset = cache.indexFor(2, more);
    check(afterReset != second && afterReset->size() == 3, "reset drops the cached index");
}

} // namespace

int main()
{
    testEmpty();
    testOrderAndRoundtrip();
    testPredicatesAndOrder();
    testMatchesBruteForce();
    testLargeIndexPagingAndQueries();
    testIncrementalUpdateMatchesBuild();
    testNoteIndexCache();
    if (failures == 0)
        std::printf("NoteIndexTests: all passed\n");
    return failures == 0 ? 0 : 1;
}
