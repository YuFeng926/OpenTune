// SPDX-License-Identifier: AGPL-3.0-or-later
#include "Standalone/StandaloneControlFactory.h"

#include "ControlApiOptions.h"
#include "Standalone/ControlEditorBridge.h"
#include "Standalone/StandaloneUiControl.h"

namespace OpenTune {

std::unique_ptr<StandaloneUiControl> makeUiControl(OpenTuneAudioProcessorEditor& editor)
{
    // The same run-time switch as makeProcessorControl(): a run that has no API has no editor side either, and
    // the product's null check covers both reasons.
    if (!controlProcessApiOptions().enabled)
        return nullptr;
    return std::make_unique<ControlEditorBridge>(editor);
}

} // namespace OpenTune
