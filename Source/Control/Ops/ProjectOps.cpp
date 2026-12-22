// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ProjectOps.h"

#include "JobSkeleton.h"
#include "OpsSupport.h"
#include "WriteEnvelope.h"

#include "Control/ControlFileIdentity.h"
#include "Control/ControlJobs.h"
#include "Control/ControlPathPolicy.h"
#include "Standalone/ProjectOperation.h"
#include "Standalone/StandaloneUiControl.h"
#include "PluginProcessor.h"
#include "Utils/AppLogger.h"
#include "Utils/AppPreferences.h"
#include "Utils/ProjectSession.h"
#include "Utils/UndoManager.h"

#include <juce_core/juce_core.h>

#include <algorithm>
#include <cstdint>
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
/** The state that a project file does not hold (warning NOT_SAVED_IN_PROJECT, data.items). The number of visible tracks
    is not in the list: the project file stores it. */
constexpr const char* kNotSavedItems[] = {"undoHistory", "preferences"};

juce::File fileOf(const std::string& utf8Path)
{
    return juce::File(juce::String::fromUTF8(utf8Path.c_str()));
}

std::string utf8PathOf(const juce::File& file)
{
    return file.getFullPathName().toStdString();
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
    auto pair = controlFieldJson(before.empty() ? JsonValue() : controlJsonText(before, kMaxPathCodePoints),
                                 controlJsonText(after, kMaxPathCodePoints), nullptr);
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

/** The data of the warning NOT_SAVED_IN_PROJECT: the state a project file does not hold. */
JsonValue notSavedInProjectWarningData()
{
    auto items = JsonValue::array();
    for (const char* item : kNotSavedItems)
        items.append(JsonValue::string(item));
    auto data = JsonValue::object();
    data.appendMember("items", std::move(items));
    return data;
}

ControlJobError jobError(const char* kind, const char* reason, const char* detail)
{
    return ControlJobError{kind, reason, detail, false};
}

// ---- The project jobs ----------------------------------------------------------------------------

/**
 * The message-thread lifecycle shared by the project jobs around one ProjectOperation: begin() starts the
 * product operation, step() drives advance() and commit() (or cancel()) from the registry, and the product
 * completion ends the job. currentRun_ is valid only during step, where the completion is called
 * synchronously. ownerToken_ is the lifetime token of the bridge that owned the operation when the job was
 * prepared: the job touches the session, the product commit and the editor's hooks only while the current
 * bridge still carries that token (a new bridge has a token of its own even when it reuses the address), and
 * it releases the editor's project-operation flag only on the bridge that begin() set it on and only while
 * that bridge is still current.
 */
class ProjectOperationJob : public ControlJobTask
{
public:
    ProjectOperationJob(ControlOpEnvironment environment, std::shared_ptr<ProjectOperation> operation,
                        std::function<void()> wake)
        : environment_(std::move(environment))
        , operation_(std::move(operation))
        , wake_(std::move(wake))
        , ownerToken_(tokenOf(currentBridge()))
    {}

    ~ProjectOperationJob() override
    {
        if (!finished_)
            endOperation();
    }

    void begin() override
    {
        if (auto* bridge = ownedBridge()) {
            bridge->setProjectOperationRunning(true);
            busySet_ = true;
        }
        operation_->begin(std::move(wake_), [this](const ProjectOperation::Result& result) { complete(result); });
    }

    void step(ControlJobRun& run) override
    {
        if (finished_)
            return;
        currentRun_ = &run;
        if (!ownsOwner()) {
            // The editor that owned the operation is gone: never touch its session or another editor's hooks.
            if (run.cancelRequested())
                operation_->cancel();
            else
                failRun("INTERNAL", "", "the editor's project session is gone");
        } else {
            takeStep();
        }
        currentRun_ = nullptr;
    }

protected:
    virtual void takeStep() = 0;
    virtual void complete(const ProjectOperation::Result& result) = 0;

    void finishRun()
    {
        finished_ = true;
        endOperation();
    }

    void failRun(const char* kind, const char* reason, const char* detail)
    {
        jassert(currentRun_ != nullptr);
        finishRun();
        currentRun_->fail(jobError(kind, reason, detail));
    }

    /** The bridge registered with the processor now, or nullptr. */
    StandaloneUiControl* currentBridge() const
    {
        return environment_.bridge ? environment_.bridge() : nullptr;
    }

    /** True while the bridge that owned this job is still the current one. */
    bool ownsOwner() const
    {
        auto* bridge = currentBridge();
        return bridge != nullptr && bridge->lifetimeToken() != nullptr
               && bridge->lifetimeToken() == ownerToken_.lock();
    }

    /** The owner bridge while it is still the current bridge; nullptr once it is gone. */
    StandaloneUiControl* ownedBridge() const
    {
        return ownsOwner() ? currentBridge() : nullptr;
    }

    ControlOpEnvironment environment_;
    std::shared_ptr<ProjectOperation> operation_;
    ControlJobRun* currentRun_ = nullptr;
    bool finished_ = false;

private:
    /** The lifetime token of bridge, or an empty weak_ptr when there is none. */
    static std::weak_ptr<const int> tokenOf(StandaloneUiControl* bridge)
    {
        if (bridge == nullptr)
            return {};
        return bridge->lifetimeToken();
    }

    void endOperation()
    {
        if (operationEnded_)
            return;
        operationEnded_ = true;
        // Only the owner that begin() set busy on is released, and only while it is still the current bridge.
        if (busySet_) {
            if (auto* bridge = ownedBridge())
                bridge->setProjectOperationRunning(false);
        }
    }

    std::function<void()> wake_;
    std::weak_ptr<const int> ownerToken_;
    bool busySet_ = false;
    bool operationEnded_ = false;
};

/**
 * The job of project.save, project.saveAs and project.saveCopy. The product operation owns preparation (settle
 * pending edits, snapshot), the worker write (ProjectSession::executeSaveToFile, the single atomic write entry) and the
 * message-thread commit; the job adds the write envelope and the protocol result. A save reports the path change of a
 * saveAs and warns about state the file does not hold; a copy changes no product state, so its envelope records no
 * change and the job reports the written file next to the project's file and dirty flag.
 */
class ProjectSaveJob final : public ProjectOperationJob
{
public:
    ProjectSaveJob(ControlOpEnvironment environment, ProjectOperation::SaveRequest request,
                   std::shared_ptr<ProjectOperation> operation, std::function<void()> wake)
        : ProjectOperationJob(std::move(environment), std::move(operation), std::move(wake))
        , request_(std::move(request))
    {}

private:
    void takeStep() override
    {
        if (operation_->advance() != ProjectOperation::Advance::Ready)
            return;
        ControlOpContext context(environment_);
        auto* bridge = context.bridge();
        if (bridge == nullptr || bridge->projectSession() == nullptr) {
            failRun("INTERNAL", "", "the editor's project session is gone");
            return;
        }
        // The envelope starts immediately before the project takes its new file and loses its flag.
        envelope_ = std::make_unique<ControlWriteEnvelope>(context);
        if (request_.mode == ProjectSession::SaveTask::Mode::Copy) {
            // The copy wrote a file: the write had an effect the envelope records, no request restores it
            // (IRREVERSIBLE, without a subject: the copy changes no project state), and the project file does
            // not hold the state the warning names.
            envelope_->markEffective();
            envelope_->setNotUndoable("no_upstream_undo");
            envelope_->addWarning("NOT_SAVED_IN_PROJECT", JsonValue(), notSavedInProjectWarningData());
        } else {
            envelope_->markEffective();
            envelope_->setNotUndoable("no_upstream_undo");
            addProjectIrreversible(*envelope_);
            if (request_.replacingAnother) {
                auto path = JsonValue::object();
                path.appendMember("path", controlJsonText(utf8PathOf(request_.target), kMaxPathCodePoints));
                auto data = path;
                envelope_->addWarning("OVERWROTE_OTHER_PROJECT", std::move(path), std::move(data));
            }
            envelope_->addWarning("NOT_SAVED_IN_PROJECT", JsonValue(), notSavedInProjectWarningData());
        }
        operation_->commit();
    }

    void complete(const ProjectOperation::Result& result) override
    {
        jassert(currentRun_ != nullptr);
        if (result.outcome == ProjectOperation::Outcome::Cancelled) {
            finishRun();
            currentRun_->cancel();
            return;
        }
        if (result.outcome == ProjectOperation::Outcome::Failed) {
            if (result.facts.copy) {
                // The copy never replaces a file: the write entry says when one appeared at the target.
                if (result.error.context == "target_exists") {
                    failRun("ALREADY_EXISTS", "target_exists", "a file appeared at the target and was not replaced");
                    return;
                }
                AppLogger::logNoThrow("control API: project copy: OpenTune could not write the project file");
                failRun("IO_ERROR", "write_failed",
                        "OpenTune could not copy the project's media or write the project file");
                return;
            }
            // NoReplace: a project file appeared at the target of a save that confirmed no replacement.
            if (result.error.context == "target_exists") {
                failRun("INVALID_ARGUMENT", "confirm_required",
                        "a project file appeared at the target and was not replaced");
                return;
            }
            AppLogger::logNoThrow("control API: project save: OpenTune could not write the project file");
            failRun("IO_ERROR", "write_failed", "OpenTune could not write the project file");
            return;
        }

        ControlOpContext context(environment_);
        if (result.facts.copy) {
            auto encoded = copyResult(context, result.facts);
            finishRun();
            currentRun_->succeed(std::move(encoded));
            return;
        }
        if (auto* bridge = ownedBridge())
            bridge->onProjectSaved();
        const auto target = utf8PathOf(result.facts.target);
        if (result.facts.saveAs && result.facts.pathChanged) {
            const auto previousPath =
                result.facts.previousHadPath ? utf8PathOf(result.facts.previousFile) : std::string();
            envelope_->addChange("project", projectRef(), JsonValue::string("Project file"),
                                 pathFields(previousPath, target));
        }
        ControlJobResult encoded(envelope_->committed(context));
        encoded.append("path", controlJsonText(target, kMaxPathCodePoints));
        encoded.append("sizeBytes", JsonValue::integer(result.facts.sizeBytes));
        finishRun();
        currentRun_->succeed(std::move(encoded));
    }

    ControlJobResult copyResult(ControlOpContext& context, const ProjectOperation::Facts& facts)
    {
        auto envelope = envelope_->committed(context);
        if (!facts.hasProjectPath) {
            JsonValue nullReasons = JsonValue::object();
            if (const JsonValue* existing = envelope.find("nullReasons"); existing != nullptr && existing->isObject())
                nullReasons = *existing;
            nullReasons.set("projectPath", JsonValue::string("no_project_path"));
            envelope.set("nullReasons", std::move(nullReasons));
        }
        ControlJobResult result(std::move(envelope));
        result.append("path", controlJsonText(utf8PathOf(facts.target), kMaxPathCodePoints));
        result.append("sizeBytes", JsonValue::integer(facts.sizeBytes));
        result.append("projectPath", facts.hasProjectPath
            ? controlJsonText(utf8PathOf(facts.projectFile), kMaxPathCodePoints)
            : JsonValue());
        result.append("projectDirty", JsonValue::boolean(facts.projectDirty));
        return result;
    }

    ProjectOperation::SaveRequest request_;
    std::unique_ptr<ControlWriteEnvelope> envelope_;
};

/** One entry of the created or removed list of an open: a placement or a content. */
struct ListedEntity
{
    bool placement = false;
    std::uint64_t placementId = 0;
    std::string handle;
    std::string label;
    /** The live placement of a placement entity: the token fact of a created one. */
    ControlPlacementRef placementRef;
    /** A content's versions, captured with the list. */
    bool hasContent = false;
    ControlContentVersions versions;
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
        entity.placementRef = placement;
        out.push_back(std::move(entity));
    }
    for (const auto& key : controlLiveContents(context)) {
        ListedEntity entity;
        entity.handle = controlContentId(context, key);
        entity.label = "Content";
        if (const auto snapshot = controlLiveSnapshot(context, key)) {
            entity.versions = controlContentVersions(entity.handle, *snapshot);
            entity.hasContent = true;
        }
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
std::vector<SkippedMedia> skippedMediaOf(const std::vector<ProjectSession::SkippedMedia>& skippedMedia)
{
    std::vector<SkippedMedia> out;
    out.reserve(skippedMedia.size());
    for (const auto& media : skippedMedia)
        out.push_back({media.path.toStdString(), media.missing ? "missing" : "unreadable"});
    return out;
}

/** Lists at most kMaxListedEntries entities in the created or removed list of the result and records the
    contents among them as facts (the revisionDiff lists only those). Returns how many were left out. */
std::size_t reportEntities(ControlWriteEnvelope& envelope, const std::vector<ListedEntity>& entities, bool created)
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
        if (entity.placement) {
            if (created)
                envelope.touchPlacement(entity.placementRef);
        } else if (entity.hasContent) {
            envelope.contentChanged(created ? std::nullopt : std::optional<ControlContentVersions>(entity.versions),
                                    created ? std::optional<ControlContentVersions>(entity.versions) : std::nullopt,
                                    true);
        }
    }
    return entities.size() - listed;
}

