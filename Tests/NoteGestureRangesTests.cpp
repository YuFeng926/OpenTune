#include "Standalone/UI/PianoRoll/NoteGestureRanges.h"

#include <algorithm>
#include <iostream>
#include <optional>
#include <utility>
#include <vector>

#include "TestAssert.h"

namespace {

using namespace OpenTune;

struct LegacyRanges
{
    std::vector<F0FrameRange> writes;
    std::vector<NoteRangeSeconds> noteRanges;
};

F0Timeline makeTimeline(int frameCount = 300, int hopSize = 160, double sampleRate = 16000.0)
{
    return F0Timeline(hopSize, sampleRate, frameCount);
}

F0Timeline makeCoarseTimeline()
{
    // 1 秒/帧：0.1~0.5 秒的短音两端 exclusiveFrameAt 都落在 1，帧体为空。
    return F0Timeline(16000, 16000.0, 3);
}

Note makeNote(double startTime, double endTime, float pitch = 220.0f)
{
    Note note;
    note.startTime = startTime;
    note.endTime = endTime;
    note.pitch = pitch;
    note.originalPitch = pitch;
    return note;
}

// 旧 PianoRollToolHandler.cpp:1345-1365（键盘/双击）：含越界检查与
// noteRanges/writes 空短路。保留旧控制流作为 oracle。
std::optional<LegacyRanges> legacyKeyboardWritesAndRanges(
    const std::vector<Note>& afterNotes,
    const std::vector<Note>& baseline,
    const std::vector<int>& changedIndices,
    const F0Timeline& f0tl)
{
    std::vector<F0FrameRange> writes;
    std::vector<NoteRangeSeconds> noteRanges;
    writes.reserve(changedIndices.size());
    noteRanges.reserve(changedIndices.size());
    for (const int index : changedIndices) {
        if (index < 0 || index >= static_cast<int>(afterNotes.size()))
            continue;
        const auto& after = afterNotes[static_cast<size_t>(index)];
        const auto& before = baseline[static_cast<size_t>(index)];
        // 音符派生的写区一律用帧体（两端 exclusiveFrameAt）。
        const auto range = noteFrameBody(after, f0tl);
        if (!range.isEmpty())
            writes.push_back(range);
        noteRanges.push_back({ std::min(before.startTime, after.startTime),
                               std::max(before.endTime, after.endTime) });
    }
    if (noteRanges.empty())
        return std::nullopt;
    if (writes.empty())
        return std::nullopt;
    return LegacyRanges{ std::move(writes), std::move(noteRanges) };
}

// 旧 PianoRollToolHandler.cpp:2479-2489（鼠标拖动）：无越界分支；
// 调用方只在 noteRanges 非空时规划，写区为空仍可提交纯音符。
std::optional<LegacyRanges> legacyDragWritesAndRanges(
    const std::vector<Note>& workingNotes,
    const std::vector<Note>& baseline,
    const std::vector<std::size_t>& changedPositions,
    const F0Timeline& f0tl)
{
    std::vector<F0FrameRange> writes;
    std::vector<NoteRangeSeconds> noteRanges;
    std::vector<Note> afterNotes;
    writes.reserve(changedPositions.size());
    noteRanges.reserve(changedPositions.size());
    afterNotes.reserve(changedPositions.size());
    for (const auto position : changedPositions) {
        const auto& after = workingNotes[position];
        const auto& before = baseline[position];
        // 音符派生的写区一律用帧体（两端 exclusiveFrameAt）。
        const auto range = noteFrameBody(after, f0tl);
        if (!range.isEmpty())
            writes.push_back(range);
        noteRanges.push_back({ std::min(before.startTime, after.startTime),
                               std::max(before.endTime, after.endTime) });
        afterNotes.push_back(after);
    }
    if (noteRanges.empty())
        return std::nullopt;
    return LegacyRanges{ std::move(writes), std::move(noteRanges) };
}

bool sameWrites(const std::vector<F0FrameRange>& actual, const std::vector<F0FrameRange>& expected)
{
    if (actual.size() != expected.size())
        return false;
    for (std::size_t i = 0; i < actual.size(); ++i) {
        if (actual[i].startFrame != expected[i].startFrame
            || actual[i].endFrameExclusive != expected[i].endFrameExclusive)
            return false;
    }
    return true;
}

bool sameNoteRanges(const std::vector<NoteRangeSeconds>& actual,
                    const std::vector<NoteRangeSeconds>& expected)
{
    if (actual.size() != expected.size())
        return false;
    for (std::size_t i = 0; i < actual.size(); ++i) {
        if (actual[i].startSeconds != expected[i].startSeconds
            || actual[i].endSeconds != expected[i].endSeconds)
            return false;
    }
    return true;
}

bool matchesLegacy(const std::optional<NoteGestureRanges>& actual,
                   const std::optional<LegacyRanges>& legacy)
{
    if (actual.has_value() != legacy.has_value())
        return false;
    if (!actual)
        return true;
    return sameWrites(actual->writes, legacy->writes)
        && sameNoteRanges(actual->noteRanges, legacy->noteRanges);
}

void testMultiNoteMoveUnion()
{
    const auto f0tl = makeTimeline();
    const std::vector<Note> baseline{
        makeNote(0.20, 0.40),
        makeNote(0.55, 0.70),
        makeNote(1.00, 1.30),
        makeNote(1.50, 1.60),
    };
    std::vector<Note> after = baseline;
    after[0] = makeNote(0.10, 0.30);   // 前移：旧∪新 = 0.10~0.40
    after[1].pitchOffset = 0.25f;       // 仅音高变化：旧∪新 = 0.55~0.70
    after[2] = makeNote(0.95, 1.60);    // 拉长：旧∪新 = 0.95~1.60

    const std::vector<int> keyboardChanged{ 2, 0, 1 };
    const auto keyboard = deriveNoteGestureRanges(
        after, baseline, keyboardChanged, f0tl, NoteGestureEmptyWriteRule::RequireFrameWrite);
    const auto legacyKeyboard = legacyKeyboardWritesAndRanges(
        after, baseline, keyboardChanged, f0tl);
    check(matchesLegacy(keyboard, legacyKeyboard),
          "keyboard multi-note writes/noteRanges must match legacy derivation");
    check(legacyKeyboard && legacyKeyboard->writes.size() == 3
              && legacyKeyboard->noteRanges.size() == 3,
          "legacy keyboard oracle must produce three writes and three note ranges");
    if (keyboard) {
        check(keyboard->noteRanges[0].startSeconds == 0.95
                  && keyboard->noteRanges[0].endSeconds == 1.60,
              "note range must be the union of old and new seconds");
        check(keyboard->noteRanges[1].startSeconds == 0.10
                  && keyboard->noteRanges[1].endSeconds == 0.40,
              "moved note range must cover old start and new end");
        check(keyboard->writes[0].startFrame == 95
                  && keyboard->writes[0].endFrameExclusive == 160,
              "write must be the note frame body");
    }

    const std::vector<std::size_t> dragChanged{ 2, 0, 1 };
    const auto drag = deriveNoteGestureRanges(
        after, baseline, dragChanged, f0tl, NoteGestureEmptyWriteRule::AllowNoteOnly);
    const auto legacyDrag = legacyDragWritesAndRanges(after, baseline, dragChanged, f0tl);
    check(matchesLegacy(drag, legacyDrag),
          "drag multi-note writes/noteRanges must match legacy derivation");
}

void testFrameEmptyShortNote()
{
    const auto f0tl = makeCoarseTimeline();
    const std::vector<Note> baseline{ makeNote(0.10, 0.50) };
    std::vector<Note> after = baseline;
    after[0] = makeNote(0.10, 0.50);  // 帧空：两端 exclusiveFrameAt 都是 1
    after[0].pitchOffset = 0.25f;

    const std::vector<int> keyboardChanged{ 0 };
    const auto keyboard = deriveNoteGestureRanges(
        after, baseline, keyboardChanged, f0tl, NoteGestureEmptyWriteRule::RequireFrameWrite);
    const auto legacyKeyboard = legacyKeyboardWritesAndRanges(
        after, baseline, keyboardChanged, f0tl);
    check(!keyboard.has_value(), "keyboard frame-empty writes must yield nullopt");
    check(matchesLegacy(keyboard, legacyKeyboard),
          "keyboard frame-empty must match legacy nullopt");

    const std::vector<std::size_t> dragChanged{ 0 };
    const auto drag = deriveNoteGestureRanges(
        after, baseline, dragChanged, f0tl, NoteGestureEmptyWriteRule::AllowNoteOnly);
    const auto legacyDrag = legacyDragWritesAndRanges(after, baseline, dragChanged, f0tl);
    check(matchesLegacy(drag, legacyDrag),
          "drag frame-empty must match legacy pure-note ranges");
    check(drag.has_value() && drag->writes.empty() && drag->noteRanges.size() == 1,
          "drag AllowNoteOnly keeps non-empty noteRanges with empty writes");
}

void testEmptyF0Timeline()
{
    const F0Timeline emptyTimeline;
    const std::vector<Note> baseline{ makeNote(0.20, 0.40), makeNote(0.60, 0.90) };
    std::vector<Note> after = baseline;
    after[1] = makeNote(0.50, 0.95);

    const std::vector<int> keyboardChanged{ 1 };
    const auto keyboard = deriveNoteGestureRanges(
        after, baseline, keyboardChanged, emptyTimeline, NoteGestureEmptyWriteRule::RequireFrameWrite);
    const auto legacyKeyboard = legacyKeyboardWritesAndRanges(
        after, baseline, keyboardChanged, emptyTimeline);
    check(!keyboard.has_value(), "empty F0 timeline must yield nullopt for RequireFrameWrite");
    check(matchesLegacy(keyboard, legacyKeyboard),
          "empty F0 timeline keyboard must match legacy nullopt");

    const std::vector<std::size_t> dragChanged{ 1 };
    const auto drag = deriveNoteGestureRanges(
        after, baseline, dragChanged, emptyTimeline, NoteGestureEmptyWriteRule::AllowNoteOnly);
    const auto legacyDrag = legacyDragWritesAndRanges(after, baseline, dragChanged, emptyTimeline);
    check(matchesLegacy(drag, legacyDrag),
          "empty F0 timeline drag must match legacy pure-note ranges");
    check(drag.has_value() && drag->writes.empty()
              && drag->noteRanges.size() == 1
              && drag->noteRanges[0].startSeconds == 0.50
              && drag->noteRanges[0].endSeconds == 0.95,
          "AllowNoteOnly with empty F0 timeline must keep the note range");
}

void testOutOfRangeChangedIndices()
{
    const auto f0tl = makeTimeline();
    const std::vector<Note> baseline{ makeNote(0.10, 0.20), makeNote(0.30, 0.40) };
    std::vector<Note> after = baseline;
    after[0] = makeNote(0.05, 0.22);
    const std::vector<int> changed{ -1, 0, 2, 99 };

    const auto keyboard = deriveNoteGestureRanges(
        after, baseline, changed, f0tl, NoteGestureEmptyWriteRule::RequireFrameWrite);
    const auto legacyKeyboard = legacyKeyboardWritesAndRanges(after, baseline, changed, f0tl);
    check(matchesLegacy(keyboard, legacyKeyboard),
          "out-of-range changed indices must be skipped like legacy keyboard");
    check(keyboard.has_value() && keyboard->writes.size() == 1
              && keyboard->noteRanges.size() == 1,
          "only in-range changed indices contribute ranges");

    const auto drag = deriveNoteGestureRanges(
        after, baseline, std::vector<std::size_t>{ 0, 2, 99 }, f0tl,
        NoteGestureEmptyWriteRule::AllowNoteOnly);
    check(drag.has_value() && drag->writes.size() == 1 && drag->noteRanges.size() == 1,
          "out-of-range indices must be skipped for AllowNoteOnly too");
}

void testEmptyChangedPositions()
{
    const auto f0tl = makeTimeline();
    const std::vector<Note> baseline{ makeNote(0.10, 0.20) };

    const auto keyboard = deriveNoteGestureRanges(
        baseline, baseline, std::vector<int>{}, f0tl, NoteGestureEmptyWriteRule::RequireFrameWrite);
    const auto legacyKeyboard = legacyKeyboardWritesAndRanges(
        baseline, baseline, std::vector<int>{}, f0tl);
    check(!keyboard.has_value() && matchesLegacy(keyboard, legacyKeyboard),
          "no changed positions must yield nullopt for keyboard");

    const auto drag = deriveNoteGestureRanges(
        baseline, baseline, std::vector<std::size_t>{}, f0tl,
        NoteGestureEmptyWriteRule::AllowNoteOnly);
    const auto legacyDrag = legacyDragWritesAndRanges(
        baseline, baseline, std::vector<std::size_t>{}, f0tl);
    check(!drag.has_value() && matchesLegacy(drag, legacyDrag),
          "no changed positions must yield nullopt for drag");
}

} // namespace

int main()
{
    testMultiNoteMoveUnion();
    testFrameEmptyShortNote();
    testEmptyF0Timeline();
    testOutOfRangeChangedIndices();
    testEmptyChangedPositions();

    if (failures != 0) {
        std::cerr << "Note gesture ranges tests failed\n";
        return 1;
    }
    std::cout << "Note gesture ranges tests passed\n";
    return 0;
}
