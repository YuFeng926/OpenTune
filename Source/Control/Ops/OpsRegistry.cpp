// SPDX-License-Identifier: AGPL-3.0-or-later
#include "OpsRegistry.h"

#include "AppQuitOps.h"
#include "AppReadOps.h"
#include "ArrangementOps.h"
#include "AudioDeviceOps.h"
#include "ContentDetailsOps.h"
#include "ContentEditOps.h"
#include "ContentReadOps.h"
#include "ContentTuneOps.h"
#include "ExportOps.h"
#include "ImportOps.h"
#include "JobOps.h"
#include "PrefsOps.h"
#include "ProjectOps.h"
#include "ProjectReadOps.h"
#include "SelectionOps.h"
#include "SessionOps.h"
#include "TimingOps.h"
#include "TrackOps.h"
#include "TransportOps.h"
#include "UiOps.h"
#include "UndoOps.h"
#include "WorkspaceOps.h"

#include "Control/ContentHandles.h"

#include <juce_events/juce_events.h>

#include <algorithm>

namespace OpenTune {

namespace {

/** Context of an error that changed nothing, and of one after a change (executed true). Same length. */
constexpr std::string_view kErrorContextPrefix = "otcp:";
constexpr std::string_view kErrorAfterChangePrefix = "otcp!";

Error makeOpError(std::string_view prefix, std::string_view kind, std::string_view reason, std::string detail)
{
    std::string context(prefix);
    context.append(kind).append(":").append(reason);
    return Error(ErrorCode::UnknownError, std::move(detail), std::move(context));
}

} // namespace

void registerControlMethods(ControlMethodTable& table)
{
    // One line per group, including session.hello. The order matters: session.hello and session.info list
    // capabilities in the order of their first registration (session.v1 first).
    registerSessionOps(table);        // session.hello, session.info
    registerProjectReadOps(table);    // project.get, transport.get
    registerContentReadOps(table);    // content.getNotes, content.getPitchCurve, content.segmentNotes
    registerContentDetailsOps(table); // content.getDetails
    registerAppReadOps(table);        // prefs.get, app.getLog
    registerJobOps(table);            // job.get, job.cancel
    registerImportOps(table);         // import.start
    registerExportOps(table);         // export.start
    registerUiOps(table);             // ui.getState, ui.dismiss
    registerSelectionOps(table);      // ui.setSelection
    registerWorkspaceOps(table);      // ui.setWorkspace
    registerContentTuneOps(table);    // content.setKey, content.autoTune
    registerContentEditOps(table);    // content.editNotes, content.setPitchShift
    registerUndoOps(table);           // edit.getHistory, edit.undo, edit.redo
    registerTimingOps(table);         // content.shiftTiming, content.editTimeGrid
    registerTransportOps(table);      // transport.control, transport.setTempo, transport.setLoop
    registerArrangementOps(table);    // arrangement.edit, arrangement.copy
    registerTrackOps(table);          // track.set, track.add, track.duplicate, track.delete
    registerProjectOps(table);     // project.save, project.saveAs, project.open, project.clearRecent, project.saveCopy
    registerPrefsOps(table);       // prefs.set
    registerAudioDeviceOps(table); // audio.get, audio.set
    registerAppQuitOps(table);     // app.quit
}

ControlOpContext::ControlOpContext(OpenTuneAudioProcessor& processor, StandaloneUiControl* bridge,
                                   const ControlInstanceFacts& facts, ControlJobs* jobs,
                                   std::function<StandaloneUiControl*()> bridgeAccessor)
    : processor_(processor)
    , bridge_(bridge)
    , facts_(facts)
    , jobs_(jobs)
    , bridgeAccessor_(std::move(bridgeAccessor))
    , instanceShort_(controlInstanceShort(facts.instanceId))
{}

ControlOpContext::ControlOpContext(const ControlOpEnvironment& environment)
    : ControlOpContext(*environment.processor, environment.bridge ? environment.bridge() : nullptr, environment.facts,
                       environment.jobs, environment.bridge)
{}

ControlJobs* ControlOpContext::jobs()
{
    requireMessageThread();
    return jobs_;
}

ControlOpEnvironment ControlOpContext::environment()
{
    requireMessageThread();
    ControlOpEnvironment environment;
    environment.processor = &processor_;
    environment.bridge = bridgeAccessor_;
    if (!environment.bridge) {
        // Without an accessor the bridge of this request stays the bridge of every later step.
        auto* bridge = bridge_;
        environment.bridge = [bridge] { return bridge; };
    }
    environment.facts = facts_;
    environment.jobs = jobs_;
    return environment;
}

void ControlOpContext::endInstanceAfterReply(std::function<void()> action)
{
    requireMessageThread();
    endInstanceAction_ = std::move(action);
}

void ControlOpContext::requireMessageThread()
{
    // Always on, also in release builds: content is read and changed only on the message thread.
    if (juce::MessageManager::existsAndIsCurrentThread())
        return;
    jassertfalse;
    throw ControlThreadViolation();
}

OpenTuneAudioProcessor& ControlOpContext::processor()
{
    requireMessageThread();
    return processor_;
}

StandaloneUiControl* ControlOpContext::bridge()
{
    requireMessageThread();
    return bridge_;
}

Error controlOpError(std::string_view kind, std::string_view reason, std::string detail)
{
    return makeOpError(kErrorContextPrefix, kind, reason, std::move(detail));
}

Error controlOpErrorAfterChange(std::string_view kind, std::string_view reason, std::string detail)
{
    return makeOpError(kErrorAfterChangePrefix, kind, reason, std::move(detail));
}

ControlErrorReply controlMapError(const Error& error)
{
    ControlErrorReply reply;
    const bool unchanged = error.context.compare(0, kErrorContextPrefix.size(), kErrorContextPrefix) == 0;
    const bool afterChange = error.context.compare(0, kErrorAfterChangePrefix.size(), kErrorAfterChangePrefix) == 0;
    if (unchanged || afterChange) {
        const std::string rest = error.context.substr(kErrorContextPrefix.size());
        const auto colon = rest.find(':');
        reply.kind = rest.substr(0, colon);
        reply.reason = colon == std::string::npos ? std::string() : rest.substr(colon + 1);
        reply.detail = error.message;
        reply.executed = afterChange;
        return reply;
    }
    switch (error.code) {
        case ErrorCode::InvalidParameter:
            reply.kind = "INVALID_ARGUMENT";
            reply.reason = "invalid_params";
            break;
        case ErrorCode::NotInitialized:
            reply.kind = "NOT_READY";
            break;
        case ErrorCode::ModelNotFound:
            reply.kind = "MODEL_UNAVAILABLE";
            reply.reason = "model_missing";
            break;
        case ErrorCode::ModelLoadFailed:
        case ErrorCode::SessionCreationFailed:
            reply.kind = "MODEL_UNAVAILABLE";
            reply.reason = "backend_unavailable";
            break;
        case ErrorCode::OperationCancelled:
            reply.kind = "CANCELLED";
            break;
        default:
            reply.kind = "INTERNAL";
            break;
    }
    // The fixed text of the code: an OpenTune message may contain paths or names from the project.
    reply.detail = errorCodeMessage(error.code);
    return reply;
}

void ControlMethodTable::add(ControlMethod method)
{
    const bool hello = method.checkHello != nullptr;
    const bool message = static_cast<bool>(method.run);
    const bool connection = static_cast<bool>(method.runOffMainThread);
    const bool validHandler = hello ? (!method.mainThread && !method.write && !method.parse && !message && !connection)
                                    : (method.parse && (method.mainThread ? (message && !connection)
                                                                         : (connection && !message && !method.write)));
    if (method.name.empty() || method.capabilities.empty()
        || std::any_of(method.capabilities.begin(), method.capabilities.end(),
                       [](const auto& capability) { return capability.empty(); })
        || !validHandler)
        throw std::logic_error("incomplete control method registration: " + method.name);

    const auto name = method.name;
    const auto inserted = methods_.emplace(name, std::move(method));
    if (!inserted.second)
        throw std::logic_error("duplicate control method registration: " + name);
    for (const auto& capability : inserted.first->second.capabilities)
        if (std::find(capabilities_.begin(), capabilities_.end(), capability) == capabilities_.end())
            capabilities_.push_back(capability);
}

const ControlMethod* ControlMethodTable::find(const std::string& name) const
{
    const auto method = methods_.find(name);
    return method == methods_.end() ? nullptr : &method->second;
}

} // namespace OpenTune
