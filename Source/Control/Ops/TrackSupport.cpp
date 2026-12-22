// SPDX-License-Identifier: AGPL-3.0-or-later
#include "TrackSupport.h"

#include "Standalone/StandaloneUiControl.h"
#include "PluginProcessor.h"

#include <algorithm>

namespace OpenTune {

int controlTrackSlotCount(ControlOpContext& context)
{
    const auto* arrangement = context.processor().getStandaloneArrangement();
    return arrangement != nullptr ? arrangement->getNumTracks() : 0;
}

std::optional<Error> controlCheckTrackSlot(ControlOpContext& context, int trackId)
{
    if (trackId < 0 || trackId >= controlTrackSlotCount(context))
        return controlOpError("NOT_FOUND", "unknown_handle", "the trackId names no track slot");
    return std::nullopt;
}

bool controlAnyTrackSolo(ControlOpContext& context)
{
    const auto* arrangement = context.processor().getStandaloneArrangement();
    if (arrangement == nullptr)
        return false;
    for (int trackId = 0; trackId < arrangement->getNumTracks(); ++trackId)
        if (arrangement->isTrackSolo(trackId))
            return true;
    return false;
}

ControlTrackState controlCaptureTrack(ControlOpContext& context, int trackId, int visibleCount, bool anySolo)
{
    ControlTrackState track;
    const auto* arrangement = context.processor().getStandaloneArrangement();
    if (arrangement == nullptr)
        return track;
    track.trackId = trackId;
    track.muted = arrangement->isTrackMuted(trackId);
    track.solo = arrangement->isTrackSolo(trackId);
    track.volumeLinear = std::max(0.0, static_cast<double>(arrangement->getTrackVolume(trackId)));
    track.colourRgb = arrangement->getTrackColour(trackId).getARGB() & 0xffffffu;
    track.visible = trackId < visibleCount;
    // As project.get reports it: a track is audible unless it is muted, or another track solos and it does not.
    track.audible = !track.muted && (track.solo || !anySolo);
    return track;
}

Result<int> controlEditorVisibleTrackCount(ControlOpContext& context)
{
    auto* bridge = context.bridge();
    // Without an editor window the track methods fail with no_editor_window.
    if (bridge == nullptr)
        return controlOpError("UNSUPPORTED", "no_editor_window",
                              "the number of shown tracks belongs to the editor window, and no editor exists");
    const auto count = bridge->visibleTrackCount();
    if (!count)
        return controlOpError("UNSUPPORTED", "capability_missing",
                              "the number of shown tracks belongs to the editor, and the editor cannot report it");
    return std::max(0, *count);
}

std::vector<ControlPlacementRef> controlTrackPlacements(ControlOpContext& context, int trackId)
{
    std::vector<ControlPlacementRef> out;
    const auto* arrangement = context.processor().getStandaloneArrangement();
    if (arrangement == nullptr)
        return out;
    const int count = arrangement->getNumPlacements(trackId);
    for (int index = 0; index < count; ++index) {
        ControlPlacementRef ref;
        if (!arrangement->getPlacementByIndex(trackId, index, ref.placement) || ref.placement.isRetired)
            continue;
        ref.trackId = trackId;
        ref.placementId = controlPlacementId(context, ref.placement.placementId);
        out.push_back(std::move(ref));
    }
    return out;
}

JsonValue controlTrackRef(int trackId)
{
    auto ref = JsonValue::object();
    ref.appendMember("trackId", JsonValue::integer(trackId));
    return ref;
}

JsonValue controlTrackLabel(int trackId)
{
    return JsonValue::string("Track " + std::to_string(trackId + 1));
}

std::string controlColourText(std::uint32_t colourRgb)
{
    static const char* const digits = "0123456789ABCDEF";
    std::string text = "#";
    for (int shift = 20; shift >= 0; shift -= 4)
        text += digits[(colourRgb >> shift) & 0xf];
    return text;
}

} // namespace OpenTune