/**
 * The job of project.open. The product operation owns preparation (settle pending edits, capture the admission
 * policy), the worker read (ProjectSession::prepareOpen) and the message-thread commit
 * (ProjectSession::commitPreparedOpen); the job drives cancellation (until the file is prepared), lets the editor
 * refresh through its owner and encodes the open as the write envelope of the replaced project. The media the owner
 * could not load are its result (ProjectSession::OpenedProjectFacts).
 */
class ProjectOpenJob final : public ProjectOperationJob
{
public:
    using ProjectOperationJob::ProjectOperationJob;

private:
    void takeStep() override
    {
        if (currentRun_->cancelRequested()) {
            // The open project has not been touched yet; the worker's result is not used.
            operation_->cancel();
            return;
        }
        const auto advance = operation_->advance();
        if (advance != ProjectOperation::Advance::Ready)
            return;
        ControlOpContext context(environment_);
        auto* bridge = context.bridge();
        if (bridge == nullptr || bridge->projectSession() == nullptr) {
            failRun("INTERNAL", "", "the editor's project session is gone");
            return;
        }
        // Cancellable until the file was read and prepared; from here the project is replaced.
        if (!currentRun_->endCancellability()) {
            operation_->cancel();
            return;
        }
        // The envelope starts immediately before the project is replaced.
        envelope_ = std::make_unique<ControlWriteEnvelope>(context);
        envelope_->watchArrangement(controlArrangementRevision(context));
        envelope_->watchTrackState(controlTrackStateVersion(context));
        auto& processor = context.processor();
        const auto& undoManager = processor.getUndoManager();
        undoCount_ = undoManager.cursor();
        redoCount_ = undoManager.size() - undoManager.cursor();
        // The tracks shown now, to tell what the open adds to the view.
        const auto* shownArrangement = processor.getStandaloneArrangement();
        shownBefore_ = shownArrangement != nullptr ? shownArrangement->getVisibleTrackCount() : 0;
        // What is removed: every clip and content of the project, with the handles of the epoch that ends now.
        removed_ = listWorld(context);
        operation_->commit();
    }

