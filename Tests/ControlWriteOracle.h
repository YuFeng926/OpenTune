// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Reference implementation of the change descriptions, overlap warnings and placement tokens as the Control
// write path produced them before CT1: every write captured the whole live placement table before and after
// the commit and compared the two lists, and the envelope scanned the whole arrangement for the touched
// placement tokens. The bodies are kept verbatim from that implementation; production code does not include
// this header. Tests compare the production envelope of each write against what these functions derive.
//
// Also verbatim: the track capture and track diff (every slot captured twice and compared member by member).

#include "Control/ControlJson.h"
#include "Control/Ops/EditSupport.h"
#include "Control/Ops/OpsSupport.h"
#include "Control/Ops/TrackSupport.h"

#include "StandaloneArrangement.h"
#include "PluginProcessor.h"
#include "Utils/TimeCoordinate.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace OpenTune::ControlOracle {

/** What the old envelope collected: the lists the tests compare and the touched placement ids. */
struct OldEnvelope
{
    std::vector<std::uint64_t> touchedPlacements;
    JsonValue changes = JsonValue::array();
    JsonValue created = JsonValue::array();
    JsonValue removed = JsonValue::array();
    JsonValue warnings = JsonValue::array();

    void addChange(std::string entity, JsonValue ref, JsonValue label, JsonValue fields)
    {
        auto change = JsonValue::object();
        change.appendMember("entity", JsonValue::string(std::move(entity)));
        change.appendMember("ref", std::move(ref));
        change.appendMember("label", std::move(label));
        change.appendMember("fields", std::move(fields));
        changes.append(std::move(change));
    }

    void addCreated(std::string entity, JsonValue ref, JsonValue label)
    {
        auto item = JsonValue::object();
        item.appendMember("entity", JsonValue::string(std::move(entity)));
        item.appendMember("ref", std::move(ref));
        item.appendMember("label", std::move(label));
        created.append(std::move(item));
    }

    void addRemoved(std::string entity, JsonValue ref, JsonValue label)
    {
        auto item = JsonValue::object();
        item.appendMember("entity", JsonValue::string(std::move(entity)));
        item.appendMember("ref", std::move(ref));
        item.appendMember("label", std::move(label));
        removed.append(std::move(item));
    }

    void addWarning(std::string code, JsonValue subject, JsonValue data)
    {
        auto warning = JsonValue::object();
        warning.appendMember("code", JsonValue::string(std::move(code)));
        warning.appendMember("subject", std::move(subject));
        warning.appendMember("data", std::move(data));
        warnings.append(std::move(warning));
    }

    void touchPlacement(std::uint64_t placementId)
    {
        if (std::find(touchedPlacements.begin(), touchedPlacements.end(), placementId) == touchedPlacements.end())
            touchedPlacements.push_back(placementId);
    }
};

std::string fixed2(double value)
{
    const auto hundredths = static_cast<long long>(std::llround(std::max(0.0, value) * 100.0));
    std::string fraction = std::to_string(hundredths % 100);
    if (fraction.size() < 2)
        fraction.insert(0, 1, '0');
    return std::to_string(hundredths / 100) + "." + fraction;
}

/** The display label of a clip: its track and its time span, for example "Track 2 2.00-8.00s". */
std::string placementLabel(const ControlPlacementRef& ref)
{
    return "Track " + std::to_string(ref.trackId + 1) + " " + fixed2(ref.placement.timelineStartSeconds) + "-"
           + fixed2(ref.placement.timelineEndSeconds()) + "s";
}

JsonValue placementRef(const std::string& placementId)
{
    auto ref = JsonValue::object();
    ref.appendMember("placementId", JsonValue::string(placementId));
    return ref;
}

JsonValue contentRef(const std::string& contentId)
{
    auto ref = JsonValue::object();
    ref.appendMember("contentId", JsonValue::string(contentId));
    return ref;
}

JsonValue trackRef(int trackId)
{
    auto ref = JsonValue::object();
    ref.appendMember("trackId", JsonValue::integer(trackId));
    return ref;
}

JsonValue trackLabel(int trackId)
{
    return JsonValue::string("Track " + std::to_string(trackId + 1));
}

// ---- Old arrangement write derivations ---------------------------------------------------------------

