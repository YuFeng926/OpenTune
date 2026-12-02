#include "TimeCoordinate.h"

#include <juce_core/juce_core.h>

namespace OpenTune::TimeCoordinate {

double monotonicMilliseconds() noexcept
{
    return juce::Time::getMillisecondCounterHiRes();
}

} // namespace OpenTune::TimeCoordinate
