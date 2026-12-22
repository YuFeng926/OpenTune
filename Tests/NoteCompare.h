#pragma once

#include "Utils/Note.h"
#include "Utils/PitchCurve.h"

#include <vector>

// 共享 Note 结构比较：逐字段严格相等（与历史本地实现的严格相等语义一致）。
namespace OpenTune::TestSupport {

inline bool sameNote(const Note& left, const Note& right)
{
    return left.startTime == right.startTime
        && left.endTime == right.endTime
        && left.pitch == right.pitch
        && left.originalPitch == right.originalPitch
        && left.pitchOffset == right.pitchOffset
        && left.retuneSpeed == right.retuneSpeed
        && left.vibratoDepth == right.vibratoDepth
        && left.vibratoRate == right.vibratoRate
        && left.outputGainDb == right.outputGainDb
        && left.pitchDriftScale == right.pitchDriftScale
        && left.isVoiced == right.isVoiced
        && left.dirty == right.dirty
        && left.eq == right.eq;
}

inline bool sameNotes(const std::vector<Note>& left, const std::vector<Note>& right)
{
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i)
    {
        if (!sameNote(left[i], right[i]))
            return false;
    }
    return true;
}

inline bool sameNoteRanges(const std::vector<NoteRangeSeconds>& left,
                           const std::vector<NoteRangeSeconds>& right)
{
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i)
    {
        if (left[i].startSeconds != right[i].startSeconds
            || left[i].endSeconds != right[i].endSeconds)
            return false;
    }
    return true;
}

inline bool sameSegment(const PitchCorrectionSegment& left, const PitchCorrectionSegment& right)
{
    return left.startFrame == right.startFrame
        && left.endFrame == right.endFrame
        && left.source == right.source
        && left.f0Data == right.f0Data
        && left.baseF0Data == right.baseF0Data
        && left.parameterSnapshot.retuneSpeed == right.parameterSnapshot.retuneSpeed
        && left.parameterSnapshot.vibratoDepth == right.parameterSnapshot.vibratoDepth
        && left.parameterSnapshot.vibratoRate == right.parameterSnapshot.vibratoRate
        && left.parameterSnapshot.pitchDriftScale == right.parameterSnapshot.pitchDriftScale
        && left.parameterSnapshot.parametersAuthored == right.parameterSnapshot.parametersAuthored;
}

inline bool sameSegments(const std::vector<PitchCorrectionSegment>& left,
                         const std::vector<PitchCorrectionSegment>& right)
{
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i)
    {
        if (!sameSegment(left[i], right[i]))
            return false;
    }
    return true;
}

} // namespace OpenTune::TestSupport
