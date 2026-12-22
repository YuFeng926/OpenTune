// Tests/PitchParameterContractTests.cpp
//
// 真实 include 生产 Note/PitchControlConfig/PitchUtils/AudioEditingScheme 的
// 契约测试（纯标准库）：字段/常量漂移即编译失败，行为契约用 check 断言。
// 不使用 assert：Release 构建带 /DNDEBUG 时 assert 会被编译掉。

#include "Utils/Note.h"
#include "Utils/PitchControlConfig.h"
#include "Utils/PitchUtils.h"
#include "Utils/AudioEditingScheme.h"
#include "Utils/F0GapFill.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "TestAssert.h"

// Note 默认值与 PitchControlConfig 常量一致；常量关系锁定。
static void testNoteDefaultsMatchConfigConstants()
{
    const OpenTune::Note note;
    check(note.retuneSpeed == OpenTune::PitchControlConfig::kDefaultRetuneSpeedNormalized,
          "Note default retuneSpeed equals kDefaultRetuneSpeedNormalized");
    check(note.vibratoDepth == OpenTune::PitchControlConfig::kDefaultVibratoDepth,
          "Note default vibratoDepth equals kDefaultVibratoDepth");
    check(note.vibratoRate == OpenTune::PitchControlConfig::kDefaultVibratoRateHz,
          "Note default vibratoRate equals kDefaultVibratoRateHz");

    check(OpenTune::PitchControlConfig::kDefaultRetuneSpeedNormalized
              == OpenTune::PitchControlConfig::kDefaultRetuneSpeedPercent / 100.0f,
          "kDefaultRetuneSpeedNormalized equals percent / 100");

    check(OpenTune::PitchControlConfig::kMinNoteSplitCents
              < OpenTune::PitchControlConfig::kDefaultNoteSplitCents
          && OpenTune::PitchControlConfig::kDefaultNoteSplitCents
              < OpenTune::PitchControlConfig::kMaxNoteSplitCents,
          "NoteSplit cents constants stay ordered min < default < max");
}

// Note 拷贝保留参数字段。
static void testNoteCopyPreservesParams()
{
    OpenTune::Note original;
    original.retuneSpeed = 0.8f;
    original.vibratoDepth = 5.0f;
    original.vibratoRate = 12.0f;

    const OpenTune::Note copy = original;
    check(copy.retuneSpeed == 0.8f, "Note copy preserves retuneSpeed");
    check(copy.vibratoDepth == 5.0f, "Note copy preserves vibratoDepth");
    check(copy.vibratoRate == 12.0f, "Note copy preserves vibratoRate");
}

// OpenTune::PitchUtils::mixRetune 行为契约。
static void testMixRetune()
{
    const float source = 450.0f;
    const float target = 440.0f;

    const float out0 = OpenTune::PitchUtils::mixRetune(source, target, 0.0f);
    check(std::abs(out0 - source) < 0.1f, "mixRetune retune=0 returns source");

    const float out1 = OpenTune::PitchUtils::mixRetune(source, target, 1.0f);
    check(std::abs(out1 - target) < 0.1f, "mixRetune retune=1 returns target");

    const float out05 = OpenTune::PitchUtils::mixRetune(source, target, 0.5f);
    check(out05 > std::min(source, target) && out05 < std::max(source, target),
          "mixRetune retune=0.5 lies strictly between source and target");

    const float nonPositiveShifted = OpenTune::PitchUtils::mixRetune(0.0f, target, 0.5f);
    check(nonPositiveShifted == target, "mixRetune shiftedF0<=0 returns target");

    const float nonPositiveTarget = OpenTune::PitchUtils::mixRetune(source, 0.0f, 0.5f);
    check(nonPositiveTarget == source, "mixRetune targetF0<=0 returns source");
}

// OpenTune::AudioEditingScheme::resolveParameterTarget 优先级契约。
static void testResolveParameterTarget()
{
    using namespace OpenTune::AudioEditingScheme;

    check(resolveParameterTarget({true, true}) == ParameterTarget::SelectedNotes,
          "NotesPrimary keeps selected notes ahead of frame selection");
    check(resolveParameterTarget({true, true}, Scheme::CorrectedF0Primary) == ParameterTarget::FrameSelection,
          "CorrectedF0Primary gives explicit frame selection priority over visual notes");
    check(resolveParameterTarget({false, true}) == ParameterTarget::FrameSelection,
          "frame selection alone resolves to FrameSelection");
    check(resolveParameterTarget({false, false}) == ParameterTarget::None,
          "no selection resolves to None");
}

