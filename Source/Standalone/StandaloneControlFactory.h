// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <memory>

namespace OpenTune {

class OpenTuneAudioProcessor;
class OpenTuneAudioProcessorEditor;
class StandaloneProcessorControl;
class StandaloneUiControl;

/**
 * The two halves of the Standalone control API as the product sees them.
 *
 * Both factories answer nullptr when the product has nothing to control: a build without the API (the stub
 * in Source/Standalone/StandaloneControlStub.cpp) and a run that does not switch it on (neither factory
 * creates its half then, so the two null pointers always agree). Product code never asks why: it checks the
 * pointer and does nothing when it is null.
 *
 * makeProcessorControl() is called once at the end of the processor constructor, makeUiControl() once at the
 * end of the editor constructor; the editor unregisters its side before it is destroyed.
 */
std::unique_ptr<StandaloneProcessorControl> makeProcessorControl(OpenTuneAudioProcessor& processor);

/** The editor's side of the API. It registers itself with the processor's StandaloneProcessorControl. Must be
    destroyed before the editor's state it reads. */
std::unique_ptr<StandaloneUiControl> makeUiControl(OpenTuneAudioProcessorEditor& editor);

} // namespace OpenTune
