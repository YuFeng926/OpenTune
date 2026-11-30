// SPDX-License-Identifier: AGPL-3.0-or-later
#include "Standalone/StandaloneControlFactory.h"

#include "ControlApiOptions.h"
#include "ControlService.h"
#include "Standalone/StandaloneProcessorControl.h"

namespace OpenTune {

namespace {

/** The processor's side of the API: the service as it was, behind the two calls the product makes on it. */
class ProcessorControl final : public StandaloneProcessorControl
{
public:
    explicit ProcessorControl(std::unique_ptr<ControlService> service) : service_(std::move(service)) {}

    void scheduleStart() override { service_->scheduleStart(); }
    void stop() override { service_->stop(); }
    void wakeJobs() override { service_->wakeJobs(); }
    void setUiControl(StandaloneUiControl* uiControl) override { service_->setUiControl(uiControl); }

private:
    std::unique_ptr<ControlService> service_;
};

} // namespace

std::unique_ptr<StandaloneProcessorControl> makeProcessorControl(OpenTuneAudioProcessor& processor)
{
    // The run-time switch: off means the same as a build without the API — nothing to control, null pointers.
    if (!controlProcessApiOptions().enabled)
        return nullptr;
    return std::make_unique<ProcessorControl>(std::make_unique<ControlService>(processor));
}

} // namespace OpenTune