static void testUnvoicedOriginalF0FramesCannotReceiveCorrection()
{
    using namespace OpenTune::AudioEditingScheme;
    const std::vector<float> originalF0{440.0f, 0.0f, 330.0f};

    check(canEditFrame(Scheme::CorrectedF0Primary, originalF0, 0),
          "voiced CorrectedF0Primary frame remains editable");
    check(!canEditFrame(Scheme::CorrectedF0Primary, originalF0, 1),
          "erased CorrectedF0Primary frame is not editable");
    check(!canEditFrame(Scheme::NotesPrimary, originalF0, 1),
          "erased NotesPrimary frame is not editable");
}

static void testErasedRangesBlockGapFill()
{
    std::vector<float> f0{440.0f, 0.0f, 0.0f, 660.0f};
    const std::vector<float> preFill = f0;
    OpenTune::fillF0GapsForVocoder(f0, 0, {{1, 3}}, static_cast<int>(f0.size()),
        [&preFill](int frame) { return preFill[static_cast<size_t>(frame)]; });
    check(f0[1] == 0.0f && f0[2] == 0.0f, "erased range remains zero");
    check(f0[0] == 440.0f && f0[3] == 660.0f, "voiced endpoints remain unchanged");
}

static void testOrdinaryGapsStillUseLogInterpolation()
{
    std::vector<float> f0{440.0f, 0.0f, 660.0f};
    const std::vector<float> preFill = f0;
    OpenTune::fillF0GapsForVocoder(f0, 0, {}, static_cast<int>(f0.size()),
        [&preFill](int frame) { return preFill[static_cast<size_t>(frame)]; });
    check(std::abs(f0[1] - std::sqrt(440.0f * 660.0f)) < 0.01f,
          "ordinary gap still uses log-domain interpolation");
}

static void testGapFillIsIndependentOnEachSideOfErasedRange()
{
    std::vector<float> f0{0.0f, 440.0f, 0.0f, 660.0f, 0.0f};
    const std::vector<float> preFill = f0;
    OpenTune::fillF0GapsForVocoder(f0, 0, {{2, 3}}, static_cast<int>(f0.size()),
        [&preFill](int frame) { return preFill[static_cast<size_t>(frame)]; });
    check(f0[0] == 440.0f && f0[4] == 660.0f,
          "gap-fill clamps independently outside an erased range");
    check(f0[2] == 0.0f, "erased boundary remains zero");
}