    void complete(const ProjectOperation::Result& result) override
    {
        jassert(currentRun_ != nullptr);
        if (result.outcome == ProjectOperation::Outcome::Cancelled) {
            finishRun();
            currentRun_->cancel();
            return;
        }
        if (result.outcome == ProjectOperation::Outcome::Failed) {
            if (result.phase == ProjectOperation::Phase::Worker) {
                AppLogger::logNoThrow("control API: project open: OpenTune could not read the project file");
                failRun("IO_ERROR", "read_failed", "OpenTune could not read the file as a project");
                return;
            }
            if (result.error.context == "project_dirty") {
                failRun("UNSAVED_CHANGES", "project_dirty", "the project changed while the file was read");
                return;
            }
            AppLogger::logNoThrow("control API: project open: OpenTune could not commit the project");
            failRun("INTERNAL", "", "OpenTune could not commit the project");
            return;
        }

        ControlOpContext context(environment_);
        auto& processor = context.processor();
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
            for (int track = shownBefore_; track < arrangement->getVisibleTrackCount(); ++track)
                revealed.push_back(track);
        if (auto* bridge = ownedBridge())
            bridge->onProjectReloaded();
        encodeOpenResult(context, result.facts, created, revealed);
    }

    void encodeOpenResult(ControlOpContext& context, const ProjectOperation::Facts& facts,
                          const std::vector<ListedEntity>& created, const std::vector<int>& revealed)
    {
        const bool hadPath = facts.previousHadPath;
        const auto previousPath = hadPath ? utf8PathOf(facts.previousFile) : std::string();
        const auto openedFile = utf8PathOf(facts.target);
        const bool wasDirty = facts.wasDirty;
        const bool discarded = wasDirty && facts.discardUnsaved;
        const auto factsMedia = skippedMediaOf(facts.skippedMedia);

        envelope_->addChange("project", projectRef(), JsonValue::string("Project file"),
                             pathFields(previousPath, openedFile));
        reportEntities(*envelope_, removed_, false);
        const auto omittedCreated = reportEntities(*envelope_, created, true);
        const auto omittedRemoved = removed_.size() > kMaxListedEntries ? removed_.size() - kMaxListedEntries : 0;
        if (!revealed.empty()) {
            // The tracks the opened project adds to the view have no revert recipe or IRREVERSIBLE warning of their
            // own; the open as a whole carries its revert recipe or IRREVERSIBLE warning below.
            auto trackIds = JsonValue::array();
            for (const int track : revealed)
                trackIds.append(JsonValue::integer(track));
            auto effect = JsonValue::object();
            effect.appendMember("trackIds", std::move(trackIds));
            effect.appendMember("revert", JsonValue());
            envelope_->addSideEffect("tracksRevealed", std::move(effect));
        }

        // The revert recipe opens the previous file again; it carries no consent member, so after any later change the
        // dirty check keeps it from overwriting work. Nothing restores a project that had no file or whose changes
        // were discarded.
        JsonValue revert;
        if (hadPath && !wasDirty) {
            auto params = JsonValue::object();
            params.appendMember("path", controlJsonText(previousPath, kMaxPathCodePoints));
            revert = controlRevertRecipe("project.open", std::move(params));
        }
        const bool revertible = !revert.isNull();
        envelope_->setNotUndoable("no_upstream_undo", std::move(revert));
        if (!revertible)
            addProjectIrreversible(*envelope_);
        auto missing = JsonValue::array();
        for (const auto& media : factsMedia)
            if (media.reason == "missing")
                missing.append(controlJsonText(media.path, kMaxPathCodePoints));
        if (missing.size() != 0) {
            auto data = JsonValue::object();
            data.appendMember("paths", std::move(missing));
            envelope_->addWarning("MEDIA_MISSING", JsonValue(), std::move(data));
        }

        int placementCount = 0;
        int contentCount = 0;
        for (const auto& entity : created)
            (entity.placement ? placementCount : contentCount) += 1;
        bool derived = false;

        ControlJobResult result(envelope_->committed(context));
        result.append("path", controlJsonText(openedFile, kMaxPathCodePoints));
        auto previous = JsonValue::object();
        previous.appendMember("path", hadPath ? controlJsonText(previousPath, kMaxPathCodePoints) : JsonValue());
        previous.appendMember("dirty", JsonValue::boolean(wasDirty));
        previous.appendMember("discarded", JsonValue::boolean(discarded));
        result.append("previous", std::move(previous));
        auto restored = JsonValue::object();
        restored.appendMember("placementCount", JsonValue::integer(placementCount));
        restored.appendMember("contentCount", JsonValue::integer(contentCount));
        restored.appendMember("visibleTrackCount", JsonValue::integer(controlVisibleTrackCount(context, derived)));
        result.append("restored", std::move(restored));
        auto skipped = JsonValue::object();
        auto media = JsonValue::array();
        for (const auto& entry : factsMedia) {
            auto item = JsonValue::object();
            item.appendMember("path", controlJsonText(entry.path, kMaxPathCodePoints));
            item.appendMember("reason", JsonValue::string(entry.reason));
            media.append(std::move(item));
        }
        skipped.appendMember("media", std::move(media));
        skipped.appendMember("placementCount",
                             JsonValue::integer(std::max(0, facts.filePlacementCount - placementCount)));
        result.append("skipped", std::move(skipped));
        auto cleared = JsonValue::object();
        cleared.appendMember("undoCount", JsonValue::integer(undoCount_));
        cleared.appendMember("redoCount", JsonValue::integer(redoCount_));
        result.append("historyCleared", std::move(cleared));
        auto omitted = JsonValue::object();
        omitted.appendMember("created", JsonValue::integer(static_cast<std::int64_t>(omittedCreated)));
        omitted.appendMember("removed", JsonValue::integer(static_cast<std::int64_t>(omittedRemoved)));
        result.append("omittedCount", std::move(omitted));
        finishRun();
        currentRun_->succeed(std::move(result));
    }

