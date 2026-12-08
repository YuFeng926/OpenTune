#pragma once

#include <cstdint>
#include <vector>

namespace OpenTune {

enum class ReferenceFeatureStatus : uint8_t {
    NotRequested = 0,
    Extracting = 1,   ///< 仅内存态的在途标记，不落盘
    Ready = 2,
    Failed = 3
};

/// 持久化词表：只用于校验历史文件里的 producer 值与写出当前值。
enum class ReferenceFeatureProducer : uint8_t {
    Unknown = 0,
    StandardAuto = 1
};

/// 当前词汇内已知的 producer 值。退役/未知取值一律不在词汇内。
inline bool isKnownReferenceFeatureProducer(int value) noexcept {
    return value == static_cast<int>(ReferenceFeatureProducer::Unknown)
        || value == static_cast<int>(ReferenceFeatureProducer::StandardAuto);
}

/// 参考特征：唯一负载是 onset 时刻序列，配合 status/指纹判断缓存是否可用。
struct ReferenceFeatureSet {
    ReferenceFeatureStatus status{ReferenceFeatureStatus::NotRequested};
    int64_t inputFingerprint{0};
    std::vector<double> onsetSeconds;

    void reset()
    {
        status = ReferenceFeatureStatus::NotRequested;
        inputFingerprint = 0;
        onsetSeconds.clear();
    }

    bool isReady() const noexcept
    {
        return status == ReferenceFeatureStatus::Ready;
    }
};

} // namespace OpenTune