/** The whole live placement table in live order (old controlLivePlacements). */
std::vector<ControlPlacementRef> livePlacements(ControlOpContext& context)
{
    std::vector<ControlPlacementRef> out;
    const auto* arrangement = context.processor().getStandaloneArrangement();
    if (arrangement == nullptr)
        return out;
    for (int trackId = 0; trackId < arrangement->getNumTracks(); ++trackId) {
        const int count = arrangement->getNumPlacements(trackId);
        for (int index = 0; index < count; ++index) {
            ControlPlacementRef ref;
            if (!arrangement->getPlacementByIndex(trackId, index, ref.placement) || ref.placement.isRetired)
                continue;
            ref.trackId = trackId;
            ref.placementId = controlPlacementId(context, ref.placement.placementId);
            out.push_back(std::move(ref));
        }
    }
    return out;
}

template <typename Placements>
auto findIn(Placements& placements, std::uint64_t placementId) -> decltype(&placements.front())
{
    for (auto& ref : placements)
        if (ref.placement.placementId == placementId)
            return &ref;
    return nullptr;
}

/** Records one change of entity placement for every clip that is in both lists and differs,
    in the order of after, and touches it so that the result reports its geometryHash. */
void describeChanges(OldEnvelope& envelope, const std::vector<ControlPlacementRef>& before,
                     const std::vector<ControlPlacementRef>& after)
{
    for (const auto& now : after) {
        const auto* was = findIn(before, now.placement.placementId);
        if (was == nullptr)
            continue;
        auto fields = controlPlacementChangeFields(*was, now);
        if (fields.size() == 0)
            continue;
        envelope.addChange("placement", placementRef(now.placementId), JsonValue::string(placementLabel(now)),
                           std::move(fields));
        envelope.touchPlacement(now.placement.placementId);
    }
}

/** Records a new clip of the arrangement in created and touches it; its label once it is found. */
std::string addCreatedClip(OldEnvelope& envelope, const std::vector<ControlPlacementRef>& placements,
                           std::uint64_t placementId)
{
    const auto* ref = findIn(placements, placementId);
    if (ref == nullptr)
        return {};
    const auto label = placementLabel(*ref);
    envelope.addCreated("placement", placementRef(ref->placementId), JsonValue::string(label));
    envelope.touchPlacement(placementId);
    return label;
}

bool overlapsOnTrack(const ControlPlacementRef& a, const ControlPlacementRef& b)
{
    return a.trackId == b.trackId && a.placement.placementId != b.placement.placementId
           && std::min(a.placement.timelineEndSeconds(), b.placement.timelineEndSeconds())
                      - std::max(a.placement.timelineStartSeconds, b.placement.timelineStartSeconds)
                  > TimeCoordinate::kSecondsPerRenderSample;
}

/** OVERLAPS_CLIP for every clip of ids that overlaps another clip on its track in placements; data.overlaps lists the
    clips it overlaps (placementIds). */
void warnOverlaps(OldEnvelope& envelope, const std::vector<ControlPlacementRef>& placements,
                  const std::vector<std::uint64_t>& ids)
{
    for (const auto id : ids) {
        const auto* ref = findIn(placements, id);
        if (ref == nullptr)
            continue;
        auto overlapped = JsonValue::array();
        for (const auto& other : placements)
            if (overlapsOnTrack(*ref, other))
                overlapped.append(JsonValue::string(other.placementId));
        if (overlapped.size() == 0)
            continue;
        auto data = JsonValue::object();
        data.appendMember("overlaps", std::move(overlapped));
        envelope.addWarning("OVERLAPS_CLIP", placementRef(ref->placementId), std::move(data));
    }
}

/** The old touched-placement token scan: every live placement, in live order, whose id the write touched. */
JsonValue placementTokens(ControlOpContext& context, const std::vector<std::uint64_t>& touchedPlacements)
{
    const auto placements = livePlacements(context);
    auto tokenPlacements = JsonValue::array();
    for (const auto& placement : placements) {
        if (std::find(touchedPlacements.begin(), touchedPlacements.end(), placement.placement.placementId)
            == touchedPlacements.end())
            continue;
        auto entry = JsonValue::object();
        entry.appendMember("placementId", JsonValue::string(placement.placementId));
        entry.appendMember("geometryHash", JsonValue::string(controlGeometryHash(placement)));
        tokenPlacements.append(std::move(entry));
    }
    return tokenPlacements;
}

// ---- Old track write derivations ---------------------------------------------------------------------

void addField(JsonValue& fields, const char* name, JsonValue before, JsonValue after, const char* unit)
{
    if (toJsonString(before) == toJsonString(after))
        return;
    fields.appendMember(name, controlFieldJson(std::move(before), std::move(after), unit));
}

