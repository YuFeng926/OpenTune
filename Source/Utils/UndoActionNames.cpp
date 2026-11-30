#include "UndoActionNames.h"

#include "PianoRollEditAction.h"
#include "PianoRollNotePatchAction.h"
#include "PitchShiftEditAction.h"
#include "PlacementActions.h"
#include "ScissorsUndoAction.h"
#include "TimeGridEditAction.h"
#include "VolumeEnvelopeEditAction.h"

namespace OpenTune {

std::string undoActionName(const UndoAction& action)
{
    if (dynamic_cast<const PianoRollEditAction*>(&action) != nullptr)
        return "PianoRollEditAction";
    if (dynamic_cast<const PianoRollNotePatchAction*>(&action) != nullptr)
        return "PianoRollNotePatchAction";
    if (dynamic_cast<const PitchShiftEditAction*>(&action) != nullptr)
        return "PitchShiftEditAction";
    if (dynamic_cast<const TimeGridEditAction*>(&action) != nullptr)
        return "TimeGridEditAction";
    if (dynamic_cast<const ScissorsUndoAction*>(&action) != nullptr)
        return "ScissorsUndoAction";
    if (dynamic_cast<const VolumeEnvelopeEditAction*>(&action) != nullptr)
        return "VolumeEnvelopeEditAction";
    if (dynamic_cast<const SplitPlacementAction*>(&action) != nullptr)
        return "SplitPlacementAction";
    if (dynamic_cast<const MergePlacementAction*>(&action) != nullptr)
        return "MergePlacementAction";
    if (dynamic_cast<const DeletePlacementAction*>(&action) != nullptr)
        return "DeletePlacementAction";
    if (dynamic_cast<const MultiMovePlacementAction*>(&action) != nullptr)
        return "MultiMovePlacementAction";
    if (dynamic_cast<const GainChangeAction*>(&action) != nullptr)
        return "GainChangeAction";
    if (dynamic_cast<const TrimPlacementAction*>(&action) != nullptr)
        return "TrimPlacementAction";
    if (dynamic_cast<const FadeChangeAction*>(&action) != nullptr)
        return "FadeChangeAction";
    return "UndoAction";
}

} // namespace OpenTune
