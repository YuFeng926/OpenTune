// SPDX-License-Identifier: AGPL-3.0-or-later
// The project lifecycle entry points shared by the editor and Control API jobs.
#include "ControlEditorBridge.h"

#include "PluginEditor.h"

namespace OpenTune {

void ControlEditorBridge::onProjectReloaded()
{
    editor_.finishProjectOpen();
}

void ControlEditorBridge::onProjectSaved()
{
    editor_.finishProjectSave();
}

void ControlEditorBridge::settlePendingProjectEdits()
{
    editor_.settlePendingProjectEdits();
}

void ControlEditorBridge::setProjectOperationRunning(bool running)
{
    // The flag that rejectProjectOperationIfBusy() checks, which saveProject, openProjectFile and the file commands set
    // for the duration of their own project operation.
    editor_.projectOperationBusy_ = running;
    // As at the ends of startOpenProject: a first-run overlay that the operation held back can start now.
    if (!running) {
        editor_.maybeStartOnboarding();
        editor_.updateDemoTour();
    }
}

} // namespace OpenTune