namespace {

// 旧整曲线填隙参考实现（oracle）：逐字保留生产删除前的算法与控制流
// （vector<bool> 擦除表、逐 run voiced 列表、lower_bound 选锚与 if/else-if 链）。
inline void legacyWholeCurveFillF0GapsForVocoder(
    std::vector<float>& f0, const std::vector<OpenTune::F0FrameRange>& erasedRanges)
{
    const int n = static_cast<int>(f0.size());
    std::vector<bool> erased(static_cast<size_t>(n), false);
    for (const auto& range : erasedRanges)
        for (int i = std::max(0, range.startFrame); i < std::min(n, range.endFrameExclusive); ++i)
            erased[static_cast<size_t>(i)] = true;
    for (int start = 0; start < n;) {
        if (erased[static_cast<size_t>(start)]) { f0[static_cast<size_t>(start)] = 0.0f; ++start; continue; }
        int end = start + 1;
        while (end < n && !erased[static_cast<size_t>(end)]) ++end;
        std::vector<int> voiced;
        for (int i = start; i < end; ++i)
            if (f0[static_cast<size_t>(i)] > 0.0f) voiced.push_back(i);
        for (int i = start; i < end; ++i) {
            if (f0[static_cast<size_t>(i)] > 0.0f || voiced.empty()) continue;
            const auto it = std::lower_bound(voiced.begin(), voiced.end(), i);
            if (it == voiced.begin()) f0[static_cast<size_t>(i)] = f0[static_cast<size_t>(voiced.front())];
            else if (it == voiced.end()) f0[static_cast<size_t>(i)] = f0[static_cast<size_t>(voiced.back())];
            else {
                const int left = *(it - 1), right = *it;
                const float t = static_cast<float>(i - left) / static_cast<float>(right - left);
                f0[static_cast<size_t>(i)] = std::pow(2.0f,
                    std::log2(f0[static_cast<size_t>(left)]) * (1.0f - t)
                    + std::log2(f0[static_cast<size_t>(right)]) * t);
            }
        }
        start = end;
    }
}

// 旧整曲线结果与窗口新入口在 [windowStart, windowEnd) 上逐帧 == 对拍（含位模式）。
bool windowFillMatchesWholeCurveOracle(const std::vector<float>& preFill,
                                       const std::vector<OpenTune::F0FrameRange>& erasedRanges,
                                       int windowStart,
                                       int windowEnd)
{
    std::vector<float> oracle = preFill;
    legacyWholeCurveFillF0GapsForVocoder(oracle, erasedRanges);

    std::vector<float> window(preFill.begin() + windowStart, preFill.begin() + windowEnd);
    OpenTune::fillF0GapsForVocoder(window, windowStart, erasedRanges,
                                   static_cast<int>(preFill.size()),
                                   [&preFill](int frame) {
                                       return preFill[static_cast<size_t>(frame)];
                                   });
    for (int i = 0; i < windowEnd - windowStart; ++i)
        if (window[static_cast<size_t>(i)] != oracle[static_cast<size_t>(windowStart + i)])
            return false;
    return true;
}

bool allWindowsMatchWholeCurveOracle(const std::vector<float>& preFill,
                                     const std::vector<OpenTune::F0FrameRange>& erasedRanges)
{
    const int n = static_cast<int>(preFill.size());
    for (int windowStart = 0; windowStart <= n; ++windowStart)
        for (int windowEnd = windowStart; windowEnd <= n; ++windowEnd)
            if (!windowFillMatchesWholeCurveOracle(preFill, erasedRanges, windowStart, windowEnd))
                return false;
    return true;
}

struct DeterministicRng
{
    uint32_t state;

    uint32_t next()
    {
        state = state * 1664525u + 1013904223u;
        return state;
    }

    int range(int lo, int hiInclusive)
    {
        return lo + static_cast<int>(next() % static_cast<uint32_t>(hiInclusive - lo + 1));
    }
};

} // namespace