    std::unique_ptr<ControlWriteEnvelope> envelope_;
    int undoCount_ = 0;
    int redoCount_ = 0;
    int shownBefore_ = 0;
    std::vector<ListedEntity> removed_;
};

// ---- Starting the project jobs -------------------------------------------------------------------

/** Starts project.save, project.saveAs or project.saveCopy through the job skeleton: the product operation prepares
    the snapshot on the message thread, the same worker entry writes it. */
Result<JsonValue> startProjectSave(ControlOpContext& context, const ProjectParts& parts,
                                   const ProjectOperation::SaveRequest& request)
{
    ControlJobStart start;
    start.kind = request.mode == ProjectSession::SaveTask::Mode::Copy ? JobKind::ProjectCopy
                                                                      : JobKind::ProjectSave;
    start.prepare = [parts, request](ControlOpContext& prepareContext) -> Result<std::shared_ptr<ControlJobTask>> {
        auto operation = std::make_shared<ProjectOperation>(*parts.session, *parts.pool,
                                                            [bridge = parts.bridge] { bridge->settlePendingProjectEdits(); });
        const auto prepared = operation->prepareSave(request);
        if (!prepared.ok())
            return controlOpError("INTERNAL", "project_incomplete", prepared.error().context);
        auto job = std::make_shared<ProjectSaveJob>(prepareContext.environment(), request, std::move(operation),
                                                    prepareContext.jobs()->wakeCallback());
        return std::shared_ptr<ControlJobTask>(std::move(job));
    };
    return controlStartJob(context, std::move(start));
}

