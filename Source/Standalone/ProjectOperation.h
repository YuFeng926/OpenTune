// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "Utils/Error.h"
#include "Utils/ProjectSession.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <juce_core/juce_core.h>

namespace OpenTune {

/**
 * One project operation - save, save as, save copy or open - as the product defines it: preparation on the
 * message thread (settle pending edits, snapshot the project or capture the open admission policy), file
 * I/O on a worker of the editor's project pool, commit on the message thread and exactly one completion.
 * The editor's GUI and the Control API jobs both drive this class and only add their own presentation
 * (dialogs, job state, result encoding).
 *
 * Threading: prepareSave/prepareOpen/begin/advance/commit/cancel and the completion are message thread only.
 * The worker holds only the shared state of its phase and the wake callback; it never touches the session or
 * this object. advance() never commits: when it returns Ready the caller commits on the message thread.
 * The destructor does not join, cancel or commit; a worker that is still running finishes on its own and its
 * wake finds the operation gone.
 */
class ProjectOperation final : public std::enable_shared_from_this<ProjectOperation>
{
public:
    enum class Advance
    {
        /** The worker has not finished yet (or the operation is not running). */
        Pending,
        /** The worker finished; the caller may commit(). */
        Ready,
        /** The operation is terminal (its completion has run, or it failed/cancelled). */
        Finished
    };

    enum class Outcome
    {
        Succeeded,
        Failed,
        Cancelled
    };

    enum class Phase
    {
        Worker,
        Commit
    };

    /** project.save, project.saveAs or project.saveCopy. */
    struct SaveRequest
    {
        juce::File target;
        ProjectSession::SaveTask::Mode mode = ProjectSession::SaveTask::Mode::Save;
        ProjectSession::SavePolicy policy = ProjectSession::SavePolicy::Replace;
        /** project.saveAs: the project's file becomes the target, and a path change is reported. */
        bool saveAs = false;
        /** The target is another file than the project's (or there is no file yet). */
        bool pathChanged = false;
        /** Another project file exists at the target and is replaced by this save. */
        bool replacingAnother = false;
    };

    struct OpenRequest
    {
        juce::File file;
        bool discardUnsaved = false;
    };

    /** What prepareOpen captured: the caller decides whether the open may proceed (unsaved changes need consent). */
    struct OpenAdmission
    {
        bool wasDirty = false;
        bool discardUnsaved = false;
    };

    /** The product facts of an operation, in the order the task defines them. */
    struct Facts
    {
        bool open = false;
        bool copy = false;
        bool saveAs = false;
        bool pathChanged = false;
        bool replacingAnother = false;
        bool projectChanged = false;
        bool dirtyCleared = false;
        bool hasProjectPath = false;
        bool projectDirty = false;
        bool previousHadPath = false;
        bool wasDirty = false;
        bool discardUnsaved = false;
        juce::File target;
        juce::File projectFile;
        juce::File previousFile;
        std::int64_t sizeBytes = 0;
        int filePlacementCount = 0;
        std::vector<ProjectSession::SkippedMedia> skippedMedia;
    };

    struct Result
    {
        Outcome outcome = Outcome::Failed;
        Phase phase = Phase::Worker;
        Error error;
        Facts facts;
    };

    using Completion = std::function<void(const Result&)>;

    ProjectOperation(ProjectSession& session, juce::ThreadPool& workerPool, std::function<void()> settlePendingEdits);
    ~ProjectOperation();

    ProjectOperation(const ProjectOperation&) = delete;
    ProjectOperation& operator=(const ProjectOperation&) = delete;

    /** Settles the editor's pending edits, takes the save snapshot and prepares the worker's task. No worker runs.
        On failure the operation stays Idle and no SaveTask exists: the caller must not begin(). */
    OpenTune::Result<void> prepareSave(const SaveRequest& request);

    /** Settles the editor's pending edits and captures the open admission policy. Does not read the file, check
        existence or dirty state, check busy or commit. */
    OpenAdmission prepareOpen(const OpenRequest& request);

    /** Starts the worker once for a prepared operation and stores the completion that is called once, on the
        message thread, when the operation reaches Succeeded, Failed or Cancelled. wake is called from the worker
        after the result is written. */
    void begin(std::function<void()> wake, Completion completion);

    /** Advances the operation from the message thread without committing. Ready when the worker succeeded and
        commit() may be called; Finished when the operation became terminal (worker failure, or completion ran). */
    Advance advance();

    /** Commits a Ready operation on the message thread and completes it once. Does nothing otherwise. */
    void commit();

    /** Ends an operation that has not completed yet as Cancelled, once; whatever the worker produces later is
        ignored. Does nothing after the operation is terminal. */
    void cancel();

private:
    enum class State
    {
        Idle,
        Prepared,
        Running,
        Ready,
        Done
    };

    /** What the save worker leaves for advance(): written before done is set. */
    struct SaveShared
    {
        std::atomic<bool> done{false};
        OpenTune::Result<void> result;
    };

    /** What the open worker leaves for advance(): written before done is set. */
    struct OpenShared
    {
        std::atomic<bool> done{false};
        std::optional<OpenTune::Result<ProjectSession::PreparedOpen>> result;
    };

    void fillPreCommitFacts();
    void capturePostCommitFacts();
    void finish(Result result);

    ProjectSession& session_;
    juce::ThreadPool& workerPool_;
    std::function<void()> settlePendingEdits_;
    Completion completion_;
    State state_ = State::Idle;
    Facts facts_;

    // Save request
    ProjectSession::SaveTask saveTask_;
    ProjectSession::SavePolicy savePolicy_ = ProjectSession::SavePolicy::Replace;
    ProjectSession::SaveTask::Mode saveMode_ = ProjectSession::SaveTask::Mode::Save;
    std::uint64_t saveGeneration_ = 0;

    // Open request
    Language openLanguage_ = Language::Chinese;
    ProjectSession::OpenCommitPolicy openPolicy_{};
    ProjectSession::PreparedOpen prepared_;

    std::shared_ptr<SaveShared> saveShared_;
    std::shared_ptr<OpenShared> openShared_;
};

} // namespace OpenTune