static void testVocoderF0WindowFillMatchesWholeCurveOracle()
{
    using OpenTune::F0FrameRange;
    const auto matches = [](bool ok, const char* message)
    {
        return check(ok, message);
    };

    // 无擦除 / 全零预填。
    matches(allWindowsMatchWholeCurveOracle(std::vector<float>(12, 0.0f), {}),
            "window oracle: all-zero prefill without erasure");
    // 单 voiced。
    {
        std::vector<float> preFill(12, 0.0f);
        preFill[7] = 220.5f;
        matches(allWindowsMatchWholeCurveOracle(preFill, {}),
                "window oracle: single voiced frame");
    }
    // 全负预填无 voiced：保持原值（含擦除段写 0）。
    matches(allWindowsMatchWholeCurveOracle(std::vector<float>(10, -1.5f), {{3, 6}, {7, 9}}),
            "window oracle: all-negative prefill without voiced stays unchanged");
    // 窗口左右双外锚（长空档，voiced 只在两端）。
    {
        std::vector<float> preFill(40, 0.0f);
        preFill[0] = 100.0f;
        preFill[39] = 440.0f;
        matches(allWindowsMatchWholeCurveOracle(preFill, {}),
                "window oracle: both outer anchors across long gap");
    }
    // 擦除切分 run + voiced 只在窗口内。
    {
        const std::vector<float> preFill{
            0.0f, 440.0f, 0.0f, 0.0f, 660.0f, 0.0f, 100.0f, 0.0f, 0.0f, 220.5f, 0.0f};
        matches(allWindowsMatchWholeCurveOracle(preFill, {{2, 3}, {5, 6}}),
                "window oracle: erased ranges split runs");
        matches(allWindowsMatchWholeCurveOracle(preFill, {}),
                "window oracle: voiced only inside window");
    }
    // 相邻/重叠/未合并但有序擦除段（含负起点与越界末端）。
    {
        const std::vector<float> preFill{
            440.0f, 0.0f, 220.5f, -1.5f, 0.0f, 100.0f, 0.0f, 0.0f, 660.0f, 0.0f, 0.0f, 0.0f};
        matches(allWindowsMatchWholeCurveOracle(
                    preFill, {{-2, 1}, {1, 5}, {3, 7}, {7, 9}, {9, 10}, {11, 14}}),
                "window oracle: adjacent, overlapping and unmerged ordered erased ranges");
    }
    // 窗口首帧被擦除。
    {
        const std::vector<float> preFill{0.0f, 0.0f, 440.0f, 0.0f, 220.5f, 0.0f};
        matches(allWindowsMatchWholeCurveOracle(preFill, {{0, 2}}),
                "window oracle: first window frame erased");
    }

    // 锁定 oracle 控制流未被拍平：每个分支都有可观察结果。
    {
        std::vector<float> erasedOnly{440.0f, 100.0f};
        legacyWholeCurveFillF0GapsForVocoder(erasedOnly, {{0, 1}});
        matches(erasedOnly[0] == 0.0f && erasedOnly[1] == 100.0f,
                "oracle branch: erased frame writes zero");

        std::vector<float> rightAnchorOnly{0.0f, 220.5f};
        legacyWholeCurveFillF0GapsForVocoder(rightAnchorOnly, {});
        matches(rightAnchorOnly[0] == 220.5f,
                "oracle branch: it==voiced.begin copies right anchor");

        std::vector<float> leftAnchorOnly{220.5f, 0.0f};
        legacyWholeCurveFillF0GapsForVocoder(leftAnchorOnly, {});
        matches(leftAnchorOnly[1] == 220.5f,
                "oracle branch: it==voiced.end copies left anchor");

        std::vector<float> bothAnchors{100.0f, 0.0f, 440.0f};
        legacyWholeCurveFillF0GapsForVocoder(bothAnchors, {});
        matches(bothAnchors[1] != 0.0f && bothAnchors[1] != 100.0f && bothAnchors[1] != 440.0f,
                "oracle branch: interior frame uses log-domain interpolation");

        std::vector<float> noVoiced{-1.5f, -1.5f};
        legacyWholeCurveFillF0GapsForVocoder(noVoiced, {});
        matches(noVoiced[0] == -1.5f && noVoiced[1] == -1.5f,
                "oracle branch: voiced.empty keeps prefill values");
    }

    // 确定性伪随机矩阵：预填值集合、有序（可相邻/重叠）擦除段、随机窗口。
    DeterministicRng rng{0x5EED1234u};
    const float values[] = {0.0f, -1.5f, 100.0f, 220.5f, 440.0f};
    bool randomOk = true;
    for (int trial = 0; trial < 200 && randomOk; ++trial)
    {
        const int n = rng.range(1, 24);
        std::vector<float> preFill(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i)
            preFill[static_cast<size_t>(i)] = values[rng.range(0, 4)];

        std::vector<F0FrameRange> erasedRanges;
        const int rangeCount = rng.range(0, 5);
        int previousStart = -2;
        for (int r = 0; r < rangeCount; ++r)
        {
            const int start = rng.range(previousStart, n + 2);
            previousStart = start;
            erasedRanges.push_back({start, start + rng.range(0, 4)});
        }

        const int windowStart = rng.range(0, n);
        const int windowEnd = rng.range(windowStart, n);
        randomOk = windowFillMatchesWholeCurveOracle(
            preFill, erasedRanges, windowStart, windowEnd);
    }
    matches(randomOk, "window oracle: 200 deterministic random cases match bitwise");
}

int main()
{
    std::printf("PitchParameterContractTests:\n");
    testNoteDefaultsMatchConfigConstants();
    testNoteCopyPreservesParams();
    testMixRetune();
    testResolveParameterTarget();
    testUnvoicedOriginalF0FramesCannotReceiveCorrection();
    testErasedRangesBlockGapFill();
    testOrdinaryGapsStillUseLogInterpolation();
    testGapFillIsIndependentOnEachSideOfErasedRange();
    testVocoderF0WindowFillMatchesWholeCurveOracle();
    if (failures == 0) { std::printf("All tests passed.\n"); return 0; }
    std::fprintf(stderr, "%d test(s) FAILED.\n", failures);
    return 1;
}
