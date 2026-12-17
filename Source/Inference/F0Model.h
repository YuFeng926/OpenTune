#pragma once

#include <string>

namespace OpenTune {

enum class F0ModelType {
    FCPE = 1     // Fast Context-based Pitch Estimation (43MB, DML-capable)
};

struct F0ModelInfo {
    F0ModelType type;
    std::string name;
    std::string displayName;
    bool isAvailable;
};

} // namespace OpenTune
