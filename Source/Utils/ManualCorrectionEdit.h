#pragma once

#include "AudioEditingScheme.h"
#include "F0Timeline.h"
#include "Content/ContentEditCommands.h"
#include <functional>
#include <vector>

namespace OpenTune {

struct ManualCorrectionOp
{
    int startFrame = 0;
    int endFrameExclusive = 0;
    std::vector<float> f0Data;
    PitchCorrectionSegment::Source source = PitchCorrectionSegment::Source::HandDraw;
    PitchCorrectionSegment::ParameterSnapshot parameterSnapshot;
};

struct ManualCorrectionStrokePoint
{
    int frame = 0;
    float f0 = 0.0f;
};

struct ManualCorrectionStrokePlan
{
    std::vector<ManualCorrectionOp> ops;
    AudioEditingScheme::FrameRange actualRange;
};

using ManualCorrectionFrameQuery = std::function<float(int)>;

struct ManualCorrectionLogLineFit
{
    float intercept = 0.0f;
    float slope = 0.0f;
};

enum class ManualCorrectionEditStatus
{
    Applied,
    Failed
};

struct ManualCorrectionEditResult
{
    ManualCorrectionEditStatus status = ManualCorrectionEditStatus::Failed;
    ContentCommitSnapshot contentSnapshot;
};

std::vector<ManualCorrectionOp> planManualCorrectionOps(
    AudioEditingScheme::Scheme scheme,
    const std::vector<float>& originalF0,
    AudioEditingScheme::FrameRange requestedRange,
    const ManualCorrectionFrameQuery& valueForFrame,
    PitchCorrectionSegment::Source source,
    PitchCorrectionSegment::ParameterSnapshot parameterSnapshot);

inline std::vector<ManualCorrectionOp> planManualCorrectionOps(
    AudioEditingScheme::Scheme scheme,
    const std::vector<float>& originalF0,
    AudioEditingScheme::FrameRange requestedRange,
    const ManualCorrectionFrameQuery& valueForFrame,
    PitchCorrectionSegment::Source source)
{
    return planManualCorrectionOps(
        scheme, originalF0, requestedRange, valueForFrame, source, {});
}

// 两个锚点 → 该段的 correction ops：提交与预览的唯一实现。
// 锚点是时间—频率几何点，帧只决定 ops 落在何处；UV 帧不写 corrected F0，
// 因此跨 UV 的段只产生 voiced 子段，整段 UV 时返回空（调用方仍应推进几何链）。
// 契约：timeline 必须由同一份 originalF0 的曲线构造（F0Timeline::forCurve）。
std::vector<ManualCorrectionOp> planLineAnchorOps(
    AudioEditingScheme::Scheme scheme,
    const std::vector<float>& originalF0,
    const F0Timeline& timeline,
    const LineAnchor& first,
    const LineAnchor& second,
    float retuneSpeed,
    PitchCorrectionSegment::ParameterSnapshot parameterSnapshot = {});

ManualCorrectionStrokePlan planManualCorrectionStroke(
    AudioEditingScheme::Scheme scheme,
    const std::vector<float>& originalF0,
    ManualCorrectionStrokePoint first,
    ManualCorrectionStrokePoint second,
    PitchCorrectionSegment::Source source,
    PitchCorrectionSegment::ParameterSnapshot parameterSnapshot);

inline ManualCorrectionStrokePlan planManualCorrectionStroke(
    AudioEditingScheme::Scheme scheme,
    const std::vector<float>& originalF0,
    ManualCorrectionStrokePoint first,
    ManualCorrectionStrokePoint second,
    PitchCorrectionSegment::Source source = PitchCorrectionSegment::Source::HandDraw)
{
    return planManualCorrectionStroke(scheme, originalF0, first, second, source, {});
}

float interpolateLogF0(float leftF0, float rightF0, float t);

ManualCorrectionLogLineFit fitOriginalF0LogTrend(const std::vector<float>& originalF0,
                                                int startFrame,
                                                int endFrameExclusive);

// LineAnchor 残差传递上限（半音）：锚点线按 (1-retuneSpeed) 保留原始音高形状时，
// 单帧最多传递 ±3 半音的残差，八度级错误不得无界传入锚点线。
constexpr float kLineAnchorShapeCapSemitones = 3.0f;

float lineAnchorF0WithSourceShape(const std::vector<float>& originalF0,
                                  int frame,
                                  int startFrame,
                                  int endFrameExclusive,
                                  float leftTargetF0,
                                  float rightTargetF0,
                                  float retuneSpeed,
                                  ManualCorrectionLogLineFit sourceTrend);

} // namespace OpenTune
