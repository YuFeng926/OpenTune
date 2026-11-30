// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ImportOps.h"

#include "OpsSupport.h"
#include "WriteEnvelope.h"

#include "Control/ControlJobs.h"
#include "Control/ControlPathPolicy.h"
#include "Standalone/StandaloneUiControl.h"
#include "PluginProcessor.h"
#include "Standalone/StandaloneMediaOperations.h"
#include "Utils/AppPreferences.h"
#include "Utils/TimeCoordinate.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace OpenTune {

namespace {

constexpr std::size_t kMaxItems = 64;
constexpr std::size_t kMaxPathCodePoints = 4096;
constexpr std::size_t kMaxKeyLength = 128;
/** Upper bound of startTimelineSec that this build accepts (about 115 days of timeline): a boundary of the
    params schema (§5.4). Where a clip lands is planImport's decision. */
constexpr double kMaxTimelineSec = 1.0e7;

using StandaloneMediaOperations::ImportLayout;
using StandaloneMediaOperations::ImportRequest;

const char* layoutName(ImportLayout layout)
{
    switch (layout) {
        case ImportLayout::Single:
            return "single";
        case ImportLayout::Sequential:
            return "sequential";
        case ImportLayout::SeparateTracks:
            return "separateTracks";
    }
    return "single";
}

// ---- Params ---------------------------------------------------------------------------------------

struct ImportParams
{
    std::vector<std::string> paths;
    std::string idempotencyKey;
    ImportLayout layout = ImportLayout::Single;
    std::optional<int> trackId;
    bool newTrack = false;
    std::optional<double> startTimelineSec;
    bool generateNotes = false;
    bool focus = true;

