#pragma once

namespace OpenTune {

// 一个 iOS 包里的两套界面。Phone 与 Pad 在运行时按设备选择，不分成两个 target。
enum class IosFormFactor
{
    Phone,
    Pad
};

IosFormFactor currentIosFormFactor();

} // namespace OpenTune
