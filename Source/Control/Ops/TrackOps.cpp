// SPDX-License-Identifier: AGPL-3.0-or-later
#include "TrackOps.h"

#include "EditSupport.h"
#include "OpsSupport.h"
#include "TrackSupport.h"
#include "WriteEnvelope.h"

#include "Standalone/StandaloneUiControl.h"
#include "PluginProcessor.h"
#include "Utils/TrackConstants.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>

namespace OpenTune {

namespace {

/** Longest list of tracks the schema allows in one track.set. */
constexpr std::size_t kMaxTracksPerSet = 64;

/** Adds {before, after, unit} to fields when the values differ. */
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

/** Records one change of entity track when its members differ, in the order the caller lists the tracks.
    audible is listed for the tracks that are shown and those the call named. */
void addTrackChange(ControlWriteEnvelope& envelope, const ControlTrackState& was, const ControlTrackState& now,
                    bool withAudible)
{
    auto fields = trackFields(was, now, withAudible);
    if (fields.size() != 0)
        envelope.addChange("track", controlTrackRef(now.trackId), controlTrackLabel(now.trackId), std::move(fields));
}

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

/** The number of track slots the arrangement shows after the editor was told, read back from the bridge. */
int shownTracks(ControlOpContext& context)
{
    bool derived = false;
    return controlVisibleTrackCount(context, derived);
}

Error trackCommandError(ControlTrackCommandResult result)
{
    switch (result) {
        case ControlTrackCommandResult::InvalidTrack:
            return controlOpError("NOT_FOUND", "track_not_found", "the track slot does not exist");
        case ControlTrackCommandResult::HiddenTrack:
            return controlOpError("INVALID_ARGUMENT", "track_hidden", "the command needs a shown track");
        case ControlTrackCommandResult::TrackLimit:
            return controlOpError("INVALID_ARGUMENT", "track_limit", "the command exceeds the available track slots");
        case ControlTrackCommandResult::TargetOccupied:
            return controlOpError("INVALID_ARGUMENT", "target_track_occupied", "the first hidden track already holds clips");
        case ControlTrackCommandResult::LastTrack:
            return controlOpError("INVALID_ARGUMENT", "last_track", "the only shown track cannot be deleted");
        default:
            return controlOpError("INTERNAL", "", "the editor could not complete the track command");
    }
}

// ---- track.set ------------------------------------------------------------------------------------

struct TrackSetting
{
    int trackId = 0;
    std::optional<bool> muted;
    std::optional<bool> solo;
    std::optional<double> volumeDb;
    std::optional<double> volumeLinear;
    std::optional<std::uint32_t> colourRgb;
};

struct SetParams
{
    std::vector<TrackSetting> tracks;
};

bool parseColour(const JsonValue* value, std::uint32_t& out)
{
    if (value == nullptr || !value->isString() || value->text().size() != 7 || value->text()[0] != '#')
        return false;
    std::uint32_t rgb = 0;
    for (std::size_t i = 1; i < 7; ++i) {
        const char c = value->text()[i];
        std::uint32_t digit = 0;
        if (c >= '0' && c <= '9')
            digit = static_cast<std::uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f')
            digit = static_cast<std::uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            digit = static_cast<std::uint32_t>(c - 'A' + 10);
        else
            return false;
        rgb = rgb * 16 + digit;
    }
    out = rgb;
    return true;
}

/** The trackId member: an integer of 0 or more. */
bool readTrackId(ControlParamReader& reader, int& out)
{
    const JsonValue* value = reader.member("trackId");
    if (value == nullptr || !value->isNumber() || std::floor(value->asDouble()) != value->asDouble()
        || value->asDouble() < 0.0)
        return reader.fail("trackId is required and must be a non-negative integer");
    // A position beyond the slots is a NOT_FOUND of the run; the largest int keeps the conversion defined.
    out = static_cast<int>(std::min(value->asDouble(), 1.0e6));
    return true;
}

bool readBoolean(ControlParamReader& reader, const char* name, std::optional<bool>& out)
{
    const JsonValue* value = reader.member(name);
    if (value == nullptr)
        return true;
    if (!value->isBoolean())
        return reader.fail(std::string(name) + " must be a boolean");
    out = value->asBoolean();
    return true;
}

/** A track setting: closed, at least one member besides trackId, and not both
    volumeDb and volumeLinear. */
bool parseTrackSetting(const JsonValue& item, TrackSetting& out, std::string& why)
{
    if (!item.isObject()) {
        why = "tracks must hold objects";
        return false;
    }
    ControlParamReader reader(item);
    std::optional<double> db;
    std::optional<double> linear;
    if (!reader.onlyMembers({"trackId", "muted", "solo", "volumeDb", "volumeLinear", "colour"})
        || !readTrackId(reader, out.trackId) || !readBoolean(reader, "muted", out.muted)
        || !readBoolean(reader, "solo", out.solo)
        || !reader.optionalNumber("volumeDb", -std::numeric_limits<double>::max(), std::numeric_limits<double>::max(),
                                  db)
        || !reader.optionalNumber("volumeLinear", 0.0, std::numeric_limits<double>::max(), linear)) {
        why = reader.why();
        return false;
    }
    if (item.size() < 2 || (db && linear)) {
        why = "a track setting needs a member besides trackId, and at most one of volumeDb and volumeLinear";
        return false;
    }
    out.volumeDb = db;
    out.volumeLinear = linear;
    if (const JsonValue* colour = reader.member("colour")) {
        std::uint32_t rgb = 0;
        if (!parseColour(colour, rgb)) {
            why = "colour must be #RRGGBB";
            return false;
        }
        out.colourRgb = rgb;
    }
    return true;
}

bool parseSet(const JsonValue& params, SetParams& out, std::string& why)
{
    ControlParamReader reader(params);
    const JsonValue* tracks = reader.member("tracks");
    if (!reader.onlyMembers({"tracks"}) || tracks == nullptr || !tracks->isArray() || tracks->size() == 0
        || tracks->size() > kMaxTracksPerSet) {
        why = reader.why().empty() ? "tracks must be a list of 1 to 64 track settings" : reader.why();
        return false;
    }
    for (std::size_t i = 0; i < tracks->size(); ++i) {
        TrackSetting setting;
        if (!parseTrackSetting(tracks->at(i), setting, why))
            return false;
        out.tracks.push_back(setting);
    }
    return true;
}

/** The requested linear volume and original wire value for a track setting. */
struct RequestedVolume
{
    double linear = 1.0;
    const char* field = "";
    double requested = 0.0;
};

RequestedVolume requestedVolume(const TrackSetting& setting)
{
    RequestedVolume volume;
    if (setting.volumeDb) {
        volume.field = "volumeDb";
        volume.requested = *setting.volumeDb;
        volume.linear = std::pow(10.0, *setting.volumeDb / 20.0);
    } else {
        volume.field = "volumeLinear";
        volume.requested = *setting.volumeLinear;
        volume.linear = *setting.volumeLinear;
    }
    return volume;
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

Result<JsonValue> runSet(ControlOpContext& context, const SetParams& params)
{
    // The handles first, then the busy state, then the validation of the list itself.
    for (const auto& setting : params.tracks)
        if (auto unknown = controlCheckTrackSlot(context, setting.trackId))
            return *unknown;
    if (auto busy = controlCheckBusy(context))
        return *busy;
    std::set<int> named;
    for (const auto& setting : params.tracks)
        if (!named.insert(setting.trackId).second)
            return controlOpError("INVALID_ARGUMENT", "duplicate_track", "a track is named more than once");

    auto* arrangement = context.processor().getStandaloneArrangement();
    auto* bridge = context.bridge();
    if (bridge == nullptr)
        return controlOpError("UNSUPPORTED", "no_editor_window", "track commands run through the editor");
    ControlWriteEnvelope envelope(context);
    envelope.watchTrackState(controlTrackStateVersion(context));
    const int visible = shownTracks(context);
    const int slotCount = controlTrackSlotCount(context);
    const bool anySoloBefore = controlAnyTrackSolo(context);

    // Each setting addresses a track of its own and changes only that track's mixing members, so the
    // track's state just before its own setting is its state before the call.
    std::map<int, ControlTrackState> namedBefore;
    for (const auto& setting : params.tracks) {
        std::optional<double> volumeLinear;
        std::optional<RequestedVolume> requested;
        if (setting.volumeDb || setting.volumeLinear) {
            requested = requestedVolume(setting);
            volumeLinear = requested->linear;
        }
        namedBefore.emplace(setting.trackId, controlCaptureTrack(context, setting.trackId, visible, anySoloBefore));
        if (!bridge->setTrackMix(setting.trackId, setting.muted, setting.solo, volumeLinear, setting.colourRgb))
            return controlOpError("INTERNAL", "", "the editor did not apply the track settings");

        if (requested && requested->linear > static_cast<double>(kMaxTrackVolumeLinear)) {
            const auto appliedLinear = arrangement->getTrackVolume(setting.trackId);
            auto data = JsonValue::object();
            data.appendMember("field", JsonValue::string(requested->field));
            data.appendMember("requested", controlJsonNumber(requested->requested, 6));
            const auto applied = setting.volumeDb
                ? controlLinearToDb(appliedLinear)
                : std::optional<double>(appliedLinear);
            data.appendMember("applied", applied ? controlJsonNumber(*applied, 6) : JsonValue());
            envelope.addWarning("CLAMPED", controlTrackRef(setting.trackId), std::move(data));
        }
    }
    const bool anySoloAfter = controlAnyTrackSolo(context);

    // The tracks the call named whose own settings changed: what a revert sets back.
    auto revertTracks = JsonValue::array();
    bool changed = false;
    for (int trackId = 0; trackId < slotCount; ++trackId) {
        const auto now = controlCaptureTrack(context, trackId, visible, anySoloAfter);
        if (named.count(trackId) != 0) {
            const auto& was = namedBefore.at(trackId);
            auto fields = trackFields(was, now, true);
            if (fields.size() != 0) {
                changed = true;
                envelope.addChange("track", controlTrackRef(trackId), controlTrackLabel(trackId),
                                   std::move(fields));
            }
            auto setting = revertSetting(was, now);
            if (setting.size() > 1)
                revertTracks.append(std::move(setting));
        } else {
            // A track the call did not name keeps its mix; only its audibility can follow the solo flags.
            auto was = now;
            was.audible = !now.muted && (now.solo || !anySoloBefore);
            if (was.audible != now.audible) {
                changed = true;
                if (now.visible)
                    envelope.addChange("track", controlTrackRef(trackId), controlTrackLabel(trackId),
                                       trackFields(was, now, true));
            }
        }
    }
    if (changed) {
        auto revert = JsonValue::object();
        revert.appendMember("tracks", std::move(revertTracks));
        envelope.setNotUndoable("ui_parity", controlRevertRecipe("track.set", std::move(revert)));
    }
    return envelope.committed(context);
}

// ---- track.add ------------------------------------------------------------------------------------

struct AddParams
{
    int count = 1;
};

bool parseAdd(const JsonValue& params, AddParams& out, std::string& why)
{
    ControlParamReader reader(params);
    std::optional<std::int64_t> count;
    if (!reader.onlyMembers({"count"}) || !reader.optionalInteger("count", 1, 64, count)) {
        why = reader.why();
        return false;
    }
    out.count = count ? static_cast<int>(*count) : 1;
    return true;
}

Result<JsonValue> runAdd(ControlOpContext& context, const AddParams& params)
{
    if (auto busy = controlCheckBusy(context))
        return *busy;
    const auto visible = controlEditorVisibleTrackCount(context);
    if (!visible.ok())
        return visible.error();
    ControlWriteEnvelope envelope(context);
    envelope.watchTrackState(controlTrackStateVersion(context));
    auto* bridge = context.bridge();
    const auto command = bridge->addTracks(params.count);
    if (command != ControlTrackCommandResult::Applied)
        return trackCommandError(command);
    // Showing more slots changes only the visible member of the tracks that are shown now.
    const int afterVisible = shownTracks(context);
    const bool anySolo = controlAnyTrackSolo(context);
    const int slotCount = controlTrackSlotCount(context);
    for (int trackId = 0; trackId < slotCount; ++trackId) {
        const auto now = controlCaptureTrack(context, trackId, afterVisible, anySolo);
        auto was = now;
        was.visible = trackId < visible.value();
        addTrackChange(envelope, was, now, now.visible);
    }
    envelope.setNotUndoable("no_upstream_undo");
    envelope.addWarning("IRREVERSIBLE", controlTrackRef(visible.value()));
    auto result = envelope.committed(context);
    auto counts = JsonValue::object();
    counts.appendMember("before", JsonValue::integer(visible.value()));
    counts.appendMember("after", JsonValue::integer(shownTracks(context)));
    result.appendMember("visibleTrackCount", std::move(counts));
    return result;
}

// ---- track.duplicate ------------------------------------------------------------------------------

struct DuplicateParams
{
    int trackId = 0;
    bool share = false;
};

bool parseDuplicate(const JsonValue& params, DuplicateParams& out, std::string& why)
{
    ControlParamReader reader(params);
    if (!reader.onlyMembers({"trackId", "mode"}) || !readTrackId(reader, out.trackId)) {
        why = reader.why();
        return false;
    }
    if (const JsonValue* mode = reader.member("mode")) {
        if (!mode->isString() || (mode->text() != "clone" && mode->text() != "share")) {
            why = "mode must be clone or share";
            return false;
        }
        out.share = mode->text() == "share";
    }
    return true;
}

Result<JsonValue> runDuplicate(ControlOpContext& context, const DuplicateParams& params)
{
    if (auto unknown = controlCheckTrackSlot(context, params.trackId))
        return *unknown;
    if (auto busy = controlCheckBusy(context))
        return *busy;
    const auto visible = controlEditorVisibleTrackCount(context);
    if (!visible.ok())
        return visible.error();
    const int target = visible.value();

    auto* bridge = context.bridge();
    const auto sources = controlTrackPlacements(context, params.trackId);

    ControlWriteEnvelope envelope(context);
    envelope.watchArrangement(controlArrangementRevision(context));
    envelope.watchTrackState(controlTrackStateVersion(context));
    const int visibleBefore = visible.value();
    const bool anySoloBefore = controlAnyTrackSolo(context);
    const auto targetBefore = controlCaptureTrack(context, target, visibleBefore, anySoloBefore);

    const auto command = bridge->duplicateTrack(params.trackId, params.share);
    if (command != ControlTrackCommandResult::Applied) {
        if (command != ControlTrackCommandResult::Failed)
            return trackCommandError(command);
        const auto visibleAfter = shownTracks(context);
        const auto targetAfter = controlTrackPlacements(context, target);
        if (visibleAfter != visible.value() || !targetAfter.empty()) {
            return controlOpErrorAfterChange("INTERNAL", "",
                                             "the editor partially duplicated the track; read the project again");
        }
        return controlOpError("INTERNAL", "", "the editor did not duplicate the track");
    }

    const auto targetPlacements = controlTrackPlacements(context, target);
    std::vector<std::pair<std::string, std::string>> copies;
    copies.reserve(targetPlacements.size());
    for (std::size_t i = 0; i < targetPlacements.size(); ++i) {
        const auto& placement = targetPlacements[i];
        copies.emplace_back(sources[i].placementId, placement.placementId);
    }

    // The result: the new track's members, the new clips and, with mode clone, their contents.
    const int afterVisible = shownTracks(context);
    const bool anySoloAfter = controlAnyTrackSolo(context);
    const int slotCount = controlTrackSlotCount(context);
    for (int trackId = 0; trackId < slotCount; ++trackId) {
        const auto now = controlCaptureTrack(context, trackId, afterVisible, anySoloAfter);
        ControlTrackState was;
        if (trackId == target) {
            was = targetBefore;
        } else {
            was = now;
            was.visible = trackId < visibleBefore;
            was.audible = !now.muted && (now.solo || !anySoloBefore);
        }
        addTrackChange(envelope, was, now, now.visible);
    }
    for (const auto& placement : targetPlacements) {
        envelope.addCreated("placement", placementRef(placement.placementId),
                            JsonValue::string(placementLabel(placement)));
        envelope.touchPlacement(placement);
        if (!params.share) {
            const auto contentId = controlContentId(context, placement.placement.contentKey);
            envelope.addCreated("content", contentRef(contentId),
                                JsonValue::string("Content of " + placementLabel(placement)));
            if (const auto content = controlLiveSnapshot(context, placement.placement.contentKey))
                envelope.contentChanged(std::nullopt, controlContentVersions(contentId, *content), true);
        }
    }

    if (!copies.empty()) {
        auto from = JsonValue::array();
        auto to = JsonValue::array();
        for (const auto& [source, copy] : copies) {
            from.append(placementRef(source));
            to.append(placementRef(copy));
        }
        auto entry = JsonValue::object();
        entry.appendMember("entity", JsonValue::string("placement"));
        entry.appendMember("relation", JsonValue::string("copy"));
        entry.appendMember("from", std::move(from));
        entry.appendMember("to", std::move(to));
        envelope.addIdMapEntry(std::move(entry));
        if (params.share)
            envelope.addWarning("SHARED_CONTENT", controlTrackRef(target));
    }
    // No undo entry, as in the UI; deleting the new track takes the copy back, which needs the end user's consent.
    auto revertParams = JsonValue::object();
    revertParams.appendMember("trackId", JsonValue::integer(target));
    revertParams.appendMember("expectedArrangementRevision", JsonValue::string(controlArrangementRevision(context)));
    envelope.setNotUndoable("ui_parity", controlRevertRecipe("track.delete", std::move(revertParams), true));
    auto result = envelope.committed(context);
    result.appendMember("newTrackId", JsonValue::integer(target));
    return result;
}

// ---- track.delete ---------------------------------------------------------------------------------

struct DeleteParams
{
    int trackId = 0;
    std::string expectedArrangementRevision;
    bool confirm = false;
};

bool parseDelete(const JsonValue& params, DeleteParams& out, std::string& why)
{
    ControlParamReader reader(params);
    std::optional<std::string> expected;
    std::optional<bool> confirm;
    if (!reader.onlyMembers({"trackId", "expectedArrangementRevision", "confirm"}) || !readTrackId(reader, out.trackId)
        || !controlReadRevisionToken(reader, "expectedArrangementRevision", expected) || !expected
        || !readBoolean(reader, "confirm", confirm)) {
        why = reader.why().empty() ? "expectedArrangementRevision is required" : reader.why();
        return false;
    }
    out.expectedArrangementRevision = *expected;
    out.confirm = confirm.value_or(false);
    return true;
}

Result<JsonValue> runDelete(ControlOpContext& context, const DeleteParams& params)
{
    if (auto unknown = controlCheckTrackSlot(context, params.trackId))
        return *unknown;
    if (auto busy = controlCheckBusy(context))
        return *busy;
    if (controlArrangementRevision(context) != params.expectedArrangementRevision)
        return controlOpError("REVISION_CONFLICT", "arrangement_changed",
                              "the arrangement differs from expectedArrangementRevision; read it again");
    const auto visibleResult = controlEditorVisibleTrackCount(context);
    if (!visibleResult.ok())
        return visibleResult.error();
    const int visible = visibleResult.value();
    if (!params.confirm)
        return controlOpError("INVALID_ARGUMENT", "confirm_required",
                              "deleting a track cannot be undone; the end user must agree, and confirm must be true");

    auto* bridge = context.bridge();

    ControlWriteEnvelope envelope(context);
    envelope.watchArrangement(params.expectedArrangementRevision);
    envelope.watchTrackState(controlTrackStateVersion(context));
    const auto removed = controlTrackPlacements(context, params.trackId);
    std::vector<std::pair<ContentKey, ControlContentVersions>> removedVersions;
    for (const auto& ref : removed) {
        const auto key = ref.placement.contentKey;
        if (std::none_of(removedVersions.begin(), removedVersions.end(),
                         [&key](const auto& entry) { return entry.first == key; }))
            if (const auto content = controlLiveSnapshot(context, key))
                removedVersions.emplace_back(key, controlContentVersions(controlContentId(context, key), *content));
    }

    const auto command = bridge->deleteTrack(params.trackId);
    if (command != ControlTrackCommandResult::Applied)
        return trackCommandError(command);

    // The processor retires content when its final active placement leaves the arrangement, so a content of a
    // removed clip is still shown exactly while its live snapshot remains.
    std::vector<ContentKey> leftProject;
    for (const auto& ref : removed)
        if (controlLiveSnapshot(context, ref.placement.contentKey) == nullptr
            && std::find(leftProject.begin(), leftProject.end(), ref.placement.contentKey) == leftProject.end())
            leftProject.push_back(ref.placement.contentKey);

    // Removed: the clips, then the contents that left with them.
    for (const auto& ref : removed)
        envelope.addRemoved("placement", placementRef(ref.placementId), JsonValue::string(placementLabel(ref)));
    for (const auto& key : leftProject) {
        const auto found = std::find_if(removed.begin(), removed.end(), [&key](const ControlPlacementRef& ref) {
            return ref.placement.contentKey == key;
        });
        envelope.addRemoved("content", contentRef(controlContentId(context, key)),
                            JsonValue::string("Content of " + placementLabel(*found)));
        if (const auto before = std::find_if(removedVersions.begin(), removedVersions.end(),
                                            [&key](const auto& entry) { return entry.first == key; });
            before != removedVersions.end())
            envelope.contentChanged(before->second, std::nullopt, false);
    }
    // Changed: every clip that moved to another track — the shown tracks after the deleted one shifted down.
    for (int trackId = params.trackId; trackId < visible - 1; ++trackId) {
        for (const auto& now : controlTrackPlacements(context, trackId)) {
            auto fields = JsonValue::object();
            addField(fields, "trackId", JsonValue::integer(trackId + 1), JsonValue::integer(trackId), nullptr);
            envelope.addChange("placement", placementRef(now.placementId), JsonValue::string(placementLabel(now)),
                               std::move(fields));
            envelope.touchPlacement(now);
        }
    }

    // trackIdMap: the deleted track, and every later shown track. removeTrackAndShift() moves only the shown tracks
    // after the deleted one down; the hidden slots keep their position, their clips and their mix.
    auto trackIdMap = JsonValue::array();
    const auto mapEntry = [](int from, JsonValue to) {
        auto entry = JsonValue::object();
        entry.appendMember("before", JsonValue::integer(from));
        entry.appendMember("after", std::move(to));
        return entry;
    };
    trackIdMap.append(mapEntry(params.trackId, JsonValue()));
    for (int trackId = params.trackId + 1; trackId < visible; ++trackId)
        trackIdMap.append(mapEntry(trackId, JsonValue::integer(trackId - 1)));

    // No undo and no revert: OpenTune has no way to bring the track back.
    envelope.addWarning("IRREVERSIBLE", controlTrackRef(params.trackId));
    envelope.setNotUndoable("no_upstream_undo");
    auto result = envelope.committed(context);
    result.appendMember("trackIdMap", std::move(trackIdMap));
    return result;
}

} // namespace

void registerTrackOps(ControlMethodTable& table)
{
    table.add(controlWriteMethod<SetParams>("track.set", {"tracks.v1"}, parseSet, runSet));
    table.add(controlWriteMethod<AddParams>("track.add", {"tracks.v1"}, parseAdd, runAdd));
    table.add(controlWriteMethod<DuplicateParams>("track.duplicate", {"tracks.v1"}, parseDuplicate, runDuplicate));
    table.add(controlWriteMethod<DeleteParams>("track.delete", {"tracks.v1"}, parseDelete, runDelete));
}

} // namespace OpenTune