    /** The params other than idempotencyKey after defaults, as one string: equal strings mean equal
        params. Numbers compare by value. */
    std::string digest() const
    {
        auto json = JsonValue::object();
        auto items = JsonValue::array();
        for (const auto& path : paths)
            items.append(JsonValue::string(path));
        json.appendMember("items", std::move(items));
        json.appendMember("layout", JsonValue::string(layoutName(layout)));
        json.appendMember("trackId", trackId ? JsonValue::integer(*trackId) : JsonValue());
        json.appendMember("newTrack", JsonValue::boolean(newTrack));
        json.appendMember("startTimelineSec", startTimelineSec ? controlJsonNumber(*startTimelineSec, 9) : JsonValue());
        json.appendMember("generateNotes", JsonValue::boolean(generateNotes));
        json.appendMember("focus", JsonValue::boolean(focus));
        return toJsonString(json);
    }
};

bool optionalBoolean(ControlParamReader& reader, std::string_view name, bool& out)
{
    const JsonValue* value = reader.member(name);
    if (value == nullptr)
        return true;
    if (!value->isBoolean())
        return reader.fail(std::string(name) + " must be a boolean");
    out = value->asBoolean();
    return true;
}

bool readItems(ControlParamReader& reader, std::vector<std::string>& out)
{
    const JsonValue* items = reader.member("items");
    if (items == nullptr)
        return reader.fail("items is required");
    if (!items->isArray() || items->size() < 1 || items->size() > kMaxItems)
        return reader.fail("items must be an array of 1 to 64 items");
    for (std::size_t i = 0; i < items->size(); ++i) {
        const auto& item = items->at(i);
        const JsonValue* path = item.isObject() ? item.find("path") : nullptr;
        if (path == nullptr || item.size() != 1)
            return reader.fail("every item must be an object with exactly the member path");
        if (!path->isString() || path->text().empty() || utf8CodePointCount(path->text()) > kMaxPathCodePoints)
            return reader.fail("path must be a string of 1 to 4096 characters");
        out.push_back(path->text());
    }
    return true;
}

bool readLayout(ControlParamReader& reader, ImportLayout& out)
{
    const JsonValue* layout = reader.member("layout");
    if (layout == nullptr)
        return reader.fail("layout is required");
    for (const auto candidate : {ImportLayout::Single, ImportLayout::Sequential, ImportLayout::SeparateTracks})
        if (layout->isString() && layout->text() == layoutName(candidate)) {
            out = candidate;
            return true;
        }
    return reader.fail("layout must be single, sequential or separateTracks");
}

bool readKey(ControlParamReader& reader, std::string& out)
{
    const JsonValue* key = reader.member("idempotencyKey");
    if (key == nullptr)
        return true;
    if (!key->isString() || key->text().empty() || key->text().size() > kMaxKeyLength)
        return reader.fail("idempotencyKey must be a string of 1 to 128 characters");
    for (const char c : key->text())
        if (c < 0x21 || c > 0x7e)
            return reader.fail("idempotencyKey must be printable ASCII without spaces");
    out = key->text();
    return true;
}

/** Parses import.start params on the connection thread. Paths are checked on the message thread: the
    accepted path form here, the file's existence and every import rule on the message thread. */
bool parseImport(const JsonValue& params, ImportParams& out, std::string& why)
{
    ControlParamReader reader(params);
    std::optional<std::int64_t> trackId;
    const bool ok =
        reader.onlyMembers(
            {"items", "idempotencyKey", "layout", "trackId", "newTrack", "startTimelineSec", "generateNotes", "focus"})
        && readItems(reader, out.paths) && readLayout(reader, out.layout) && readKey(reader, out.idempotencyKey)
        && reader.optionalInteger("trackId", 0, std::numeric_limits<int>::max(), trackId)
        && optionalBoolean(reader, "newTrack", out.newTrack)
        && reader.optionalNumber("startTimelineSec", 0.0, kMaxTimelineSec, out.startTimelineSec)
        && optionalBoolean(reader, "generateNotes", out.generateNotes) && optionalBoolean(reader, "focus", out.focus);
    if (ok && out.layout == ImportLayout::Single && out.paths.size() > 1)
        reader.fail("layout single imports exactly one item");
    if (ok && reader.member("trackId") != nullptr && reader.member("newTrack") != nullptr)
        reader.fail("trackId and newTrack cannot be given together");
    if (!reader.why().empty()) {
        why = reader.why();
        return false;
    }
    if (trackId)
        out.trackId = static_cast<int>(*trackId);
    return true;
}

juce::File fileOf(const std::string& path)
{
    return juce::File(juce::String::fromUTF8(path.c_str()));
}

/** The product request of the params: the protocol fields as they are, plus the editor's current
    note-generation values (`notesBy: "focus"` when the product's commit uses them). No placement,
    capacity or decoding rule is decided here. */
ImportRequest importRequestOf(ControlOpContext& context, const ImportParams& params)
{
    ImportRequest request;
    request.files.reserve(params.paths.size());
    for (const auto& path : params.paths)
        request.files.push_back(fileOf(path));
    request.layout = params.layout;
    request.trackId = params.trackId;
    request.newTrack = params.newTrack;
    request.startTimelineSec = params.startTimelineSec;
    request.generateNotes = params.generateNotes;
    request.focus = params.focus;
    // The UI's current generation params travel with the request whether or not the scheme generates notes now:
    // the product decides at commit time (requestRefresh) whether the scheme uses them, so both callers sample
    // the same way and no scheme judgment happens here.
    NoteGeneratorParams noteParams;
    if (auto* bridge = context.bridge(); bridge != nullptr && bridge->currentNoteGenerationParams(noteParams))
        request.noteParams = noteParams;
    return request;
}

std::string labelSeconds(double seconds)
{
    return controlJsonNumber(seconds, 3).text() + "s";
}

// ---- The job --------------------------------------------------------------------------------------

/**
 * import.start as a job adapter: the whole import is StandaloneMediaOperations::ImportOperation, which owns
 * decoding, the plan (R1-R13) and the commits. This class only advances the operation on the message thread
 * and maps its items into the result.
 */
class ImportJob
{
public:
    ImportJob(ControlOpEnvironment environment, ImportRequest request, std::vector<std::string> paths,
              std::unique_ptr<ControlWriteEnvelope> envelope, std::function<void()> wake)
        : environment_(std::move(environment))
        , paths_(std::move(paths))
        , envelope_(std::move(envelope))
    {
        operation_ = std::make_unique<StandaloneMediaOperations::ImportOperation>(*environment_.processor,
                                                                                std::move(request));
        // 解码在产品的 AsyncAudioLoader 线程完成；完成回调唤醒作业注册表推进提交。
        operation_->setWakeCallback(std::move(wake));
    }

    void start() { operation_->start(); }

    void step(ControlJobStep& step)
    {
        if (step.cancelRequested())
            cancelRequested_ = true;
        if (cancelRequested_)
            operation_->cancel();   // R13：在两次提交之间生效，已提交项保留
        operation_->step();

        if (!operation_->finished()) {
            const int total = requestedCount() - operation_->trimmedCount();
            const int done = operation_->importedCount() + operation_->failedCount();
            step.setProgress(total > 0 ? static_cast<double>(done) / total : 1.0, "importing", done, total);
            return;
        }
        ControlOpContext context(environment_);
        finish(context, step);
    }

private:
    int requestedCount() const { return static_cast<int>(operation_->items().size()); }

