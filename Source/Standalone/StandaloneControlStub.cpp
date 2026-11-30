// SPDX-License-Identifier: AGPL-3.0-or-later
#include "Standalone/StandaloneControlFactory.h"
#include "Standalone/StandaloneProcessorControl.h"
#include "Standalone/StandaloneUiControl.h"

namespace OpenTune {

// This build contains no control API: both factories answer nullptr, which the product treats as "nothing to
// control". cmake/OpenTuneControl.cmake compiles this file instead of the API sources when the option is off.
std::unique_ptr<StandaloneProcessorControl> makeProcessorControl(OpenTuneAudioProcessor&)
{
    return nullptr;
}

std::unique_ptr<StandaloneUiControl> makeUiControl(OpenTuneAudioProcessorEditor&)
{
    return nullptr;
}

} // namespace OpenTune