/** Starts project.open through the job skeleton: the product operation captures the admission policy and reads the
    file on the worker; an open with unsaved changes needs the caller's discardUnsaved to proceed. */
Result<JsonValue> startProjectOpen(ControlOpContext& context, const ProjectParts& parts, const juce::File& file,
                                   bool discardUnsaved)
{
    ControlJobStart start;
    start.kind = JobKind::ProjectOpen;
    start.prepare = [parts, file, discardUnsaved](ControlOpContext& prepareContext)
        -> Result<std::shared_ptr<ControlJobTask>> {
        auto operation = std::make_shared<ProjectOperation>(*parts.session, *parts.pool,
                                                            [bridge = parts.bridge] { bridge->settlePendingProjectEdits(); });
        const auto admission = operation->prepareOpen({file, discardUnsaved});
        // Opening never saves and never discards changes the caller did not give up.
        if (admission.wasDirty && !discardUnsaved)
            return controlOpError("UNSAVED_CHANGES", "project_dirty",
                                  "the project has unsaved changes, and discardUnsaved was not given");
        auto job = std::make_shared<ProjectOpenJob>(prepareContext.environment(), std::move(operation),
                                                    prepareContext.jobs()->wakeCallback());
        return std::shared_ptr<ControlJobTask>(std::move(job));
    };
    return controlStartJob(context, std::move(start));
}

