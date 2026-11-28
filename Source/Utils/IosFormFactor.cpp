#include "IosFormFactor.h"

#include <juce_core/juce_core.h>

#if !JUCE_IOS
namespace OpenTune {
IosFormFactor currentIosFormFactor() { return IosFormFactor::Pad; }
}
#endif