    JsonValue itemJson(ControlOpContext& context, const std::string& path,
                       const StandaloneMediaOperations::ImportItem& item) const
    {
        const auto handleOrNull = [&item](const std::string& handle) {
            return item.imported ? JsonValue::string(handle) : JsonValue();
        };
        auto json = JsonValue::object();
        json.appendMember("path", controlJsonText(path, kMaxPathCodePoints));
        json.appendMember("imported", JsonValue::boolean(item.imported));
        json.appendMember("trimmed", JsonValue::boolean(item.trimmed));
        json.appendMember("placementId",
                          handleOrNull(item.imported ? controlPlacementId(context, item.placementId) : std::string()));
        json.appendMember("contentId",
                          handleOrNull(item.imported ? controlContentId(context, item.contentKey) : std::string()));
        json.appendMember("trackId", item.imported ? JsonValue::integer(item.trackId) : JsonValue());
        json.appendMember("startTimelineSec", item.imported ? controlJsonSeconds(item.startTimelineSec) : JsonValue());
        json.appendMember("durationSec", item.imported ? controlJsonSeconds(item.durationSec) : JsonValue());
        json.appendMember("channelCount", item.imported ? JsonValue::integer(item.channelCount) : JsonValue());
        json.appendMember("originalSampleRateHz",
                          item.imported ? controlJsonNumber(item.sampleRateHz, 3) : JsonValue());
        json.appendMember("resampled", item.imported
            ? JsonValue::boolean(item.sampleRateHz != TimeCoordinate::kRenderSampleRate)
            : JsonValue());
        json.appendMember("analysisRequested", JsonValue::boolean(item.analysisRequested));
        json.appendMember("notesRequested", JsonValue::boolean(item.notesRequested));
        json.appendMember("notesBy", item.notesBy != nullptr ? JsonValue::string(item.notesBy) : JsonValue());
        json.appendMember("error", item.error.has_value()
            ? controlErrorObjectJson(ControlJobError{item.error->kind, item.error->reason, item.error->detail, false})
            : JsonValue());
        return json;
    }

    void finish(ControlOpContext& context, ControlJobStep& step)
    {
        const int requested = requestedCount();
        const int imported = operation_->importedCount();
        const auto revealed = operation_->revealedTracks();

        auto items = JsonValue::array();
        for (std::size_t index = 0; index < operation_->items().size(); ++index) {
            const auto& item = operation_->items()[index];
            items.append(itemJson(context, paths_[index], item));
            if (!item.imported)
                continue;
            const std::string placementId = controlPlacementId(context, item.placementId);
            const std::string contentId = controlContentId(context, item.contentKey);
            const std::string label = "Track " + std::to_string(item.trackId + 1) + " "
                                      + labelSeconds(item.startTimelineSec) + "-"
                                      + labelSeconds(item.startTimelineSec + item.durationSec);
            auto placementRef = JsonValue::object();
            placementRef.appendMember("placementId", JsonValue::string(placementId));
            envelope_->addCreated("placement", std::move(placementRef), JsonValue::string(label));
            auto contentRef = JsonValue::object();
            contentRef.appendMember("contentId", JsonValue::string(contentId));
            envelope_->addCreated("content", std::move(contentRef), JsonValue::string("Content of " + label));
            envelope_->touchPlacement(item.placementId);
            envelope_->touchContent(contentId);
        }
        for (const int trackId : revealed) {
            auto subject = JsonValue::object();
            subject.appendMember("trackId", JsonValue::integer(trackId));
            envelope_->addWarning("TRACK_AUTO_REVEALED", std::move(subject));
        }
        if (!revealed.empty()) {
            // View state: no revert recipe and no IRREVERSIBLE warning.
            auto trackIds = JsonValue::array();
            for (const int trackId : revealed)
                trackIds.append(JsonValue::integer(trackId));
            auto effect = JsonValue::object();
            effect.appendMember("trackIds", std::move(trackIds));
            effect.appendMember("revert", JsonValue());
            envelope_->addSideEffect("tracksRevealed", std::move(effect));
        }
        if (const int trimmed = operation_->trimmedCount(); trimmed > 0) {
            auto data = JsonValue::object();
            data.appendMember("requested", JsonValue::integer(requested));
            data.appendMember("accepted", JsonValue::integer(requested - trimmed));
            envelope_->addWarning("ITEMS_TRIMMED", JsonValue(), std::move(data));
        }
        envelope_->limitDiffToTouchedContents();
        // R9：与 UI 一致，导入不产生撤销条目；没有提交任何 clip 时导入没有改变任何东西。
        if (imported > 0)
            envelope_->setNotUndoable("ui_parity");
        else
            envelope_->setNotUndoable("no_op");

        auto result = envelope_->committed(context);
        result.appendMember("items", std::move(items));
        auto counts = JsonValue::object();
        counts.appendMember("requested", JsonValue::integer(requested));
        counts.appendMember("imported", JsonValue::integer(imported));
        counts.appendMember("failed", JsonValue::integer(operation_->failedCount()));
        counts.appendMember("trimmed", JsonValue::integer(operation_->trimmedCount()));
        result.appendMember("counts", std::move(counts));
        auto revealedTracks = JsonValue::array();
        for (const int trackId : revealed)
            revealedTracks.append(JsonValue::integer(trackId));
        result.appendMember("revealedTracks", std::move(revealedTracks));

        // 表现层与 GUI 相同：轨道面板跟随产品揭示的轨数，编辑器选中产品已提交的 clip。
        // 没有编辑器时桥的调用空转。
        if (auto* bridge = context.bridge())
            bridge->onStructureChanged();

        if (cancelRequested_)
            step.cancel(std::move(result), imported > 0);
        else
            step.succeed(std::move(result));
    }