// ---- project.save --------------------------------------------------------------------------------

Result<JsonValue> runSave(ControlOpContext& context, const ControlNoParams&)
{
    const auto parts = projectParts(context);
    if (!parts.ok())
        return parts.error();
    if (auto busy = controlCheckBusy(context))
        return *busy;
    if (!parts.value().session->hasProjectPath())
        return controlOpError("INVALID_ARGUMENT", "no_project_path", "the project was never saved and has no file");
    ProjectOperation::SaveRequest request;
    request.target = parts.value().session->getCurrentProjectFile();
    return startProjectSave(context, parts.value(), request);
}

// ---- project.saveAs ------------------------------------------------------------------------------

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
    if (!controlPathEndsWith(params.path, ".otproj"))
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

    ProjectOperation::SaveRequest request;
    request.target = target;
    request.mode = ProjectSession::SaveTask::Mode::Save;
    request.policy = targetExists ? ProjectSession::SavePolicy::Replace : ProjectSession::SavePolicy::NoReplace;
    request.saveAs = true;
    request.pathChanged = !sameCurrent;
    request.replacingAnother = targetExists && !sameCurrent;
    return startProjectSave(context, parts.value(), request);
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
    if (!controlPathEndsWith(params.path, ".otproj"))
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

    ProjectOperation::SaveRequest request;
    request.target = target;
    request.mode = ProjectSession::SaveTask::Mode::Copy;
    request.policy = ProjectSession::SavePolicy::NoReplace;
    return startProjectSave(context, parts.value(), request);
}

