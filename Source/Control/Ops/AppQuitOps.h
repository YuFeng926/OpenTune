// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

namespace OpenTune {

class ControlMethodTable;

/**
 * Registers app.quit (capability app.quit).
 *
 * The call ends OpenTune the way the window's close button does (the JUCE Standalone window: the plug-in state is
 * saved, then the application quits through JUCEApplicationBase::quit()), so the normal shutdown runs: the control
 * service stops, the listener closes and the discovery file is deleted. The call never saves the project or asks the
 * user; a dirty project requires explicit discardUnsaved authorization, which reaches the final close path.
 *
 * Preflight is read-only: refusals report executed: false and do not cancel any job.
 * 1. SHUTTING_DOWN, answered by the dispatcher before the method starts;
 * 2. UNSUPPORTED if there is no editor or the bridge cannot close the window;
 * 3. BUSY for a gesture, modal dialog, UI import, export or project operation not owned by a cancellable
 *    control job, then for any non-cancellable job;
 * 4. UNSAVED_CHANGES(project_dirty) for a dirty project without discardUnsaved authorization. A bridge that
 *    cannot report project information returns UNSUPPORTED at this check.
 *
 * Passing preflight commits the quit. On the message thread app.quit requests cancellation of cancellable
 * jobs and runs one step of each requested cancellation, including prior job.cancel requests. The control
 * service stops after the reply, destroying and joining any work that still needs to finish.
 *
 * The result is {quitting, discardedUnsavedChanges, projectPath, exitDeadlineMs, warnings, nullReasons?}, not a write
 * envelope: the instance is going away, so there is no revision vector, undo or revert to report. Discarding changes
 * adds the warning IRREVERSIBLE with the project as its subject; a project that was never saved has projectPath null
 * with the reason no_project_path.
 *
 * The method returns the result first and quits afterwards. It hands the exit step to the dispatcher
 * (ControlOpContext::endInstanceAfterReply()), which answers every other request with SHUTTING_DOWN from then on and
 * runs the step on the message thread after the complete reply including LF is written. Send failure and connection
 * closure also finish the accepted quit request; slow readers use the connection's bounded final flush. The step
 * stops the control service (connections close, the discovery file goes) and then asks the bridge to close the window
 * (StandaloneUiControl::requestQuit()), with the discard authorization already checked above. The call never stops the
 * service itself while it runs on behalf of a request.
 *
 * If the editor has gone or its window declines the close, the service has already stopped and the log records the
 * window's outcome. An exit post rejected during application teardown is covered by the application's own shutdown.
 */
void registerAppQuitOps(ControlMethodTable& table);

} // namespace OpenTune
