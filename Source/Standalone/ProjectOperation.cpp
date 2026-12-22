// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ProjectOperation.h"

#include "Utils/LocalizationManager.h"

#include <algorithm>
#include <utility>

namespace OpenTune {

namespace {

int placementCountOf(const ProjectSnapshot& snapshot)
{
    int count = 0;
    for (const auto& track : snapshot.tracks)
        count += static_cast<int>(track.placements.size());
    return count;
}

} // namespace

ProjectOperation::ProjectOperation(ProjectSession& session, juce::ThreadPool& workerPool,
                                   std::function<void()> settlePendingEdits)
    : session_(session)
    , workerPool_(workerPool)
    , settlePendingEdits_(std::move(settlePendingEdits))
{}

ProjectOperation::~ProjectOperation() = default;

OpenTune::Result<void> ProjectOperation::prepareSave(const SaveRequest& request)
{
    jassert(state_ == State::Idle);
    settlePendingEdits_();
    facts_ = Facts{};
    auto prepared = session_.prepareSave(request.target, request.mode);
    if (!prepared.ok())
        return OpenTune::Result<void>::failure(prepared.error());
    facts_.target = request.target;
    facts_.copy = request.mode == ProjectSession::SaveTask::Mode::Copy;
    facts_.saveAs = request.saveAs;
    facts_.pathChanged = request.pathChanged;
    facts_.replacingAnother = request.replacingAnother;
    facts_.projectChanged = !facts_.copy;
    saveTask_ = std::move(prepared).value();
    saveMode_ = request.mode;
    savePolicy_ = request.policy;
    saveGeneration_ = saveTask_.dirtyGeneration;
    state_ = State::Prepared;
    return OpenTune::Result<void>::success();
}

ProjectOperation::OpenAdmission ProjectOperation::prepareOpen(const OpenRequest& request)
{
    jassert(state_ == State::Idle);
    settlePendingEdits_();
    facts_ = Facts{};
    facts_.open = true;
    facts_.projectChanged = true;
    facts_.target = request.file;
    facts_.discardUnsaved = request.discardUnsaved;
    openLanguage_ = LocalizationManager::getInstance().resolveLanguage();
    openPolicy_ = session_.captureOpenCommitPolicy(request.discardUnsaved);
    facts_.wasDirty = openPolicy_.wasDirty;
    state_ = State::Prepared;
    return {openPolicy_.wasDirty, openPolicy_.discardUnsaved};
}

void ProjectOperation::begin(std::function<void()> wake, Completion completion)
{
    jassert(state_ == State::Prepared);
    if (state_ != State::Prepared)
        return;
    completion_ = std::move(completion);
    state_ = State::Running;
    if (facts_.open) {
        auto shared = std::make_shared<OpenShared>();
        openShared_ = shared;
        const auto file = facts_.target;
        const auto language = openLanguage_;
        workerPool_.addJob([shared, file, language, wake = std::move(wake)]() mutable {
            shared->result.emplace(ProjectSession::prepareOpen(file, language));
            shared->done.store(true, std::memory_order_release);
            wake();
        });
        return;
    }
    auto shared = std::make_shared<SaveShared>();
    saveShared_ = shared;
    workerPool_.addJob([shared, task = std::move(saveTask_), policy = savePolicy_, wake = std::move(wake)]() mutable {
        shared->result = ProjectSession::executeSaveToFile(task, policy);
        shared->done.store(true, std::memory_order_release);
        wake();
    });
}

ProjectOperation::Advance ProjectOperation::advance()
{
    if (state_ == State::Done)
        return Advance::Finished;
    if (state_ == State::Ready)
        return Advance::Ready;
    if (state_ != State::Running)
        return Advance::Pending;

    if (facts_.open) {
        if (!openShared_->done.load(std::memory_order_acquire))
            return Advance::Pending;
        auto& workerResult = *openShared_->result;
        if (!workerResult.ok()) {
            fillPreCommitFacts();
            Result failed;
            failed.outcome = Outcome::Failed;
            failed.phase = Phase::Worker;
            failed.error = workerResult.error();
            failed.facts = facts_;
            finish(std::move(failed));
            return Advance::Finished;
        }
        prepared_ = std::move(workerResult).value();
        state_ = State::Ready;
        return Advance::Ready;
    }

    if (!saveShared_->done.load(std::memory_order_acquire))
        return Advance::Pending;
    if (!saveShared_->result.ok()) {
        fillPreCommitFacts();
        Result failed;
        failed.outcome = Outcome::Failed;
        failed.phase = Phase::Worker;
        failed.error = saveShared_->result.error();
        failed.facts = facts_;
        finish(std::move(failed));
        return Advance::Finished;
    }
    state_ = State::Ready;
    return Advance::Ready;
}

void ProjectOperation::commit()
{
    jassert(state_ == State::Ready);
    if (state_ != State::Ready)
        return;
    fillPreCommitFacts();
    if (facts_.open) {
        facts_.filePlacementCount = placementCountOf(prepared_.snapshot);
        auto committed = session_.commitPreparedOpen(std::move(prepared_), openPolicy_);
        if (!committed.ok()) {
            Result failed;
            failed.outcome = Outcome::Failed;
            failed.phase = Phase::Commit;
            failed.error = committed.error();
            failed.facts = facts_;
            finish(std::move(failed));
            return;
        }
        facts_.skippedMedia = std::move(committed).value().skippedMedia;
    } else if (!facts_.copy) {
        session_.commitSave(facts_.target, saveMode_, saveGeneration_);
    }
    capturePostCommitFacts();
    Result succeeded;
    succeeded.outcome = Outcome::Succeeded;
    succeeded.phase = Phase::Commit;
    succeeded.facts = facts_;
    finish(std::move(succeeded));
}

void ProjectOperation::cancel()
{
    if (state_ == State::Done)
        return;
    Result cancelled;
    cancelled.outcome = Outcome::Cancelled;
    cancelled.phase = Phase::Worker;
    cancelled.facts = facts_;
    finish(std::move(cancelled));
}

void ProjectOperation::fillPreCommitFacts()
{
    facts_.previousHadPath = session_.hasProjectPath();
    facts_.previousFile = facts_.previousHadPath ? session_.getCurrentProjectFile() : juce::File();
    if (!facts_.open)
        facts_.wasDirty = session_.isDirty();
}

void ProjectOperation::capturePostCommitFacts()
{
    facts_.hasProjectPath = session_.hasProjectPath();
    facts_.projectFile = facts_.hasProjectPath ? session_.getCurrentProjectFile() : juce::File();
    facts_.projectDirty = session_.isDirty();
    facts_.sizeBytes = std::max<juce::int64>(0, facts_.target.getSize());
    facts_.dirtyCleared = !facts_.open && !facts_.copy && facts_.wasDirty && !facts_.projectDirty;
}

void ProjectOperation::finish(Result result)
{
    state_ = State::Done;
    if (!completion_)
        return;
    auto completion = std::move(completion_);
    auto keepAlive = shared_from_this();
    completion(result);
}

} // namespace OpenTune
