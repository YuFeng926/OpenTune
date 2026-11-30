// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ProjectOps.h"

#include "OpsSupport.h"
#include "WriteEnvelope.h"

#include "Control/ControlFileIdentity.h"
#include "Control/ControlJobs.h"
#include "Control/ControlPathPolicy.h"
#include "Standalone/StandaloneUiControl.h"
#include "PluginProcessor.h"
#include "Utils/AppLogger.h"
#include "Utils/AppPreferences.h"
#include "Utils/ProjectSession.h"
#include "Utils/UndoManager.h"

#include <juce_core/juce_core.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace OpenTune {

namespace {

constexpr std::size_t kMaxPathCodePoints = 4096;
/** The most entries that the created and removed lists of an open report (the rest is counted in omittedCount). */
constexpr std::size_t kMaxListedEntries = 200;
/** The extension that saving and opening projects accept, compared without regard to case.
 */
constexpr std::string_view kProjectExtension = ".otproj";
/** The state that a project file does not hold (warning NOT_SAVED_IN_PROJECT, data.items). The number of visible tracks
    is not in the list: the project file stores it. */
constexpr const char* kNotSavedItems[] = {"undoHistory", "preferences"};
constexpr const char* kJobKindSave = "projectSave";
constexpr const char* kJobKindCopy = "projectCopy";
constexpr const char* kJobKindOpen = "projectOpen";

juce::File fileOf(const std::string& utf8Path)
{
    return juce::File(juce::String::fromUTF8(utf8Path.c_str()));
}

std::string utf8PathOf(const juce::File& file)
{
    return file.getFullPathName().toStdString();
}

/** Whether the path's last segment ends in .otproj, compared without regard to case. */
bool hasProjectExtension(const std::string& path)
{
    if (path.size() < kProjectExtension.size())
        return false;
    const auto tail = path.substr(path.size() - kProjectExtension.size());
    for (std::size_t i = 0; i < tail.size(); ++i) {
        char c = tail[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        if (c != kProjectExtension[i])
            return false;
    }
    return true;
}

// ---- Params ---------------------------------------------------------------------------------------

/** project.saveAs and project.open take a path and one member of consent. */
struct PathParams
{
    std::string path;
    /** confirm of project.saveAs, discardUnsaved of project.open. */
    bool consent = false;
};

bool readProjectPath(ControlParamReader& reader, std::string& out)
{
    const JsonValue* path = reader.member("path");
    if (path == nullptr)
        return reader.fail("path is required");
    if (!path->isString() || path->text().empty() || utf8CodePointCount(path->text()) > kMaxPathCodePoints)
        return reader.fail("path must be a string of 1 to 4096 characters");
    out = path->text();
    return true;
}

bool readConsent(ControlParamReader& reader, const char* name, bool& out)
{
    const JsonValue* value = reader.member(name);
    if (value == nullptr)
        return true;
    if (!value->isBoolean())
        return reader.fail(std::string(name) + " must be a boolean");
    out = value->asBoolean();
    return true;
}

/** Parses project.saveAs params on the connection thread. */
bool parseSaveAs(const JsonValue& params, PathParams& out, std::string& why)
{
    ControlParamReader reader(params);
    if (reader.onlyMembers({"path", "confirm"}) && readProjectPath(reader, out.path)
        && readConsent(reader, "confirm", out.consent))
        return true;
    why = reader.why();
    return false;
}

/** Parses project.saveCopy params on the connection thread: the path, and no other member. */
bool parseSaveCopy(const JsonValue& params, PathParams& out, std::string& why)
{
    ControlParamReader reader(params);
    if (reader.onlyMembers({"path"}) && readProjectPath(reader, out.path))
        return true;
    why = reader.why();
    return false;
}

/** Parses project.open params on the connection thread. */
bool parseOpen(const JsonValue& params, PathParams& out, std::string& why)
{
    ControlParamReader reader(params);
    if (reader.onlyMembers({"path", "discardUnsaved"}) && readProjectPath(reader, out.path)
        && readConsent(reader, "discardUnsaved", out.consent))
        return true;
    why = reader.why();
    return false;
}

// ---- Pieces shared by the methods ----------------------------------------------------------------

/** What the editor owns and a project job needs, all reached through the bridge. */
struct ProjectParts
{
    StandaloneUiControl* bridge = nullptr;
    ProjectSession* session = nullptr;
    juce::ThreadPool* pool = nullptr;
};

/** The editor's parts, or the error of a build without an editor (the project session belongs to the editor).
    capability names the capability of the calling method, for the error's detail. */
Result<ProjectParts> projectParts(ControlOpContext& context, const char* capability = "project.io")
{
    ProjectParts parts;
    parts.bridge = context.bridge();
    if (parts.bridge != nullptr) {
        parts.session = parts.bridge->projectSession();
        parts.pool = parts.bridge->projectWorkerPool();
    }
    // Without an editor window the method fails with no_editor_window.
    if (parts.bridge == nullptr)
        return controlOpError("UNSUPPORTED", "no_editor_window",
                              std::string(capability) + " acts through the editor window, and no editor exists");
    if (parts.session == nullptr || parts.pool == nullptr)
        return controlOpError("UNSUPPORTED", "capability_missing",
                              std::string(capability)
                                  + " needs the editor's project session, and the editor offers none");
    return parts;
}

JsonValue projectRef()
{
    auto ref = JsonValue::object();
    ref.appendMember("singleton", JsonValue::string("project"));
    return ref;
}

/** The fields member of a change of the project's file: {path: {before, after, unit: null}}. */
JsonValue pathFields(const std::string& before, const std::string& after)
{
    auto pair = JsonValue::object();
    pair.appendMember("before", before.empty() ? JsonValue() : controlJsonText(before, kMaxPathCodePoints));
    pair.appendMember("after", controlJsonText(after, kMaxPathCodePoints));
    pair.appendMember("unit", JsonValue());
    auto fields = JsonValue::object();
    fields.appendMember("path", std::move(pair));
    return fields;
}

/** The warning IRREVERSIBLE about the project, which the result states first (the envelope would add it last, and
    without a subject). */
void addProjectIrreversible(ControlWriteEnvelope& envelope)
{
    envelope.addWarning("IRREVERSIBLE", projectRef());
}

ControlJobError jobError(const char* kind, const char* reason, const char* detail)
{
    return ControlJobError{kind, reason, detail, false};
}

/** Error returned when starting a job is refused. */
Error startRefusal(const std::string& refusal)
{
    return refusal == "job_limit" ? controlOpError("BUSY", "job_limit", "every retained job is still active")
                                  : controlOpError("SHUTTING_DOWN", "", "the control API is stopping");
}

// ---- project.save and project.saveAs: the job ----------------------------------------------------

/** What the worker of a save leaves for the job. The job and the worker share it; either may outlive the other. */
struct SaveShared
{
    std::atomic<bool> done{false};
    /** Written before done is set. */
    Result<void> result;
};

/** What a save job needs to know of its request. */
struct SaveSpec
{
    /** project.saveAs: the target may be another file than the project's, and the project's file becomes it. */
    bool saveAs = false;
    /** The target is another file than the project's (or there is no file yet): the result reports the path change. */
    bool pathChanges = false;
    /** Another project file exists at the target: the result warns that it was replaced. */
    bool replacingAnother = false;
    /** Replace when the write must take the target over (the project's own file, or a file the caller confirmed). */
    ProjectSession::SavePolicy policy = ProjectSession::SavePolicy::Replace;
    juce::File target;
    /** The dirty generation of the snapshot: the unsaved-changes flag is cleared only if it is still current. */
    std::uint64_t generation = 0;
    ProjectSession::SaveTask::Mode mode = ProjectSession::SaveTask::Mode::Save;
};

/**
 * The job of project.save and project.saveAs. It follows OpenTuneAudioProcessorEditor::saveProject: the snapshot was
 * taken on the message thread when the request came (ProjectSession::prepareSave), a worker of the editor's pool wrote
 * the project and copied its media (ProjectSession::executeSaveToFile, the product's single atomic write entry), and
 * the message thread then makes the project file the current one, clears the unsaved-changes flag if the project did
 * not change meanwhile, pushes the file to the recent projects and lets the editor update its menu and title. GUI and
 * API share editor-owned preparation, the write and the commit; the write takes over the target only when the call
 * confirmed that file (Replace), and never replaces one that appears otherwise (NoReplace).
 */
class SaveJob
{
public:
    SaveJob(ControlOpEnvironment environment, SaveSpec spec, std::shared_ptr<SaveShared> shared)
        : environment_(std::move(environment))
        , spec_(std::move(spec))
        , shared_(std::move(shared))
    {}

    ~SaveJob()
    {
        if (finished_)
            return;
        // The registry stopped before the job ended: the editor's flag of a running project operation is released.
        endOperation();
    }

    void step(ControlJobStep& step)
    {
        if (!shared_->done.load())
            return;
        ControlOpContext context(environment_);
        auto* bridge = context.bridge();
        auto* session = bridge != nullptr ? bridge->projectSession() : nullptr;
        if (session == nullptr) {
            fail(step, jobError("INTERNAL", "", "the editor's project session is gone"));
            return;
        }
        if (!shared_->result.ok()) {
            // NoReplace: a project file appeared at the target of a save that confirmed no replacement.
            if (shared_->result.error().context == "target_exists") {
                fail(step, jobError("INVALID_ARGUMENT", "confirm_required",
                                    "a project file appeared at the target and was not replaced"));
                return;
            }
            AppLogger::logNoThrow("control API: project save: OpenTune could not write the project file");
            fail(step, jobError("IO_ERROR", "write_failed", "OpenTune could not write the project file"));
            return;
        }
        const auto target = utf8PathOf(spec_.target);

        // The envelope starts immediately before the project takes its new file and loses its flag.
        ControlWriteEnvelope envelope(context);
        const auto previousPath =
            session->hasProjectPath() ? utf8PathOf(session->getCurrentProjectFile()) : std::string();
        bridge->commitProjectSave(spec_.target, spec_.mode, spec_.generation);
        if (spec_.saveAs && spec_.pathChanges)
            envelope.addChange("project", projectRef(), JsonValue::string("Project file"),
                               pathFields(previousPath, target));
        envelope.markEffective();
        envelope.setNotUndoable("no_upstream_undo");
        addProjectIrreversible(envelope);
        if (spec_.replacingAnother) {
            auto path = JsonValue::object();
            path.appendMember("path", controlJsonText(target, kMaxPathCodePoints));
            auto data = path;
            envelope.addWarning("OVERWROTE_OTHER_PROJECT", std::move(path), std::move(data));
        }
        auto items = JsonValue::array();
        for (const char* item : kNotSavedItems)
            items.append(JsonValue::string(item));
        auto data = JsonValue::object();
        data.appendMember("items", std::move(items));
        envelope.addWarning("NOT_SAVED_IN_PROJECT", JsonValue(), std::move(data));

        auto result = envelope.committed(context);
        result.appendMember("path", controlJsonText(target, kMaxPathCodePoints));
        result.appendMember("sizeBytes", JsonValue::integer(std::max<juce::int64>(0, spec_.target.getSize())));
        finished_ = true;
        endOperation();
        step.succeed(std::move(result));
    }

private:
    void fail(ControlJobStep& step, const ControlJobError& error)
    {
        finished_ = true;
        endOperation();
        step.fail(error);
    }

    void endOperation()
    {
        if (operationEnded_)
            return;
        operationEnded_ = true;
        if (auto* bridge = environment_.bridge ? environment_.bridge() : nullptr)
            bridge->setProjectOperationRunning(false);
    }

    ControlOpEnvironment environment_;
    SaveSpec spec_;
    std::shared_ptr<SaveShared> shared_;
    bool finished_ = false;
    bool operationEnded_ = false;
};

/** Starts the save job of a request that passed its checks: the snapshot now, the write on the editor's worker. */
Result<JsonValue> startSave(ControlOpContext& context, const ProjectParts& parts, const SaveSpec& requested)
{
    auto* jobs = context.jobs();
    if (jobs == nullptr)
        return controlOpError("INTERNAL", "", "the jobs registry is not available");
    SaveSpec spec = requested;
    auto preparedTask = parts.bridge->prepareProjectSave(spec.target, ProjectSession::SaveTask::Mode::Save);
    if (!preparedTask)
        return controlOpError("UNSUPPORTED", "capability_missing", "the editor cannot prepare a project save");
    auto task = std::make_shared<ProjectSession::SaveTask>(std::move(*preparedTask));
    spec.generation = task->dirtyGeneration;
    spec.mode = task->mode;
    auto shared = std::make_shared<SaveShared>();

    auto job = std::make_shared<SaveJob>(context.environment(), spec, shared);
    auto wake = jobs->wakeCallback();
    const auto started = jobs->start(kJobKindSave, false, [job](ControlJobStep& step) { job->step(step); });
    if (started.jobId.empty())
        return startRefusal(started.refusal);
    parts.bridge->setProjectOperationRunning(true);
    // ProjectSession::executeSaveToFile(): the editor's own file I/O (media copy, the project write and its commit),
    // a static function that touches no state of the session. The target is the one prepareSave derived the media
    // directory from; the entry writes next to it and commits with the policy of the request.
    parts.pool->addJob([shared, task, policy = spec.policy, wake = std::move(wake)] {
        shared->result = ProjectSession::executeSaveToFile(*task, policy);
        shared->done = true;
        wake();
    });
    ControlWriteEnvelope envelope(context);
    return envelope.handedToJob(context, jobs->jobRef(started.jobId));
}

// ---- project.save ------------------------------------------------------------------------------

Result<JsonValue> runSave(ControlOpContext& context, const ControlNoParams&)
{
    const auto parts = projectParts(context);
    if (!parts.ok())
        return parts.error();
    if (auto busy = controlCheckBusy(context))
        return *busy;
    if (!parts.value().session->hasProjectPath())
        return controlOpError("INVALID_ARGUMENT", "no_project_path", "the project was never saved and has no file");
    SaveSpec spec;
    spec.target = parts.value().session->getCurrentProjectFile();
    return startSave(context, parts.value(), spec);
}

// ---- project.saveAs ----------------------------------------------------------------------------

Result<JsonValue> runSaveAs(ControlOpContext& context, const PathParams& params)
{
    const auto parts = projectParts(context);
    if (!parts.ok())
        return parts.error();
    if (auto busy = controlCheckBusy(context))
        return *busy;
    // Check the raw path text before any file-system access.
    const auto reason = controlCheckAbsolutePath(params.path, controlNativePathStyle());
    if (!reason.empty())
        return controlOpError("INVALID_ARGUMENT", reason, "the path is not an absolute path in the accepted form");
    if (!hasProjectExtension(params.path))
        return controlOpError("INVALID_ARGUMENT", "path_bad_extension", "a project file ends in .otproj");

    // Determine by file identity whether the target is the project's file, another existing file or no file; the
    // write entry's Replace policy then replaces exactly what this call confirmed, as the GUI's save does.
    ControlFileId id;
    const auto status = controlFileIdentity(params.path, id);
    if (status != ControlFileIdStatus::Found && status != ControlFileIdStatus::Missing)
        return controlOpError("IO_ERROR", "read_failed", "the identity of the target cannot be determined");
    const auto target = fileOf(params.path);
    const bool targetExists = status == ControlFileIdStatus::Found;
    bool sameCurrent = false;
    if (parts.value().session->hasProjectPath()) {
        const auto same = controlSameFile(params.path, utf8PathOf(parts.value().session->getCurrentProjectFile()));
        if (!same)
            return controlOpError("IO_ERROR", "read_failed", "the identity of the project file cannot be determined");
        sameCurrent = *same;
    }
    if (targetExists) {
        if (target.isDirectory())
            return controlOpError("IO_ERROR", "write_failed", "the target is a directory");
        if (!sameCurrent && !params.consent)
            return controlOpError("INVALID_ARGUMENT", "confirm_required",
                                  "the target is another existing file, and replacing it needs confirm true");
    }
    if (!target.getParentDirectory().isDirectory())
        return controlOpError("IO_ERROR", "write_failed", "the directory of the target does not exist");

    SaveSpec spec;
    spec.saveAs = true;
    spec.pathChanges = !sameCurrent;
    spec.replacingAnother = targetExists && !sameCurrent;
    // A file the caller did not confirm is never replaced: the write fails instead when one appears meanwhile.
    spec.policy = targetExists ? ProjectSession::SavePolicy::Replace : ProjectSession::SavePolicy::NoReplace;
    spec.target = target;
    return startSave(context, parts.value(), spec);
}

// ---- project.saveCopy: the job -------------------------------------------------------------------

/**
 * The job of project.saveCopy. It uses the same save preparation and file writer as project.save, with Copy mode so the
 * snapshot does not initialize or change the active session. The snapshot is taken on the message thread; a worker of
 * the editor's pool writes the project and copies its media (ProjectSession::executeSaveToFile with NoReplace, the
 * product's single atomic write entry, which never replaces a file). The result reports the written file and unchanged
 * project state. The worker's state is that of SaveJob (SaveShared).
 */
class CopyJob
{
public:
    CopyJob(ControlOpEnvironment environment, juce::File target, std::shared_ptr<SaveShared> shared)
        : environment_(std::move(environment))
        , target_(std::move(target))
        , shared_(std::move(shared))
    {}

    ~CopyJob()
    {
        if (finished_)
            return;
        // The registry stopped before the job ended: the editor's flag of a running project operation is released.
        endOperation();
    }

    void step(ControlJobStep& step)
    {
        if (!shared_->done.load())
            return;
        ControlOpContext context(environment_);
        auto* bridge = context.bridge();
        auto* session = bridge != nullptr ? bridge->projectSession() : nullptr;
        if (session == nullptr) {
            fail(step, jobError("INTERNAL", "", "the editor's project session is gone"));
            return;
        }
        if (!shared_->result.ok()) {
            // The copy never replaces a file: the write entry says when one appeared at the target.
            if (shared_->result.error().context == "target_exists") {
                fail(step, jobError("ALREADY_EXISTS", "target_exists",
                                    "a file appeared at the target and was not replaced"));
                return;
            }
            AppLogger::logNoThrow("control API: project copy: OpenTune could not write the project file");
            fail(step, jobError("IO_ERROR", "write_failed",
                                "OpenTune could not copy the project's media or write the project file"));
            return;
        }
        const auto target = utf8PathOf(target_);

        // The result is no write envelope: the project did not change. It names the project's file and the flag as
        // they are now, which this job did not touch.
        auto result = JsonValue::object();
        result.appendMember("path", controlJsonText(target, kMaxPathCodePoints));
        result.appendMember("sizeBytes", JsonValue::integer(std::max<juce::int64>(0, target_.getSize())));
        const bool hasProjectPath = session->hasProjectPath();
        result.appendMember("projectPath",
                            hasProjectPath
                                ? controlJsonText(utf8PathOf(session->getCurrentProjectFile()), kMaxPathCodePoints)
                                : JsonValue());
        result.appendMember("projectDirty", JsonValue::boolean(session->isDirty()));
        auto items = JsonValue::array();
        for (const char* item : kNotSavedItems)
            items.append(JsonValue::string(item));
        auto data = JsonValue::object();
        data.appendMember("items", std::move(items));
        auto warning = JsonValue::object();
        warning.appendMember("code", JsonValue::string("NOT_SAVED_IN_PROJECT"));
        warning.appendMember("subject", JsonValue());
        warning.appendMember("data", std::move(data));
        auto warnings = JsonValue::array();
        warnings.append(std::move(warning));
        result.appendMember("warnings", std::move(warnings));
        if (!hasProjectPath) {
            auto nullReasons = JsonValue::object();
            nullReasons.appendMember("projectPath", JsonValue::string("no_project_path"));
            result.appendMember("nullReasons", std::move(nullReasons));
        }
        finished_ = true;
        endOperation();
        step.succeed(std::move(result));
    }

private:
    void fail(ControlJobStep& step, const ControlJobError& error)
    {
        finished_ = true;
        endOperation();
        step.fail(error);
    }

    void endOperation()
    {
        if (operationEnded_)
            return;
        operationEnded_ = true;
        if (auto* bridge = environment_.bridge ? environment_.bridge() : nullptr)
            bridge->setProjectOperationRunning(false);
    }

    ControlOpEnvironment environment_;
    juce::File target_;
    std::shared_ptr<SaveShared> shared_;
    bool finished_ = false;
    bool operationEnded_ = false;
};

/** Starts the copy job of a request that passed its checks: the snapshot now, the write on the editor's worker. */
Result<JsonValue> startCopy(ControlOpContext& context, const ProjectParts& parts, const juce::File& target)
{
    auto* jobs = context.jobs();
    if (jobs == nullptr)
        return controlOpError("INTERNAL", "", "the jobs registry is not available");
    auto preparedTask = parts.bridge->prepareProjectSave(target, ProjectSession::SaveTask::Mode::Copy);
    if (!preparedTask)
        return controlOpError("UNSUPPORTED", "capability_missing", "the editor cannot prepare a project copy");
    auto task = std::make_shared<ProjectSession::SaveTask>(std::move(*preparedTask));
    auto shared = std::make_shared<SaveShared>();

    auto job = std::make_shared<CopyJob>(context.environment(), target, shared);
    auto wake = jobs->wakeCallback();
    const auto started = jobs->start(kJobKindCopy, false, [job](ControlJobStep& step) { job->step(step); });
    if (started.jobId.empty())
        return startRefusal(started.refusal);
    parts.bridge->setProjectOperationRunning(true);
    // ProjectSession::executeSaveToFile(): the editor's own file I/O (media copy, the project write and its commit),
    // a static function that touches no state of the session. NoReplace is the copy's policy: an existing file at the
    // target is never replaced.
    parts.pool->addJob([shared, task, wake = std::move(wake)] {
        shared->result = ProjectSession::executeSaveToFile(*task, ProjectSession::SavePolicy::NoReplace);
        shared->done = true;
        wake();
    });
    ControlWriteEnvelope envelope(context);
    return envelope.handedToJob(context, jobs->jobRef(started.jobId));
}

// ---- project.saveCopy ----------------------------------------------------------------------------

Result<JsonValue> runSaveCopy(ControlOpContext& context, const PathParams& params)
{
    const auto parts = projectParts(context, "project.copy");
    if (!parts.ok())
        return parts.error();
    if (auto busy = controlCheckBusy(context))
        return *busy;
    // Check the raw path text before any file-system access.
    const auto reason = controlCheckAbsolutePath(params.path, controlNativePathStyle());
    if (!reason.empty())
        return controlOpError("INVALID_ARGUMENT", reason, "the path is not an absolute path in the accepted form");
    if (!hasProjectExtension(params.path))
        return controlOpError("INVALID_ARGUMENT", "path_bad_extension", "a project file ends in .otproj");

    // The copy never replaces anything: a file or directory at the target, the project's own file included, ends the
    // call, and the write entry's NoReplace policy fails again when a file appears at the target.
    ControlFileId id;
    const auto status = controlFileIdentity(params.path, id);
    if (status != ControlFileIdStatus::Found && status != ControlFileIdStatus::Missing)
        return controlOpError("IO_ERROR", "read_failed", "the identity of the target cannot be determined");
    if (status == ControlFileIdStatus::Found)
        return controlOpError("ALREADY_EXISTS", "target_exists", "a file exists at the target");
    if (parts.value().session->hasProjectPath()) {
        // The project's file may be missing on disk (deleted since); a path that names it is still not a copy.
        const auto same = controlSameFile(params.path, utf8PathOf(parts.value().session->getCurrentProjectFile()));
        if (!same)
            return controlOpError("IO_ERROR", "read_failed", "the identity of the project file cannot be determined");
        if (*same)
            return controlOpError("ALREADY_EXISTS", "target_exists", "the target is the project's own file");
    }
    const auto target = fileOf(params.path);
    if (!target.getParentDirectory().isDirectory())
        return controlOpError("IO_ERROR", "write_failed", "the directory of the target does not exist");
    return startCopy(context, parts.value(), target);
}

// ---- project.open: the job -----------------------------------------------------------------------

/** What the worker of an open leaves for the job. */
struct OpenShared
{
    std::atomic<bool> done{false};
    /** Written before done is set; unused when the job ended first (cancelled, or the control API stopped). */
    std::optional<Result<ProjectSession::PreparedOpen>> prepared;
};

/** One entry of the created or removed list of an open: a placement or a content. */
struct ListedEntity
{
    bool placement = false;
    std::uint64_t placementId = 0;
    std::string handle;
    std::string label;
};

/** The placements, then the contents that exist now, with their handles of the current epoch. */
std::vector<ListedEntity> listWorld(ControlOpContext& context)
{
    std::vector<ListedEntity> out;
    for (const auto& placement : controlLivePlacements(context)) {
        ListedEntity entity;
        entity.placement = true;
        entity.placementId = placement.placement.placementId;
        entity.handle = placement.placementId;
        entity.label = "Track " + std::to_string(placement.trackId + 1) + " clip";
        out.push_back(std::move(entity));
    }
    for (const auto& key : controlLiveContents(context)) {
        ListedEntity entity;
        entity.handle = controlContentId(context, key);
        entity.label = "Content";
        out.push_back(std::move(entity));
    }
    return out;
}

/** A media file of the owner's open result as the protocol names it. */
struct SkippedMedia
{
    std::string path;
    /** missing (no file at the path) or unreadable. */
    std::string reason;
};

/** The owner's skipped media as protocol fields: field transport only, the owner decided what it could not load. */
std::vector<SkippedMedia> skippedMediaOf(const ProjectSession::OpenedProjectFacts& facts)
{
    std::vector<SkippedMedia> out;
    out.reserve(facts.skippedMedia.size());
    for (const auto& media : facts.skippedMedia)
        out.push_back({media.path.toStdString(), media.missing ? "missing" : "unreadable"});
    return out;
}

/** How many placements the project file holds (project state, not a media probe). */
int placementCountOf(const ProjectSession::PreparedOpen& prepared)
{
    int placementCount = 0;
    for (const auto& track : prepared.snapshot.tracks)
        placementCount += static_cast<int>(track.placements.size());
    return placementCount;
}

/**
 * The job of project.open. It follows OpenTuneAudioProcessorEditor::startOpenProject: a worker of the editor's pool
 * reads the file and prepares its media (ProjectSession::prepareOpen), and the message thread then replaces the project
 * in one step (ProjectSession::commitPreparedOpen) and lets the editor refresh from it. The worker performs file I/O;
 * media preparation and the project commit stay on the message thread. Until the file is prepared the
 * job can be cancelled and the open project is untouched. The editor shows a dialog when an open fails; the job reports
 * the failure instead. The media the owner could not load are its result (ProjectSession::OpenedProjectFacts).
 */
class OpenJob
{
public:
    OpenJob(ControlOpEnvironment environment, ProjectSession::OpenCommitPolicy policy,
            std::shared_ptr<OpenShared> shared)
        : environment_(std::move(environment))
        , policy_(policy)
        , shared_(std::move(shared))
    {}

    ~OpenJob()
    {
        if (!finished_)
            endOperation();
    }

    void step(ControlJobStep& step)
    {
        if (step.cancelRequested()) {
            // The open project has not been touched yet; the worker's result is not used.
            finished_ = true;
            endOperation();
            step.cancel();
            return;
        }
        if (!shared_->done.load())
            return;
        ControlOpContext context(environment_);
        auto* bridge = context.bridge();
        auto* session = bridge != nullptr ? bridge->projectSession() : nullptr;
        if (session == nullptr) {
            fail(step, jobError("INTERNAL", "", "the editor's project session is gone"));
            return;
        }
        if (!shared_->prepared->ok()) {
            AppLogger::logNoThrow("control API: project open: OpenTune could not read the project file");
            fail(step, jobError("IO_ERROR", "read_failed", "OpenTune could not read the file as a project"));
            return;
        }
        // Cancellable until the file was read and prepared; from here the project is replaced.
        if (!step.endCancellability()) {
            finished_ = true;
            endOperation();
            step.cancel();
            return;
        }
        commit(context, step, *bridge, *session);
    }

private:
    void commit(ControlOpContext& context, ControlJobStep& step, StandaloneUiControl& bridge, ProjectSession& session)
    {
        // The envelope starts immediately before the project is replaced.
        ControlWriteEnvelope envelope(context);
        auto& processor = context.processor();
        const bool hadPath = session.hasProjectPath();
        const auto previousPath = hadPath ? utf8PathOf(session.getCurrentProjectFile()) : std::string();
        const auto& undoManager = processor.getUndoManager();
        const int undoCount = undoManager.cursor();
        const int redoCount = undoManager.size() - undoManager.cursor();
        // The tracks shown now, to tell what the open adds to the view.
        const auto* shownArrangement = processor.getStandaloneArrangement();
        const int shownBefore = shownArrangement != nullptr ? shownArrangement->getVisibleTrackCount() : 0;
        // What is removed: every clip and content of the project, with the handles of the epoch that ends now.
        const auto removed = listWorld(context);

        auto prepared = std::move(*shared_->prepared).value();
        const auto openedFile = utf8PathOf(prepared.projectFile);
        const int filePlacementCount = placementCountOf(prepared);
        const auto committed = session.commitPreparedOpen(std::move(prepared), policy_);
        if (!committed.ok()) {
            if (committed.error().context == "project_dirty") {
                fail(step, jobError("UNSAVED_CHANGES", "project_dirty",
                                    "the project changed while the file was read"));
                return;
            }
            AppLogger::logNoThrow("control API: project open: OpenTune could not commit the project");
            fail(step, jobError("INTERNAL", "", "OpenTune could not commit the project"));
            return;
        }
        // What the owner could not load: its result, mapped to protocol fields.
        const auto facts = skippedMediaOf(committed.value());
        const bool wasDirty = policy_.wasDirty;

        // The track count is project state: commitPreparedOpen() restored it into the arrangement (the saved count,
        // or more when clips, mix settings or the selected track need more: resolveLoadedVisibleTrackCount()), and
        // the editor then takes it from there (refreshAllUIFromProject() with applyingLoadedProjectUi_ set, so that
        // the change of the panel is not marked). Nothing shows tracks before that: revealing the tracks of the clips
        // through the track panel would write that smaller count back to the arrangement and mark the project
        // (OpenTuneAudioProcessorEditor::visibleTrackCountChanged()). The tracks that the open adds to the view are
        // the ones between the count before and the count after.
        const auto created = listWorld(context);
        std::vector<int> revealed;
        if (const auto* arrangement = processor.getStandaloneArrangement())
            for (int track = shownBefore; track < arrangement->getVisibleTrackCount(); ++track)
                revealed.push_back(track);
        bridge.onProjectReloaded();

        envelope.addChange("project", projectRef(), JsonValue::string("Project file"),
                           pathFields(previousPath, openedFile));
        reportEntities(envelope, removed, false);
        const auto omittedCreated = reportEntities(envelope, created, true);
        const auto omittedRemoved = removed.size() > kMaxListedEntries ? removed.size() - kMaxListedEntries : 0;
        envelope.limitDiffToTouchedContents();
        if (!revealed.empty()) {
            // The tracks the opened project adds to the view have no revert recipe or IRREVERSIBLE warning of their
            // own; the open as a whole carries its revert recipe or IRREVERSIBLE warning below.
            auto trackIds = JsonValue::array();
            for (const int track : revealed)
                trackIds.append(JsonValue::integer(track));
            auto effect = JsonValue::object();
            effect.appendMember("trackIds", std::move(trackIds));
            effect.appendMember("revert", JsonValue());
            envelope.addSideEffect("tracksRevealed", std::move(effect));
        }

        // The revert recipe opens the previous file again; it carries no consent member, so after any later change the
        // dirty check keeps it from overwriting work. Nothing restores a project that had no file or whose changes
        // were discarded.
        const bool discarded = wasDirty && policy_.discardUnsaved;
        JsonValue revert;
        if (hadPath && !wasDirty && controlReportsCapability(context, "project.io")) {
            auto params = JsonValue::object();
            params.appendMember("path", controlJsonText(previousPath, kMaxPathCodePoints));
            revert = controlRevertRecipe("project.open", std::move(params));
        }
        const bool revertible = !revert.isNull();
        envelope.setNotUndoable("no_upstream_undo", std::move(revert));
        if (!revertible)
            addProjectIrreversible(envelope);
        auto missing = JsonValue::array();
        for (const auto& media : facts)
            if (media.reason == "missing")
                missing.append(controlJsonText(media.path, kMaxPathCodePoints));
        if (missing.size() != 0) {
            auto data = JsonValue::object();
            data.appendMember("paths", std::move(missing));
            envelope.addWarning("MEDIA_MISSING", JsonValue(), std::move(data));
        }

        int placementCount = 0;
        int contentCount = 0;
        for (const auto& entity : created)
            (entity.placement ? placementCount : contentCount) += 1;
        bool derived = false;

        auto result = envelope.committed(context);
        result.appendMember("path", controlJsonText(openedFile, kMaxPathCodePoints));
        auto previous = JsonValue::object();
        previous.appendMember("path", hadPath ? controlJsonText(previousPath, kMaxPathCodePoints) : JsonValue());
        previous.appendMember("dirty", JsonValue::boolean(wasDirty));
        previous.appendMember("discarded", JsonValue::boolean(discarded));
        result.appendMember("previous", std::move(previous));
        auto restored = JsonValue::object();
        restored.appendMember("placementCount", JsonValue::integer(placementCount));
        restored.appendMember("contentCount", JsonValue::integer(contentCount));
        restored.appendMember("visibleTrackCount", JsonValue::integer(controlVisibleTrackCount(context, derived)));
        result.appendMember("restored", std::move(restored));
        auto skipped = JsonValue::object();
        auto media = JsonValue::array();
        for (const auto& entry : facts) {
            auto item = JsonValue::object();
            item.appendMember("path", controlJsonText(entry.path, kMaxPathCodePoints));
            item.appendMember("reason", JsonValue::string(entry.reason));
            media.append(std::move(item));
        }
        skipped.appendMember("media", std::move(media));
        skipped.appendMember("placementCount",
                             JsonValue::integer(std::max(0, filePlacementCount - placementCount)));
        result.appendMember("skipped", std::move(skipped));
        auto cleared = JsonValue::object();
        cleared.appendMember("undoCount", JsonValue::integer(undoCount));
        cleared.appendMember("redoCount", JsonValue::integer(redoCount));
        result.appendMember("historyCleared", std::move(cleared));
        auto omitted = JsonValue::object();
        omitted.appendMember("created", JsonValue::integer(static_cast<std::int64_t>(omittedCreated)));
        omitted.appendMember("removed", JsonValue::integer(static_cast<std::int64_t>(omittedRemoved)));
        result.appendMember("omittedCount", std::move(omitted));
        finished_ = true;
        endOperation();
        step.succeed(std::move(result));
    }

    /** Lists at most kMaxListedEntries entities in the created or removed list of the result, and touches the contents
        among them (the revisionDiff lists only those). Returns how many were left out. */
    static std::size_t reportEntities(ControlWriteEnvelope& envelope, const std::vector<ListedEntity>& entities,
                                      bool created)
    {
        const auto listed = std::min(entities.size(), kMaxListedEntries);
        for (std::size_t i = 0; i < listed; ++i) {
            const auto& entity = entities[i];
            auto ref = JsonValue::object();
            ref.appendMember(entity.placement ? "placementId" : "contentId", JsonValue::string(entity.handle));
            auto label = JsonValue::string(entity.label);
            if (created)
                envelope.addCreated(entity.placement ? "placement" : "content", std::move(ref), std::move(label));
            else
                envelope.addRemoved(entity.placement ? "placement" : "content", std::move(ref), std::move(label));
            if (!entity.placement)
                envelope.touchContent(entity.handle);
            else if (created)
                envelope.touchPlacement(entity.placementId);
        }
        return entities.size() - listed;
    }

    void fail(ControlJobStep& step, const ControlJobError& error)
    {
        finished_ = true;
        endOperation();
        step.fail(error);
    }

    void endOperation()
    {
        if (operationEnded_)
            return;
        operationEnded_ = true;
        if (auto* bridge = environment_.bridge ? environment_.bridge() : nullptr)
            bridge->setProjectOperationRunning(false);
    }

    ControlOpEnvironment environment_;
    ProjectSession::OpenCommitPolicy policy_;
    std::shared_ptr<OpenShared> shared_;
    bool finished_ = false;
    bool operationEnded_ = false;
};

// ---- project.open ------------------------------------------------------------------------------

Result<JsonValue> runOpen(ControlOpContext& context, const PathParams& params)
{
    const auto parts = projectParts(context);
    if (!parts.ok())
        return parts.error();
    auto* jobs = context.jobs();
    if (jobs == nullptr)
        return controlOpError("INTERNAL", "", "the jobs registry is not available");
    if (auto busy = controlCheckBusy(context))
        return *busy;
    // Check the raw path text before any file-system access.
    const auto reason = controlCheckAbsolutePath(params.path, controlNativePathStyle());
    if (!reason.empty())
        return controlOpError("INVALID_ARGUMENT", reason, "the path is not an absolute path in the accepted form");
    if (!hasProjectExtension(params.path))
        return controlOpError("INVALID_ARGUMENT", "path_bad_extension", "a project file ends in .otproj");
    const auto file = fileOf(params.path);
    if (!file.existsAsFile())
        return controlOpError("NOT_FOUND", "file_not_found", "no file exists at the path");
    const auto openPolicy = parts.value().bridge->prepareProjectOpen(params.consent);
    if (!openPolicy)
        return controlOpError("UNSUPPORTED", "capability_missing", "the editor cannot prepare a project open");
    // Opening never saves and never discards changes the caller did not give up.
    if (openPolicy->wasDirty && !params.consent)
        return controlOpError("UNSAVED_CHANGES", "project_dirty",
                              "the project has unsaved changes, and discardUnsaved was not given");

    auto shared = std::make_shared<OpenShared>();
    auto job = std::make_shared<OpenJob>(context.environment(), *openPolicy, shared);
    auto wake = jobs->wakeCallback();
    const auto started = jobs->start(kJobKindOpen, true, [job](ControlJobStep& step) { job->step(step); });
    if (started.jobId.empty())
        return startRefusal(started.refusal);
    parts.value().bridge->setProjectOperationRunning(true);
    // ProjectSession::prepareOpen() is pure file I/O on the editor's worker; runtime preparation and commit stay on
    // the message thread.
    const auto openLanguage = LocalizationManager::getInstance().resolveLanguage();
    parts.value().pool->addJob([shared, file, openLanguage, wake = std::move(wake)] {
        shared->prepared.emplace(ProjectSession::prepareOpen(file, openLanguage));
        shared->done = true;
        wake();
    });
    ControlWriteEnvelope envelope(context);
    return envelope.handedToJob(context, jobs->jobRef(started.jobId));
}

// ---- project.clearRecent -------------------------------------------------------------------------

Result<JsonValue> runClearRecent(ControlOpContext& context, const ControlNoParams&)
{
    if (auto busy = controlCheckBusy(context))
        return *busy;
    // AppPreferences::getRecentProjects() and clearRecentProjects(): the one list the recent-projects menu is made
    // from, and the one command that clears it. The preferences notify the menu, so this needs no editor.
    auto& preferences = context.processor().getAppPreferences();
    const auto before = preferences.getRecentProjects();
    ControlWriteEnvelope envelope(context);
    if (!before.empty()) {
        preferences.clearRecentProjects();
        auto paths = JsonValue::array();
        for (const auto& path : before)
            paths.append(controlJsonText(path.toStdString(), kMaxPathCodePoints));
        auto pair = JsonValue::object();
        pair.appendMember("before", std::move(paths));
        pair.appendMember("after", JsonValue::array());
        pair.appendMember("unit", JsonValue());
        auto fields = JsonValue::object();
        fields.appendMember("recentProjects", std::move(pair));
        auto ref = JsonValue::object();
        ref.appendMember("preference", JsonValue::string("recentProjects"));
        envelope.addChange("preference", ref, JsonValue::string("Recent projects"), std::move(fields));
        envelope.setNotUndoable("no_upstream_undo");
        envelope.addWarning("IRREVERSIBLE", std::move(ref));
    }
    return envelope.committed(context);
}

} // namespace

void registerProjectOps(ControlMethodTable& table)
{
    table.add(controlWriteMethod<ControlNoParams>("project.save", controlParseNoParams, runSave));
    table.add(controlWriteMethod<PathParams>("project.saveAs", parseSaveAs, runSaveAs));
    table.add(controlWriteMethod<PathParams>("project.open", parseOpen, runOpen));
    table.add(controlWriteMethod<ControlNoParams>("project.clearRecent", controlParseNoParams, runClearRecent));
    table.add(controlWriteMethod<PathParams>("project.saveCopy", parseSaveCopy, runSaveCopy));
}

} // namespace OpenTune
