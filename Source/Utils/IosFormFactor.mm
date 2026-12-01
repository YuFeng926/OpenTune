#include "IosFormFactor.h"

#include <juce_core/juce_core.h>

#if JUCE_IOS
#import <UIKit/UIKit.h>

namespace OpenTune {

IosFormFactor currentIosFormFactor()
{
    return UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPhone
        ? IosFormFactor::Phone
        : IosFormFactor::Pad;
}

} // namespace OpenTune
#endif