    ControlOpEnvironment environment_;
    std::vector<std::string> paths_;
    std::unique_ptr<StandaloneMediaOperations::ImportOperation> operation_;
    std::unique_ptr<ControlWriteEnvelope> envelope_;
    bool cancelRequested_ = false;
};

// ---- import.start ---------------------------------------------------------------------------------

Result<JsonValue> runImportStart(ControlOpContext& context, const ImportParams& params)
{
    auto* jobs = context.jobs();
    if (jobs == nullptr)
        return controlOpError("INTERNAL", "", "the jobs registry is not available");
    const auto digest = params.digest();

    // A retained import job started with this key answers before any check of state.
    if (!params.idempotencyKey.empty()) {
        std::string existingDigest;
        const auto existing = jobs->findByKey("import", params.idempotencyKey, existingDigest);
        if (!existing.empty()) {
            if (existingDigest != digest)
                return controlOpError("INVALID_ARGUMENT", "idempotency_key_reused",
                                      "the idempotencyKey names a retained import job with other params");
            ControlWriteEnvelope envelope(context);
            return envelope.handedToJob(context, jobs->jobRef(existing));
        }
    }

    // The protocol boundary: only the accepted path form is judged here. Extensions, channels, lengths and the
    // existence of a file are the product's per-item facts (R4-R6, R12).
    for (const auto& path : params.paths) {
        // Check the raw path text before any file-system access.
        const auto reason = controlCheckAbsolutePath(path, controlNativePathStyle());
        if (!reason.empty())
            return controlOpError("INVALID_ARGUMENT", reason, "a path is not an absolute path in the accepted form");
    }

    // R8：导入受理时检查一次 UI 忙状态；提交循环不再查。
    if (auto busy = controlCheckBusy(context))
        return *busy;

    auto& processor = context.processor();
    auto request = importRequestOf(context, params);
    // A method-level rejection is a parameter error of the request itself (an explicit trackId that names no
    // track). Capacity and every per-file failure are per-item facts of the result.
    if (const auto plan = StandaloneMediaOperations::planImport(processor, request); plan.rejection.has_value())
        return controlOpError(plan.rejection->kind, plan.rejection->reason, plan.rejection->detail);

    // The envelope of the job's result starts here: its revisionDiff and dirty flag cover the whole job.
    auto jobEnvelope = std::make_unique<ControlWriteEnvelope>(context);
    auto job = std::make_shared<ImportJob>(context.environment(), std::move(request), params.paths,
                                           std::move(jobEnvelope), jobs->wakeCallback());
    const auto started =
        jobs->start("import", true, [job](ControlJobStep& step) { job->step(step); }, params.idempotencyKey, digest);
    if (started.jobId.empty())
        return started.refusal == "job_limit"
                   ? controlOpError("BUSY", "job_limit", "every retained job is still active")
                   : controlOpError("SHUTTING_DOWN", "", "the control API is stopping");
    job->start();
    ControlWriteEnvelope envelope(context);
    return envelope.handedToJob(context, jobs->jobRef(started.jobId));
}

} // namespace

void registerImportOps(ControlMethodTable& table)
{
    table.add(controlWriteMethod<ImportParams>("import.start", parseImport, runImportStart));
}

} // namespace OpenTune
