#pragma once
#include "../Utils/ContentAnalysisState.h"
#include "../Utils/PitchCurve.h"
#include "../Utils/DetectedKey.h"
#include "../DSP/ReferenceFeatures.h"
#include "../Utils/SilentGapDetector.h"
#include <memory>
#include <string>
#include <vector>
#include <cstdint>

namespace OpenTune {

// 分析字段属于内容根，但不是编辑命令真相
struct AnalysisState
{
    OriginalF0State originalF0State{OriginalF0State::NotRequested};
    std::string originalF0FailureReason;
    // 不可变别名：外部读取方拿不到可就地改写的曲线；所有曲线变更以新
    // PitchCurve 对象整体提交并推进 revision/token。
    std::shared_ptr<const PitchCurve> pitchCurve;
    DetectedKey detectedKey;
    std::vector<SilentGap> silentGaps;
    // 静音段分析的完成真值：只有真实做完一次检测（检测器结果、继承自既有分析、
    // 或从带完成标记的存档加载）才为 true；clearOriginalAnalysis 清零。
    // silentGaps 为空既可能是“分析完且零静音段”，也可能是“还没分析”，由本标记区分。
    bool silentGapsAnalyzed{false};
    ReferenceFeatureSet referenceFeatures;
    uint64_t analysisRevision{0};

    bool setOriginalF0State(OriginalF0State state) noexcept
    {
        if (state != OriginalF0State::Failed)
            originalF0FailureReason.clear();
        if (originalF0State == state)
            return false;

        originalF0State = state;
        return true;
    }

    // The correction layer and a manually chosen key are user edits.
    // Returns whether the detected key was actually cleared (it is the keyRevision bump).
    bool clearOriginalAnalysis()
    {
        if (pitchCurve)
        {
            auto next = pitchCurve->deriveCopy();
            next->replaceOriginalAnalysis({}, {}, next->getHopSize(), next->getSampleRate());
            pitchCurve = std::move(next);
        }
        setOriginalF0State(OriginalF0State::NotRequested);
        bool keyCleared = false;
        if (detectedKey.origin != Origin::Manual) {
            const DetectedKey cleared{};
            keyCleared = !sameDetectedKey(detectedKey, cleared);
            detectedKey = cleared;
        }
        silentGaps.clear();
        silentGapsAnalyzed = false;
        referenceFeatures = {};
        return keyCleared;
    }
};

} // namespace OpenTune