JsonValue volumeDbJson(double linear)
{
    const auto db = controlLinearToDb(linear);
    return db ? controlJsonNumber(*db, 3) : JsonValue();
}

/** The members of a track that differ between two captures, including audible, which
    follows the solo flags of the other tracks; withAudible false leaves it out. */
JsonValue trackFields(const ControlTrackState& was, const ControlTrackState& now, bool withAudible = true)
{
    auto fields = JsonValue::object();
    addField(fields, "muted", JsonValue::boolean(was.muted), JsonValue::boolean(now.muted), nullptr);
    addField(fields, "solo", JsonValue::boolean(was.solo), JsonValue::boolean(now.solo), nullptr);
    addField(fields, "volumeDb", volumeDbJson(was.volumeLinear), volumeDbJson(now.volumeLinear), "db");
    addField(fields, "volumeLinear", controlJsonNumber(was.volumeLinear, 6), controlJsonNumber(now.volumeLinear, 6),
             "linear");
    addField(fields, "colour", JsonValue::string(controlColourText(was.colourRgb)),
             JsonValue::string(controlColourText(now.colourRgb)), nullptr);
    addField(fields, "visible", JsonValue::boolean(was.visible), JsonValue::boolean(now.visible), nullptr);
    if (withAudible)
        addField(fields, "audible", JsonValue::boolean(was.audible), JsonValue::boolean(now.audible), nullptr);
    return fields;
}

/** Every slot in order, with visibility from the first visibleCount slots and audibility from the solo flags. */
std::vector<ControlTrackState> captureTracks(ControlOpContext& context, int visibleCount)
{
    std::vector<ControlTrackState> tracks;
    const auto* arrangement = context.processor().getStandaloneArrangement();
    if (arrangement == nullptr)
        return tracks;
    bool anySolo = false;
    for (int trackId = 0; trackId < arrangement->getNumTracks(); ++trackId)
        anySolo = anySolo || arrangement->isTrackSolo(trackId);
    for (int trackId = 0; trackId < arrangement->getNumTracks(); ++trackId) {
        ControlTrackState track;
        track.trackId = trackId;
        track.muted = arrangement->isTrackMuted(trackId);
        track.solo = arrangement->isTrackSolo(trackId);
        track.volumeLinear = std::max(0.0, static_cast<double>(arrangement->getTrackVolume(trackId)));
        track.colourRgb = arrangement->getTrackColour(trackId).getARGB() & 0xffffffu;
        track.visible = trackId < visibleCount;
        // As project.get reports it: a track is audible unless it is muted, or another track solos and it does not.
        track.audible = !track.muted && (track.solo || !anySolo);
        tracks.push_back(track);
    }
    return tracks;
}

/** Records one change of entity track for every track whose members differ between the captures, in track order.
    audible is listed for the tracks that are shown and those the call named (named): soloing a track changes what
    every other track plays, but a hidden track that the call did not name is not the client's business. */
void describeTracks(const std::vector<ControlTrackState>& before, const std::vector<ControlTrackState>& after,
                    OldEnvelope& envelope, const std::set<int>& named = {})
{
    const auto count = std::min(before.size(), after.size());
    for (std::size_t i = 0; i < count; ++i) {
        const bool withAudible = after[i].visible || named.count(after[i].trackId) != 0;
        auto fields = trackFields(before[i], after[i], withAudible);
        if (fields.size() != 0)
            envelope.addChange("track", trackRef(after[i].trackId), trackLabel(after[i].trackId), std::move(fields));
    }
}

/** The members of a track that the revert recipe of a track.set sets back. */
JsonValue revertSetting(const ControlTrackState& was, const ControlTrackState& now)
{
    auto setting = JsonValue::object();
    setting.appendMember("trackId", JsonValue::integer(was.trackId));
    if (was.muted != now.muted)
        setting.appendMember("muted", JsonValue::boolean(was.muted));
    if (was.solo != now.solo)
        setting.appendMember("solo", JsonValue::boolean(was.solo));
    if (was.volumeLinear != now.volumeLinear) {
        // The gain in dB, from which the same float comes back; silence has no dB and is set linearly.
        const auto db = controlLinearToDb(was.volumeLinear);
        if (db)
            setting.appendMember("volumeDb", controlJsonNumber(*db, 6));
        else
            setting.appendMember("volumeLinear", controlJsonNumber(0.0, 6));
    }
    if (was.colourRgb != now.colourRgb)
        setting.appendMember("colour", JsonValue::string(controlColourText(was.colourRgb)));
    return setting;
}

} // namespace OpenTune::ControlOracle