// ---- project.open --------------------------------------------------------------------------------

Result<JsonValue> runOpen(ControlOpContext& context, const PathParams& params)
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
    if (!controlPathEndsWith(params.path, ".otproj"))
        return controlOpError("INVALID_ARGUMENT", "path_bad_extension", "a project file ends in .otproj");
    const auto file = fileOf(params.path);
    if (!file.existsAsFile())
        return controlOpError("NOT_FOUND", "file_not_found", "no file exists at the path");
    return startProjectOpen(context, parts.value(), file, params.consent);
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
        auto pair = controlFieldJson(std::move(paths), JsonValue::array(), nullptr);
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
    table.add(controlWriteMethod<ControlNoParams>("project.save", {"project.io"}, controlParseNoParams, runSave));
    table.add(controlWriteMethod<PathParams>("project.saveAs", {"project.io"}, parseSaveAs, runSaveAs));
    table.add(controlWriteMethod<PathParams>("project.open", {"project.io"}, parseOpen, runOpen));
    table.add(controlWriteMethod<ControlNoParams>("project.clearRecent", {"project.io"},
                                                  controlParseNoParams, runClearRecent));
    table.add(controlWriteMethod<PathParams>("project.saveCopy", {"project.copy"}, parseSaveCopy, runSaveCopy));
}

} // namespace OpenTune
