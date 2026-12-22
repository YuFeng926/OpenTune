#include "Utils/ManualCorrectionEdit.h"
#include "Utils/PitchCurve.h"
#include "Content/ContentEditCommands.h"
#include "PluginProcessor.h"
#include "ProcessorFixture.h"
#include "TestAssert.h"
#include "NoteCompare.h"
#include "Utils/NoteDraftEdit.h"
#include "Utils/UndoManager.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <memory>
#include <vector>

namespace {

using namespace OpenTune;
using OpenTune::TestSupport::ProcessorFixture;

bool near(float actual, float expected, float tolerance = 0.001f)
{
    return OpenTune::TestSupport::nearlyEqual(actual, expected, tolerance);
}

bool checkHandDrawStrokeDirectionAndNonMidpoints()
{
    const std::vector<float> originalF0(9, 100.0f);
    const auto forward = planManualCorrectionStroke(
        AudioEditingScheme::Scheme::NotesPrimary, originalF0, { 1, 100.0f }, { 7, 6400.0f });
    const auto reverse = planManualCorrectionStroke(
        AudioEditingScheme::Scheme::NotesPrimary, originalF0, { 7, 6400.0f }, { 1, 100.0f });
    if (forward.actualRange.startFrame != 1 || forward.actualRange.endFrameExclusive != 8
        || reverse.actualRange.startFrame != 1 || reverse.actualRange.endFrameExclusive != 8
        || forward.ops.size() != 1 || reverse.ops.size() != 1
        || forward.ops[0].f0Data.size() != 7 || reverse.ops[0].f0Data.size() != 7)
        return false;

    for (std::size_t i = 0; i < forward.ops[0].f0Data.size(); ++i) {
        const float expected = 100.0f * std::pow(2.0f, static_cast<float>(i));
        if (!near(forward.ops[0].f0Data[i], expected)
            || !near(reverse.ops[0].f0Data[i], expected))
            return false;
    }
    return near(forward.ops[0].f0Data[2], 400.0f);
}

bool checkHandDrawSingleAndTerminalFrames()
{
    const auto single = planManualCorrectionStroke(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        { 100.0f, 110.0f, 120.0f },
        { 1, 110.0f }, { 1, 220.0f });
    const auto terminal = planManualCorrectionStroke(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        { 100.0f, 110.0f, 120.0f },
        { 1, 120.0f }, { 2, 240.0f });
    return single.actualRange.startFrame == 1 && single.actualRange.endFrameExclusive == 2
        && single.ops.size() == 1 && single.ops[0].f0Data == std::vector<float>{ 220.0f }
        && terminal.actualRange.startFrame == 1 && terminal.actualRange.endFrameExclusive == 3
        && terminal.ops.size() == 1 && terminal.ops[0].endFrameExclusive == 3
        && near(terminal.ops[0].f0Data.back(), 240.0f);
}

bool checkHandDrawStrokeClipsToAvailableFrames()
{
    const auto clipped = planManualCorrectionStroke(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        { 100.0f, 100.0f, 100.0f },
        { -1, 100.0f }, { 3, 1600.0f });
    return clipped.actualRange.startFrame == 0 && clipped.actualRange.endFrameExclusive == 3
        && clipped.ops.size() == 1
        && near(clipped.ops[0].f0Data[0], 200.0f)
        && near(clipped.ops[0].f0Data[1], 400.0f)
        && near(clipped.ops[0].f0Data[2], 800.0f);
}

bool checkHandDrawStrokePreservesEditableGaps()
{
    const auto stroke = planManualCorrectionStroke(
        AudioEditingScheme::Scheme::NotesPrimary,
        { 100.0f, 110.0f, 0.0f, 130.0f, 140.0f },
        { 0, 100.0f }, { 4, 1600.0f });
    return stroke.actualRange.startFrame == 0 && stroke.actualRange.endFrameExclusive == 5
        && stroke.ops.size() == 2
        && stroke.ops[0].startFrame == 0 && stroke.ops[0].endFrameExclusive == 2
        && stroke.ops[1].startFrame == 3 && stroke.ops[1].endFrameExclusive == 5
        && near(stroke.ops[0].f0Data[0], 100.0f)
        && near(stroke.ops[0].f0Data[1], 200.0f)
        && near(stroke.ops[1].f0Data[0], 800.0f)
        && near(stroke.ops[1].f0Data[1], 1600.0f);
}

bool checkEditableGapsAndOperationMetadata()
{
    const std::vector<float> originalF0{ 0.0f, 100.0f, 110.0f, 0.0f, 120.0f,
                                         130.0f, 140.0f, 150.0f, 160.0f, 170.0f, 0.0f };
    const std::vector<float> drawnF0{ 90.0f, 201.0f, 202.0f, 203.0f, 0.0f,
                                      205.0f, -1.0f, 207.0f, 208.0f, 209.0f, 210.0f };
    std::vector<int> queriedFrames;

    const auto ops = planManualCorrectionOps(
        AudioEditingScheme::Scheme::NotesPrimary,
        originalF0,
        { 0, 11 },
        [&](int frame) {
            queriedFrames.push_back(frame);
            return drawnF0[static_cast<std::size_t>(frame)];
        },
        PitchCorrectionSegment::Source::HandDraw);

    if (ops.size() != 3
        || ops[0].startFrame != 1 || ops[0].endFrameExclusive != 3
        || ops[0].f0Data != std::vector<float>{ 201.0f, 202.0f }
        || ops[1].startFrame != 5 || ops[1].endFrameExclusive != 6
        || ops[1].f0Data != std::vector<float>{ 205.0f }
        || ops[2].startFrame != 7 || ops[2].endFrameExclusive != 10
        || ops[2].f0Data != std::vector<float>{ 207.0f, 208.0f, 209.0f })
        return false;

    const std::vector<int> expectedQueries{ 1, 2, 4, 5, 6, 7, 8, 9 };
    if (queriedFrames != expectedQueries)
        return false;

    for (const auto& op : ops) {
        if (op.source != PitchCorrectionSegment::Source::HandDraw)
            return false;
    }
    return true;
}

bool checkCorrectedF0SchemeKeepsInteriorGaps()
{
    const std::vector<float> originalF0{ 0.0f, 100.0f, 110.0f, 0.0f, 120.0f,
                                         130.0f, 140.0f, 150.0f, 160.0f, 170.0f, 0.0f };
    const auto ops = planManualCorrectionOps(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        originalF0,
        { -4, 20 },
        [](int frame) { return static_cast<float>(200 + frame); },
        PitchCorrectionSegment::Source::LineAnchor);
    return ops.size() == 2
        && ops[0].startFrame == 1 && ops[0].endFrameExclusive == 3
        && ops[1].startFrame == 4 && ops[1].endFrameExclusive == 10;
}

bool checkLogFrequencyInterpolation()
{
    return near(interpolateLogF0(100.0f, 400.0f, 0.0f), 100.0f)
        && near(interpolateLogF0(100.0f, 400.0f, 0.5f), 200.0f)
        && near(interpolateLogF0(100.0f, 400.0f, 1.0f), 400.0f)
        && near(interpolateLogF0(0.0f, 16.0f, 0.5f), 4.0f);
}

bool checkSourceTrendFitIgnoresUnvoicedFrames()
{
    const std::vector<float> sourceF0{ 100.0f, 0.0f, 400.0f, 0.0f };
    const auto fit = fitOriginalF0LogTrend(sourceF0, 0, 4);
    if (!near(fit.slope, 1.0f)
        || !near(fit.intercept, std::log2(100.0f)))
        return false;

    const auto oneSample = fitOriginalF0LogTrend({ 0.0f, 256.0f, 0.0f }, 0, 3);
    const auto noSamples = fitOriginalF0LogTrend({ 0.0f, 0.0f }, 0, 2);
    return near(oneSample.intercept, 8.0f)
        && near(oneSample.slope, 0.0f)
        && near(noSamples.intercept, 0.0f)
        && near(noSamples.slope, 0.0f);
}

bool checkLineAnchorSourceShapeAtRetuneEndpoints()
{
    // 真实量纲：目标线 100→200 Hz（8 帧跨度），拟合趋势与目标线一致，
    // 原始音高带 ±0.5 半音内波动，末帧无声。
    const int spanFrames = 8;
    const ManualCorrectionLogLineFit trend{ std::log2(100.0f),
        (std::log2(200.0f) - std::log2(100.0f)) / static_cast<float>(spanFrames) };
    const auto targetLine = [&](int frame) {
        return interpolateLogF0(100.0f, 200.0f,
                                static_cast<float>(frame) / static_cast<float>(spanFrames));
    };
    const std::vector<float> deviations{ 0.5f, -0.5f, 0.3f, 0.0f, -0.3f, 0.4f, -0.4f, 0.25f };
    std::vector<float> originalF0;
    for (int frame = 0; frame < spanFrames; ++frame)
        originalF0.push_back(targetLine(frame)
            * std::pow(2.0f, deviations[static_cast<std::size_t>(frame)] / 12.0f));
    originalF0.push_back(0.0f);

    for (int frame = 0; frame <= spanFrames; ++frame) {
        const float line = targetLine(frame);
        const bool unvoiced = frame == spanFrames;
        const float source = originalF0[static_cast<std::size_t>(frame)];
        const float dev = unvoiced ? 0.0f : deviations[static_cast<std::size_t>(frame)];
        // retune=1：纯目标直线；retune=0：残差全额传递；retune=0.5：残差减半。
        if (!near(lineAnchorF0WithSourceShape(originalF0, frame, 0, spanFrames,
                                             100.0f, 200.0f, 1.0f, trend), line))
            return false;
        if (!near(lineAnchorF0WithSourceShape(originalF0, frame, 0, spanFrames,
                                             100.0f, 200.0f, 0.0f, trend),
                  unvoiced ? line : source))
            return false;
        if (!near(lineAnchorF0WithSourceShape(originalF0, frame, 0, spanFrames,
                                             100.0f, 200.0f, 0.5f, trend),
                  unvoiced ? line : line * std::pow(2.0f, dev / 24.0f)))
            return false;
    }

    // 钳制：相对趋势 ±1 八度的帧在 retune=0 时形状被钳到 ±3 半音（期望值独立于
    // 生产常量书写，钳制上限被显式改动时此处失败）。
    std::vector<float> octaveErrorF0(spanFrames, 100.0f);
    octaveErrorF0[3] = targetLine(3) * 2.0f;
    octaveErrorF0[5] = targetLine(5) * 0.5f;
    const auto shaped = [&](int frame) {
        return lineAnchorF0WithSourceShape(octaveErrorF0, frame, 0, spanFrames,
                                           100.0f, 200.0f, 0.0f, trend);
    };
    return near(shaped(3), targetLine(3) * std::pow(2.0f, 3.0f / 12.0f))
        && near(shaped(5), targetLine(5) * std::pow(2.0f, -3.0f / 12.0f))
        && near(shaped(0), targetLine(0))
        && near(lineAnchorF0WithSourceShape(octaveErrorF0, 3, 0, spanFrames,
                                            100.0f, 200.0f, 1.0f, trend), targetLine(3));
}

bool checkEmptyPlans()
{
    const auto emptySource = planManualCorrectionOps(
        AudioEditingScheme::Scheme::NotesPrimary, {}, { 0, 10 },
        [](int) { return 100.0f; }, PitchCorrectionSegment::Source::HandDraw);
    const auto emptyRange = planManualCorrectionOps(
        AudioEditingScheme::Scheme::CorrectedF0Primary, { 100.0f, 110.0f }, { 1, 1 },
        [](int) { return 100.0f; }, PitchCorrectionSegment::Source::HandDraw);
    return emptySource.empty() && emptyRange.empty();
}

// 锚点是几何点：跨 UV 的段只提交 voiced 子段，UV 帧永远不写 corrected F0。
bool checkLineAnchorOpsSkipUvFrames()
{
    const std::vector<float> originalF0{ 100.0f, 100.0f, 0.0f, 0.0f, 200.0f, 200.0f };
    const auto curve = std::make_shared<const PitchCurveSnapshot>(
        originalF0,
        std::vector<float>(originalF0.size(), 1.0f),
        std::vector<PitchCorrectionSegment>{},
        160,
        16000.0);
    const auto timeline = F0Timeline::forCurve(*curve);
    const float retuneSpeed = 0.73f;

    // t=0.05 恰是帧 5 的边界：区间按 exclusiveFrameAt 取 [4,5)，帧 2/3 不出现。
    const auto ops = planLineAnchorOps(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        originalF0,
        timeline,
        LineAnchor{ 0.0, 100.0f },
        LineAnchor{ 0.05, 400.0f },
        retuneSpeed);

    if (ops.size() != 2)
        return false;
    if (ops[0].startFrame != 0 || ops[0].endFrameExclusive != 2
        || ops[0].f0Data.size() != 2)
        return false;
    if (ops[1].startFrame != 4 || ops[1].endFrameExclusive != 5
        || ops[1].f0Data.size() != 1)
        return false;
    for (const auto& op : ops) {
        if (op.source != PitchCorrectionSegment::Source::LineAnchor)
            return false;
        if (op.parameterSnapshot.retuneSpeed != retuneSpeed)
            return false;
        for (int frame = op.startFrame; frame < op.endFrameExclusive; ++frame) {
            if (frame == 2 || frame == 3)
                return false;  // 帧 2/3 是 UV，不得写入
        }
    }
    return true;
}

// 整段 UV：ops 为空，几何链由调用方继续推进。
bool checkLineAnchorOpsAllUvIsEmpty()
{
    const std::vector<float> originalF0{ 100.0f, 100.0f, 0.0f, 0.0f, 200.0f, 200.0f };
    const auto curve = std::make_shared<const PitchCurveSnapshot>(
        originalF0,
        std::vector<float>(originalF0.size(), 1.0f),
        std::vector<PitchCorrectionSegment>{},
        160,
        16000.0);
    const auto timeline = F0Timeline::forCurve(*curve);

    const auto ops = planLineAnchorOps(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        originalF0,
        timeline,
        LineAnchor{ 0.025, 100.0f },
        LineAnchor{ 0.035, 400.0f },
        1.0f);
    return ops.empty();
}

// 同一帧的两个锚点仍产生一段单帧 ops（nonEmptyRangeForTimes 的保底单帧语义）。
bool checkLineAnchorOpsSameFrameIsSingleFrame()
{
    const std::vector<float> originalF0{ 100.0f, 100.0f, 0.0f, 0.0f, 200.0f, 200.0f };
    const auto curve = std::make_shared<const PitchCurveSnapshot>(
        originalF0,
        std::vector<float>(originalF0.size(), 1.0f),
        std::vector<PitchCorrectionSegment>{},
        160,
        16000.0);
    const auto timeline = F0Timeline::forCurve(*curve);

    const auto ops = planLineAnchorOps(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        originalF0,
        timeline,
        LineAnchor{ 0.0, 100.0f },
        LineAnchor{ 0.0, 400.0f },
        1.0f);
    return ops.size() == 1
        && ops[0].startFrame == 0 && ops[0].endFrameExclusive == 1
        && ops[0].f0Data.size() == 1;
}

// ── 处理器级事务（纯曲线提交 / 写区段撤销回写）────────────────────────────────

ContentKey createCurveClip(OpenTuneAudioProcessor& processor,
                           int hopSize, double sampleRate, int frameCount,
                           const std::vector<float>& originalF0,
                           std::vector<Note> notes,
                           std::vector<PitchCorrectionSegment> segments,
                           bool noteTopologyInitialized,
                           uint64_t notesRevision)
{
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return {};
    const auto contentKey = repository->createClip();
    auto* content = repository->findClip(contentKey);
    if (content == nullptr)
        return {};

    ContentState state;
    state.sampleRate = sampleRate;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, frameCount * hopSize);
    audio->clear();
    state.audioBuffer = std::move(audio);
    auto curve = std::make_shared<PitchCurve>();
    curve->setSampleRate(sampleRate);
    curve->setHopSize(hopSize);
    curve->setOriginalF0(originalF0);
    curve->replaceCorrectionSegments(std::move(segments));
    state.analysis.originalF0State = OriginalF0State::Ready;
    state.analysis.pitchCurve = std::move(curve);
    state.notes = std::move(notes);
    state.noteTopologyInitialized = noteTopologyInitialized;
    state.notesRevision = notesRevision;
    content->initializeContent(std::move(state));
    return contentKey;
}

bool sameF0Data(const std::vector<float>& left, const std::vector<float>& right)
{
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i)
        if (left[i] != right[i])
            return false;
    return true;
}

PitchCorrectionSegment makeLinearSegment(int startFrame, int endFrame, float value)
{
    std::vector<float> data(static_cast<std::size_t>(endFrame - startFrame));
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = value + static_cast<float>(i);
    return PitchCorrectionSegment(startFrame, endFrame, data,
                                  PitchCorrectionSegment::Source::HandDraw);
}

// 提交多个写区时，整层段一次归并：结果与旧逐写区替换逐值相等。
bool checkCommitContentMergesMultipleWrites()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const int frameCount = 100;
    Note note;
    note.startTime = 0.0;
    note.endTime = 1.0;
    note.pitch = note.originalPitch = 220.0f;
    const auto key = createCurveClip(
        processor, 10, 1000.0, frameCount,
        std::vector<float>(static_cast<std::size_t>(frameCount), 220.0f),
        {note},
        {makeLinearSegment(0, 40, 100.0f), makeLinearSegment(50, 80, 200.0f)},
        true, 7);
    if (!key.isValid()) {
        std::cerr << "multi-write commit fixture could not be created\n";
        return false;
    }

    const auto committed = processor.commitContentNotesAndSegmentsInRanges(
        key, {},
        {makeLinearSegment(10, 30, 900.0f), makeLinearSegment(60, 70, 800.0f)},
        {F0FrameRange{20, 25}, F0FrameRange{55, 65}}, {});
    if (committed == nullptr || committed->pitchCurve == nullptr) {
        std::cerr << "multi-write commit failed\n";
        return false;
    }

    struct PieceExpectation { int start; int end; float base; int offset; };
    const PieceExpectation expected[] = {
        {0, 20, 100.0f, 0},
        {20, 25, 900.0f, 10},
        {25, 40, 100.0f, 25},
        {50, 55, 200.0f, 0},
        {60, 65, 800.0f, 0},
        {65, 80, 200.0f, 15},
    };
    const auto& segments = committed->pitchCurve->getCorrectionSegments();
    if (segments.size() != 6)
        return false;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const auto& segment = segments[i];
        if (segment.startFrame != expected[i].start
            || segment.endFrame != expected[i].end
            || !segment.baseF0Data.empty())
            return false;
        for (int frame = segment.startFrame; frame < segment.endFrame; ++frame) {
            const float value = expected[i].base
                + static_cast<float>(expected[i].offset + frame - segment.startFrame);
            if (segment.f0Data[static_cast<std::size_t>(frame - segment.startFrame)] != value)
                return false;
        }
    }
    return true;
}

// 移调同时缩放生效数据与基线；移调后手工参数重算回到当前移调后的音高。
bool checkPitchShiftKeepsManualBaselineAligned()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const int frameCount = 10;
    const std::vector<float> manualData(static_cast<std::size_t>(frameCount), 300.0f);
    PitchCorrectionSegment manual(
        0, frameCount, manualData, PitchCorrectionSegment::Source::HandDraw);
    manual.baseF0Data = manualData;
    manual.parameterSnapshot.vibratoDepth = 0.0f;
    manual.parameterSnapshot.vibratoRate = 5.0f;
    Note note;
    note.startTime = 0.0;
    note.endTime = 0.1;
    note.pitch = note.originalPitch = 220.0f;
    const auto key = createCurveClip(
        processor, 10, 1000.0, frameCount,
        std::vector<float>(static_cast<std::size_t>(frameCount), 220.0f),
        {note}, {manual}, true, 5);
    if (!key.isValid()) {
        std::cerr << "pitch-shift baseline fixture could not be created\n";
        return false;
    }

    auto commands = processor.getContentCommands();
    if (commands == nullptr
        || commands->commitPitchShiftEdit(key, PitchShiftSettings{12, 0}) == nullptr) {
        std::cerr << "pitch shift must commit\n";
        return false;
    }
    const auto shifted = processor.getContentSnapshot(key);
    if (shifted == nullptr || shifted->pitchCurve == nullptr) {
        std::cerr << "pitch shift snapshot missing\n";
        return false;
    }
    const auto& shiftedSegments = shifted->pitchCurve->getCorrectionSegments();
    if (shiftedSegments.size() != 1
        || shiftedSegments[0].baseF0Data.size() != manualData.size()
        || !near(shiftedSegments[0].f0Data[0], 600.0f)
        || !near(shiftedSegments[0].baseF0Data[0], 600.0f)) {
        std::cerr << "pitch shift must scale both f0Data and baseF0Data\n";
        return false;
    }

    const auto bake = ContentEditCommands::commitSegmentParameterEdit(
        commands.get(), key, shifted->pitchCurve, shifted->notes,
        NoteIndex::build(shifted->notes), {{2, 3}},
        AudioEditingScheme::ParameterId::VibratoDepth, 50.0f,
        static_cast<float>(shifted->pitchShiftSettings.getPitchRatio()), "Edit vibrato");
    if (bake.status != ContentFrameParameterBakeResult::Status::Committed
        || bake.commit.snapshot == nullptr || bake.commit.snapshot->pitchCurve == nullptr) {
        std::cerr << "manual segment parameter recompute must commit\n";
        return false;
    }
    const auto& recomputed = bake.commit.snapshot->pitchCurve->getCorrectionSegments();
    if (recomputed.size() != 1
        || recomputed[0].startFrame != 0 || recomputed[0].endFrame != frameCount
        || recomputed[0].baseF0Data.size() != manualData.size()
        || !near(recomputed[0].baseF0Data[0], 600.0f)
        || !near(recomputed[0].f0Data[0], 600.0f)) {
        std::cerr << "manual recompute must start from the shifted baseline\n";
        return false;
    }
    return true;
}

bool checkManualCorrectionUndoRestoresWriteRegionF0()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const int frameCount = 100;
    std::vector<float> initialF0(static_cast<std::size_t>(frameCount));
    for (int i = 0; i < frameCount; ++i)
        initialF0[static_cast<std::size_t>(i)] = 300.0f + static_cast<float>(i);
    PitchCorrectionSegment initial(0, frameCount, initialF0,
                                   PitchCorrectionSegment::Source::HandDraw);
    Note note;
    note.startTime = 0.0;
    note.endTime = 1.0;
    const auto key = createCurveClip(processor, 10, 1000.0, frameCount,
                                     std::vector<float>(static_cast<std::size_t>(frameCount), 220.0f),
                                     {note}, {initial}, true, 3);
    if (key.isValid() == false) {
        std::cerr << "manual correction fixture could not be created\n";
        return false;
    }

    ManualCorrectionOp op;
    op.startFrame = 40;
    op.endFrameExclusive = 60;
    op.f0Data = std::vector<float>(20, 500.0f);
    op.source = PitchCorrectionSegment::Source::HandDraw;
    const auto drawn = processor.applyManualCorrection(key, {op}, 40, 59, "Hand draw");
    if (drawn.status != ManualCorrectionEditStatus::Applied || drawn.contentSnapshot == nullptr) {
        std::cerr << "hand draw must apply\n";
        return false;
    }
    // 首提后：原单段被手绘段切成三段。
    if (drawn.contentSnapshot->pitchCurve->getCorrectionSegments().size() != 3) {
        std::cerr << "hand draw must split the manual segment into three pieces\n";
        return false;
    }

    auto& history = processor.getUndoManager();
    if (history.peekUndo() == nullptr || history.undo() == nullptr) {
        std::cerr << "hand draw must be undoable\n";
        return false;
    }
    // 撤销只回放写区 [40,60) 内的段：段界保持三段，写区外逐值不变、写区内恢复原值。
    const auto restored = processor.getContentSnapshot(key);
    const auto& segments = restored->pitchCurve->getCorrectionSegments();
    if (segments.size() != 3
        || segments[0].startFrame != 0 || segments[0].endFrame != 40
        || segments[1].startFrame != 40 || segments[1].endFrame != 60
        || segments[2].startFrame != 60 || segments[2].endFrame != frameCount
        || !sameF0Data(segments[0].f0Data,
                       std::vector<float>(initialF0.begin(), initialF0.begin() + 40))
        || !sameF0Data(segments[1].f0Data,
                       std::vector<float>(initialF0.begin() + 40, initialF0.begin() + 60))
        || !sameF0Data(segments[2].f0Data,
                       std::vector<float>(initialF0.begin() + 60, initialF0.end()))) {
        std::cerr << "undo must restore the write region's F0 values\n";
        return false;
    }
    return true;
}

bool checkPureCurveCommitKeepsNoteDomain()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const int frameCount = 100;
    Note late;
    late.startTime = 0.6;
    late.endTime = 0.8;
    late.pitch = 300.0f;
    late.originalPitch = 300.0f;
    Note early;
    early.startTime = 0.2;
    early.endTime = 0.4;
    early.pitch = 200.0f;
    early.originalPitch = 200.0f;
    const std::vector<Note> notes{late, early};  // 故意不按时间排序
    const auto key = createCurveClip(processor, 10, 1000.0, frameCount,
                                     std::vector<float>(static_cast<std::size_t>(frameCount), 220.0f),
                                     notes, {}, false, 5);
    if (key.isValid() == false) {
        std::cerr << "pure curve fixture could not be created\n";
        return false;
    }

    const auto before = processor.getContentSnapshot(key);
    ManualCorrectionOp op;
    op.startFrame = 20;
    op.endFrameExclusive = 30;
    op.f0Data = std::vector<float>(10, 400.0f);
    op.source = PitchCorrectionSegment::Source::HandDraw;
    const auto drawn = processor.applyManualCorrection(key, {op}, 20, 29, "Hand draw");
    if (drawn.status != ManualCorrectionEditStatus::Applied || drawn.contentSnapshot == nullptr) {
        std::cerr << "pure curve hand draw must apply\n";
        return false;
    }

    const auto& after = *drawn.contentSnapshot;
    if (after.notes.size() != before->notes.size()
        || after.notesRevision != before->notesRevision
        || after.noteTopologyInitialized != before->noteTopologyInitialized) {
        std::cerr << "pure curve commit must not touch the note domain\n";
        return false;
    }
    for (std::size_t i = 0; i < after.notes.size(); ++i) {
        if (after.notes[i].startTime != before->notes[i].startTime
            || after.notes[i].endTime != before->notes[i].endTime
            || after.notes[i].pitch != before->notes[i].pitch) {
            std::cerr << "pure curve commit must keep stored note order and values\n";
            return false;
        }
    }
    return after.pitchCurve->getCorrectionSegments().size() == 1
        && after.pitchCurve->getCorrectionSegments()[0].startFrame == 20
        && after.pitchCurve->getCorrectionSegments()[0].endFrame == 30;
}

// 手绘覆盖 [40,60) 后 undo 回写区原值，redo 必须回到手绘值，两向段界与 f0 数据逐值一致。
bool testManualCorrectionRedoRestoresThreeSegments()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const int frameCount = 100;
    std::vector<float> initialF0(static_cast<std::size_t>(frameCount));
    for (int i = 0; i < frameCount; ++i)
        initialF0[static_cast<std::size_t>(i)] = 300.0f + static_cast<float>(i);
    PitchCorrectionSegment initial(0, frameCount, initialF0,
                                   PitchCorrectionSegment::Source::HandDraw);
    Note note;
    note.startTime = 0.0;
    note.endTime = 1.0;
    const auto key = createCurveClip(processor, 10, 1000.0, frameCount,
                                     std::vector<float>(static_cast<std::size_t>(frameCount), 220.0f),
                                     {note}, {initial}, true, 3);
    if (!key.isValid()) {
        std::cerr << "redo fixture could not be created\n";
        return false;
    }

    ManualCorrectionOp op;
    op.startFrame = 40;
    op.endFrameExclusive = 60;
    op.f0Data = std::vector<float>(20, 500.0f);
    op.source = PitchCorrectionSegment::Source::HandDraw;
    const auto drawn = processor.applyManualCorrection(key, {op}, 40, 59, "Hand draw");
    if (drawn.status != ManualCorrectionEditStatus::Applied || drawn.contentSnapshot == nullptr) {
        std::cerr << "hand draw must apply\n";
        return false;
    }

    const auto checkSegments = [&](const std::shared_ptr<const EditableContentSnapshot>& snapshot,
                                   bool drawnMiddle) {
        if (snapshot == nullptr || snapshot->pitchCurve == nullptr)
            return false;
        const auto& segments = snapshot->pitchCurve->getCorrectionSegments();
        if (segments.size() != 3)
            return false;
        if (segments[0].startFrame != 0 || segments[0].endFrame != 40
            || segments[1].startFrame != 40 || segments[1].endFrame != 60
            || segments[2].startFrame != 60 || segments[2].endFrame != frameCount)
            return false;
        if (!sameF0Data(segments[0].f0Data,
                        std::vector<float>(initialF0.begin(), initialF0.begin() + 40))
            || !sameF0Data(segments[2].f0Data,
                           std::vector<float>(initialF0.begin() + 60, initialF0.end())))
            return false;
        return sameF0Data(segments[1].f0Data,
                          drawnMiddle
                              ? std::vector<float>(20, 500.0f)
                              : std::vector<float>(initialF0.begin() + 40,
                                                   initialF0.begin() + 60));
    };
    if (!checkSegments(drawn.contentSnapshot, true)) {
        std::cerr << "hand draw must split the manual segment into three pieces\n";
        return false;
    }

    auto& history = processor.getUndoManager();
    if (history.peekUndo() == nullptr || history.undo() == nullptr) {
        std::cerr << "hand draw must be undoable\n";
        return false;
    }
    if (!checkSegments(processor.getContentSnapshot(key), false)) {
        std::cerr << "undo must restore the write region's F0 values\n";
        return false;
    }

    if (history.redo() == nullptr) {
        std::cerr << "hand draw must be redoable\n";
        return false;
    }
    if (!checkSegments(processor.getContentSnapshot(key), true)) {
        std::cerr << "redo must restore the three hand-drawn pieces\n";
        return false;
    }
    return true;
}

// 拖拽草稿的 N 取真正变动记录（旧 ∪ 新）的各条秒区：不相邻改动之间的未改间隙不进 N。
bool testNoteDraftChangedRangesExcludeGaps()
{
    Note first;
    first.startTime = 0.10;
    first.endTime = 0.20;
    Note middle;
    middle.startTime = 0.50;
    middle.endTime = 0.60;
    Note last;
    last.startTime = 0.90;
    last.endTime = 1.00;
    const std::vector<Note> baseline{first, middle, last};

    std::vector<Note> working = baseline;
    working[0].endTime = 0.25;
    working[2].startTime = 0.85;
    const auto plan = planNoteDraftEdit(baseline, working);
    if (plan.status != NoteDraftEditStatus::Ready)
        return false;
    if (plan.changedNoteRanges.size() != 2)
        return false;
    if (!near(static_cast<float>(plan.changedNoteRanges[0].startSeconds), 0.10f)
        || !near(static_cast<float>(plan.changedNoteRanges[0].endSeconds), 0.25f)
        || !near(static_cast<float>(plan.changedNoteRanges[1].startSeconds), 0.85f)
        || !near(static_cast<float>(plan.changedNoteRanges[1].endSeconds), 1.00f))
        return false;
    // 中间未改记录既不进 N，也不被并进相邻区间。
    for (const auto& range : plan.changedNoteRanges)
        if (range.startSeconds < 0.60 && range.endSeconds > 0.50)
            return false;

    // 删除记录时 N 覆盖它的旧秒区；新增记录时覆盖它的新秒区。
    std::vector<Note> deleted = baseline;
    deleted.erase(deleted.begin() + 1);
    const auto deletePlan = planNoteDraftEdit(baseline, deleted);
    if (deletePlan.status != NoteDraftEditStatus::Ready
        || deletePlan.changedNoteRanges.size() != 1
        || !near(static_cast<float>(deletePlan.changedNoteRanges[0].startSeconds), 0.50f)
        || !near(static_cast<float>(deletePlan.changedNoteRanges[0].endSeconds), 0.60f))
        return false;

    std::vector<Note> added = baseline;
    Note extra;
    extra.startTime = 0.70;
    extra.endTime = 0.75;
    added.insert(added.begin() + 2, extra);
    const auto addPlan = planNoteDraftEdit(baseline, added);
    return addPlan.status == NoteDraftEditStatus::Ready
        && addPlan.changedNoteRanges.size() == 1
        && near(static_cast<float>(addPlan.changedNoteRanges[0].startSeconds), 0.70f)
        && near(static_cast<float>(addPlan.changedNoteRanges[0].endSeconds), 0.75f);
}

// 帧空短音的字段编辑必须真正提交：快照变更、revision 推进、字段落库、可撤销。
bool testFrameEmptyShortNoteParameterEditCommits()
{    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const int frameCount = 100;
    Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.205;
    shortNote.pitch = 330.0f;
    shortNote.originalPitch = 330.0f;
    shortNote.retuneSpeed = 0.15f;
    shortNote.vibratoDepth = 0.0f;
    shortNote.vibratoRate = 7.5f;
    const auto key = createCurveClip(processor, 10, 1000.0, frameCount,
                                     std::vector<float>(static_cast<std::size_t>(frameCount), 330.0f),
                                     {shortNote}, {}, true, 9);
    if (!key.isValid()) {
        std::cerr << "frame-empty parameter fixture could not be created\n";
        return false;
    }

    const auto before = processor.getContentSnapshot(key);
    const auto edit = processor.editSelectedNoteParameter(
        key, {0}, before->notesRevision,
        AudioEditingScheme::ParameterId::RetuneSpeed, 0.8f, 0.15f,
        "Edit note");
    if (edit.status != AudioEditingScheme::ParameterEditStatus::Applied
        || !edit.changed || !edit.affectedRanges.empty() || edit.contentSnapshot == nullptr) {
        std::cerr << "frame-empty parameter edit must commit through the note domain\n";
        return false;
    }
    const auto& after = *edit.contentSnapshot;
    const auto& curveBefore = before->pitchCurve->getCorrectionSegments();
    const auto& curveAfter = after.pitchCurve->getCorrectionSegments();
    const bool curveUntouched = OpenTune::TestSupport::sameSegments(curveBefore, curveAfter);
    if (after.notes.size() != 1
        || after.notes[0].retuneSpeed != 0.8f
        || after.notesRevision != before->notesRevision + 1
        || after.pitchRevision != before->pitchRevision
        || !curveUntouched) {
        std::cerr << "frame-empty parameter edit must land the field without touching the curve\n";
        return false;
    }

    auto& history = processor.getUndoManager();
    if (history.peekUndo() == nullptr || history.undo() == nullptr) {
        std::cerr << "frame-empty parameter edit must be undoable\n";
        return false;
    }
    const auto restored = processor.getContentSnapshot(key);
    return restored->notes.size() == 1
        && restored->notes[0].retuneSpeed == 0.15f
        && restored->notesRevision > after.notesRevision;
}

// 同值重算不落库（处理器级）：真实参数编辑后再用同值编辑，只报 Applied，不产生第二次提交。
bool checkSameValueParameterEditDoesNotCommit(OpenTuneAudioProcessor& processor,
                                             bool withCrossingManualSegment)
{
    const int frameCount = 100;
    Note note;
    note.startTime = 0.2;
    note.endTime = 0.5;
    note.pitch = note.originalPitch = 220.0f;
    note.retuneSpeed = 0.15f;
    note.vibratoDepth = 0.0f;
    note.vibratoRate = 7.5f;
    std::vector<PitchCorrectionSegment> segments;
    if (withCrossingManualSegment) {
        PitchCorrectionSegment manual(16, 30, std::vector<float>(14, 250.0f),
                                      PitchCorrectionSegment::Source::HandDraw);
        manual.baseF0Data = manual.f0Data;
        segments.push_back(manual);
    }
    const auto key = createCurveClip(
        processor, 10, 1000.0, frameCount,
        std::vector<float>(static_cast<std::size_t>(frameCount), 220.0f),
        {note}, segments, true, withCrossingManualSegment ? 13 : 11);
    if (!key.isValid()) {
        std::cerr << "same-value parameter fixture could not be created\n";
        return false;
    }

    const auto before = processor.getContentSnapshot(key);
    const auto first = processor.editSelectedNoteParameter(
        key, {0}, before->notesRevision,
        AudioEditingScheme::ParameterId::RetuneSpeed, 0.8f, 0.15f, "Edit note");
    if (first.status != AudioEditingScheme::ParameterEditStatus::Applied
        || !first.changed || first.contentSnapshot == nullptr
        || first.contentSnapshot->notes[0].retuneSpeed != 0.8f) {
        std::cerr << "first parameter edit must commit\n";
        return false;
    }
    if (withCrossingManualSegment
        && (first.affectedRanges.size() != 1
            || first.affectedRanges[0].startFrame != 16
            || first.affectedRanges[0].endFrameExclusive != 50)) {
        std::cerr << "crossing manual segment must extend the write range to the whole segment\n";
        return false;
    }

    auto& history = processor.getUndoManager();
    const int undoSize = history.size();
    const auto committed = processor.getContentSnapshot(key);
    if (committed == nullptr)
        return false;

    // 同值编辑：字段不变、重算段与前像逐字段相同 → Applied 但没有提交。
    const auto again = processor.editSelectedNoteParameter(
        key, {0}, committed->notesRevision,
        AudioEditingScheme::ParameterId::RetuneSpeed, 0.8f, 0.15f, "Edit note");
    if (again.status != AudioEditingScheme::ParameterEditStatus::Applied
        || again.changed || again.contentSnapshot != nullptr
        || !again.affectedRanges.empty()) {
        std::cerr << "same-value parameter edit must not report a change\n";
        return false;
    }
    const auto current = processor.getContentSnapshot(key);
    return current == committed
        && history.size() == undoSize
        && current->notesRevision == committed->notesRevision
        && current->pitchRevision == committed->pitchRevision
        && current->contentRevision == committed->contentRevision;
}

bool testSameValueParameterEditDoesNotCommit()
{
    ProcessorFixture fixture;
    return checkSameValueParameterEditDoesNotCommit(fixture.processor, false);
}

bool testSameValueParameterEditWithManualSegmentDoesNotCommit()
{
    ProcessorFixture fixture;
    return checkSameValueParameterEditDoesNotCommit(fixture.processor, true);
}

// ── 规划级数值语义：line-anchor 内核的数值契约 ──────────────────────────────────
// 下列用例都经由 planLineAnchorOps（提交与预览共用的唯一规划入口）断言 f0Data 的
// 实际数值，而不是直接调用内核。期望值由物理语义直接写出：半音偏移一律用
// 12 * log2(f / ref) 表达，并与 kLineAnchorShapeCapSemitones 显式比较。

// 两个频率之间的音程（半音）：一个八度 = 12。
constexpr float kSemitonesPerOctave = 12.0f;

float semitoneOffset(float freq, float referenceFreq)
{
    return kSemitonesPerOctave * std::log2(freq / referenceFreq);
}

// hop=160、sr=16000 → 每帧 0.01s，与测试里 timeAtFrame 的时间轴一致。
std::shared_ptr<const PitchCurveSnapshot> makeTimelineCurve(const std::vector<float>& originalF0)
{
    return std::make_shared<const PitchCurveSnapshot>(
        originalF0,
        std::vector<float>(originalF0.size(), 1.0f),
        std::vector<PitchCorrectionSegment>{},
        160,
        16000.0);
}

// 1) 半音上限生效：目标锚点线钉在稳定音高上，某帧原始 F0 偏离趋势 6 半音（远超上限）。
//    该帧残差被钳到 ±3 半音，再按 (1-retuneSpeed) 传递：retuneSpeed=0.5 时规划值
//    相对稳定音高只偏 +1.5 半音；若不钳制则会偏 0.5*5.6=2.8 半音。
bool checkLineAnchorCapClampsLargeTargetDeviation()
{
    const float baseHz = 261.6256f;  // ≈ MIDI 60
    const int frameCount = 15;
    const int spikeFrame = 7;        // 0..14 的质心帧，单点离群不改变趋势斜率
    std::vector<float> originalF0(static_cast<std::size_t>(frameCount), baseHz);
    originalF0[static_cast<std::size_t>(spikeFrame)] = baseHz * std::pow(2.0f, 6.0f / 12.0f);

    const auto curve = makeTimelineCurve(originalF0);
    const auto timeline = F0Timeline::forCurve(*curve);
    const float retuneSpeed = 0.5f;
    const auto ops = planLineAnchorOps(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        originalF0,
        timeline,
        LineAnchor{ timeline.timeAtFrame(0), baseHz },
        LineAnchor{ timeline.timeAtFrame(frameCount), baseHz },
        retuneSpeed);

    if (ops.size() != 1
        || ops[0].startFrame != 0 || ops[0].endFrameExclusive != frameCount
        || static_cast<int>(ops[0].f0Data.size()) != frameCount) {
        std::cerr << "cap test: unexpected op layout\n";
        return false;
    }

    // 期望值用写死的 3.0（= kLineAnchorShapeCapSemitones 在 HEAD 的数值）独立表达，而不是
    // 从常量读取：若有人把常量 3 改成 2，内核偏移会变 1.0，与这里写死的 1.5 不符即失败。
    const float pinnedCapSemitones = 3.0f;
    const float offset = semitoneOffset(ops[0].f0Data[static_cast<std::size_t>(spikeFrame)], baseHz);
    const float expectedCapped = (1.0f - retuneSpeed) * pinnedCapSemitones;  // 1.5
    const float expectedUncapped = (1.0f - retuneSpeed) * 5.6f;             // 2.8（钳位失效时）
    if (!near(offset, expectedCapped, 0.02f)) {
        std::cerr << "cap test FAILED: offset should clamp to " << expectedCapped
                  << " semitones (uncapped " << expectedUncapped << ")\n";
        return false;
    }
    if (offset > kLineAnchorShapeCapSemitones + 1e-4f) {
        std::cerr << "cap test FAILED: offset " << offset << " exceeds cap "
                  << kLineAnchorShapeCapSemitones << "\n";
        return false;
    }
    return true;
}

// 2) 八度离群点不引发八度跳变：原始 F0 某帧高整整一个八度（+12 半音），目标线仍在
//    稳定音高上，retuneSpeed=0（最大程度保留原始形状）。上限生效时该帧规划值只偏
//    +3 半音，绝不跟随离群点跳到 +12 半音。
bool checkLineAnchorOctaveOutlierDoesNotJump()
{
    const float baseHz = 261.6256f;  // ≈ MIDI 60
    const int frameCount = 15;
    const int octaveFrame = 7;
    std::vector<float> originalF0(static_cast<std::size_t>(frameCount), baseHz);
    originalF0[static_cast<std::size_t>(octaveFrame)] = baseHz * 2.0f;  // +12 半音

    const auto curve = makeTimelineCurve(originalF0);
    const auto timeline = F0Timeline::forCurve(*curve);
    const auto ops = planLineAnchorOps(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        originalF0,
        timeline,
        LineAnchor{ timeline.timeAtFrame(0), baseHz },
        LineAnchor{ timeline.timeAtFrame(frameCount), baseHz },
        0.0f);

    if (ops.size() != 1
        || ops[0].startFrame != 0 || ops[0].endFrameExclusive != frameCount) {
        std::cerr << "octave-outlier test: unexpected op layout\n";
        return false;
    }

    // 期望值写死为 3.0（= kLineAnchorShapeCapSemitones 在 HEAD 的数值），不看常量：
    // 常量若从 3 改 2，内核偏移变 2.0，与写死的 3.0 不符即失败。
    const float pinnedCapSemitones = 3.0f;
    const float offset = semitoneOffset(ops[0].f0Data[static_cast<std::size_t>(octaveFrame)], baseHz);
    if (!near(offset, pinnedCapSemitones, 0.02f)) {
        std::cerr << "octave-outlier test FAILED: expected +" << pinnedCapSemitones
                  << " semitones\n";
        return false;
    }
    if (offset > kLineAnchorShapeCapSemitones + 1e-4f) {
        std::cerr << "octave-outlier test FAILED: offset " << offset
                  << " exceeds kLineAnchorShapeCapSemitones\n";
        return false;
    }
    if (std::abs(offset - 12.0f) < 0.5f) {
        std::cerr << "octave-outlier test FAILED: planned pitch followed the outlier to +12\n";
        return false;
    }
    const float neighbourOffset =
        semitoneOffset(ops[0].f0Data[static_cast<std::size_t>(octaveFrame - 1)], baseHz);
    if (neighbourOffset > kLineAnchorShapeCapSemitones + 1e-4f
        || neighbourOffset < -kLineAnchorShapeCapSemitones - 1e-4f) {
        std::cerr << "octave-outlier test FAILED: neighbour offset " << neighbourOffset
                  << " exceeds cap\n";
        return false;
    }
    return true;
}

// 3) 源形状保持：16 帧原始 F0 = 2 半音线性上坡（每帧 k=2/15 半音）+ 一段关于中轴
//    对称的起伏 w(f)=A*((f-7.5)^2 - 21.25)。w 关于 {1,f} 正交，故最小二乘趋势恰为
//    线性上坡本身，残差即 w（|w|<2 半音，不触上限）。目标锚点取“同一条上坡整体上移
//    Δ=5 半音”，retuneSpeed=0。规划结果应等于原始 F0 整体上移 5 半音：形状逐帧保留、
//    整体平移到目标附近——两件事同时被断言。
bool checkLineAnchorPreservesSourceShapeAndShifts()
{
    const float baseHz = 261.6256f;
    const int frameCount = 16;
    const float k = 2.0f / 15.0f;   // 半音/帧
    const float wiggleAmp = 0.05f;
    const float shiftSemis = 5.0f;

    std::vector<float> originalF0;
    originalF0.reserve(static_cast<std::size_t>(frameCount));
    for (int frame = 0; frame < frameCount; ++frame) {
        const float f = static_cast<float>(frame);
        const float linear = k * f;
        const float wiggle = wiggleAmp * ((f - 7.5f) * (f - 7.5f) - 21.25f);
        originalF0.push_back(baseHz * std::pow(2.0f, (linear + wiggle) / 12.0f));
    }

    const auto curve = makeTimelineCurve(originalF0);
    const auto timeline = F0Timeline::forCurve(*curve);
    // 目标线 = 线性上坡 + shiftSemis：帧 0 处 5 半音；帧 16（t=1）处 5 + 16k 半音。
    const float leftTargetHz = baseHz * std::pow(2.0f, shiftSemis / 12.0f);
    const float rightTargetHz = baseHz * std::pow(2.0f, (shiftSemis + 16.0f * k) / 12.0f);
    const auto ops = planLineAnchorOps(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        originalF0,
        timeline,
        LineAnchor{ timeline.timeAtFrame(0), leftTargetHz },
        LineAnchor{ timeline.timeAtFrame(frameCount), rightTargetHz },
        0.0f);

    if (ops.size() != 1
        || ops[0].startFrame != 0 || ops[0].endFrameExclusive != frameCount
        || static_cast<int>(ops[0].f0Data.size()) != frameCount) {
        std::cerr << "shape test: unexpected op layout\n";
        return false;
    }

    // (a) 整体平移：每一帧都应是原始值上移 shiftSemis 半音。
    for (int frame = 0; frame < frameCount; ++frame) {
        const float shift = semitoneOffset(ops[0].f0Data[static_cast<std::size_t>(frame)],
                                           originalF0[static_cast<std::size_t>(frame)]);
        if (!near(shift, shiftSemis, 0.05f)) {
            std::cerr << "shape test FAILED: frame " << frame << " shifted " << shift
                      << " semitones, expected " << shiftSemis << "\n";
            return false;
        }
    }

    // (b) 形状保留（端点）：以首帧为零点，末帧相对偏移 = 原线性上坡的 2 半音。
    const float endOffset = semitoneOffset(
        ops[0].f0Data[static_cast<std::size_t>(frameCount - 1)], ops[0].f0Data[0]);
    const float originalEndOffset = semitoneOffset(
        originalF0[static_cast<std::size_t>(frameCount - 1)], originalF0[0]);
    if (!near(endOffset, originalEndOffset, 0.02f) || !near(endOffset, 2.0f, 0.05f)) {
        std::cerr << "shape test FAILED: end offset " << endOffset << " semitones, expected "
                  << originalEndOffset << " (original) / 2 (rise)\n";
        return false;
    }

    // (c) 形状保留（中段起伏）：以首帧为零点，第 7 帧的相对偏移与原始一致。
    const float midOffset = semitoneOffset(ops[0].f0Data[7], ops[0].f0Data[0]);
    const float originalMidOffset = semitoneOffset(originalF0[7], originalF0[0]);
    if (!near(midOffset, originalMidOffset, 0.02f)) {
        std::cerr << "shape test FAILED: mid offset " << midOffset << " semitones, expected "
                  << originalMidOffset << "\n";
        return false;
    }
    return true;
}

// 4) 边界：锚点只选 [5,15)，20 帧全 voiced。ops 只能覆盖这 10 帧，区间外
//    （0..4 与 15..19）不得被任何 op 触及 —— 钉住“只改写区”契约。
bool checkLineAnchorLeavesFramesOutsideAnchorRangeUntouched()
{
    const int frameCount = 20;
    std::vector<float> originalF0;
    originalF0.reserve(static_cast<std::size_t>(frameCount));
    for (int frame = 0; frame < frameCount; ++frame)
        originalF0.push_back(200.0f + 5.0f * static_cast<float>(frame));

    const auto curve = makeTimelineCurve(originalF0);
    const auto timeline = F0Timeline::forCurve(*curve);
    const int writeStart = 5;
    const int writeEnd = 15;
    const auto ops = planLineAnchorOps(
        AudioEditingScheme::Scheme::CorrectedF0Primary,
        originalF0,
        timeline,
        LineAnchor{ timeline.timeAtFrame(writeStart), originalF0[static_cast<std::size_t>(writeStart)] },
        LineAnchor{ timeline.timeAtFrame(writeEnd), originalF0[static_cast<std::size_t>(writeEnd)] },
        0.5f);

    if (ops.size() != 1
        || ops[0].startFrame != writeStart
        || ops[0].endFrameExclusive != writeEnd
        || static_cast<int>(ops[0].f0Data.size()) != writeEnd - writeStart) {
        std::cerr << "boundary test FAILED: ops must cover exactly the anchor range\n";
        return false;
    }

    std::vector<bool> covered(static_cast<std::size_t>(frameCount), false);
    for (const auto& op : ops)
        for (int frame = op.startFrame; frame < op.endFrameExclusive; ++frame)
            covered[static_cast<std::size_t>(frame)] = true;
    for (int frame = 0; frame < frameCount; ++frame) {
        const bool inWriteRegion = frame >= writeStart && frame < writeEnd;
        if (covered[static_cast<std::size_t>(frame)] != inWriteRegion) {
            std::cerr << "boundary test FAILED: frame " << frame << " coverage mismatch\n";
            return false;
        }
    }
    return true;
}

} // namespace

int main()
{
    if (!checkHandDrawStrokeDirectionAndNonMidpoints()) {
        std::cerr << "Manual correction hand-draw direction check failed\n";
        return 1;
    }
    if (!checkHandDrawSingleAndTerminalFrames()) {
        std::cerr << "Manual correction hand-draw boundary check failed\n";
        return 1;
    }
    if (!checkHandDrawStrokeClipsToAvailableFrames()) {
        std::cerr << "Manual correction hand-draw clipping check failed\n";
        return 1;
    }
    if (!checkHandDrawStrokePreservesEditableGaps()) {
        std::cerr << "Manual correction hand-draw editable-gap check failed\n";
        return 1;
    }
    if (!checkEditableGapsAndOperationMetadata()) {
        std::cerr << "Manual correction editable-gap plan check failed\n";
        return 1;
    }
    if (!checkCorrectedF0SchemeKeepsInteriorGaps()) {
        std::cerr << "Manual correction CorrectedF0 gap plan check failed\n";
        return 1;
    }
    if (!checkLogFrequencyInterpolation()) {
        std::cerr << "Manual correction logarithmic interpolation check failed\n";
        return 1;
    }
    if (!checkSourceTrendFitIgnoresUnvoicedFrames()) {
        std::cerr << "Manual correction source trend fit check failed\n";
        return 1;
    }
    if (!checkLineAnchorSourceShapeAtRetuneEndpoints()) {
        std::cerr << "Manual correction line-anchor shape check failed\n";
        return 1;
    }
    if (!checkEmptyPlans()) {
        std::cerr << "Manual correction empty-plan check failed\n";
        return 1;
    }
    if (!checkLineAnchorOpsSkipUvFrames()) {
        std::cerr << "Line-anchor ops must skip unvoiced frames\n";
        return 1;
    }
    if (!checkLineAnchorOpsAllUvIsEmpty()) {
        std::cerr << "Line-anchor ops over an all-unvoiced span must be empty\n";
        return 1;
    }
    if (!checkLineAnchorOpsSameFrameIsSingleFrame()) {
        std::cerr << "Line-anchor ops for two same-frame anchors must be one single-frame op\n";
        return 1;
    }
    if (!checkManualCorrectionUndoRestoresWriteRegionF0()) {
        std::cerr << "Manual correction undo write-region F0 check failed\n";
        return 1;
    }
    if (!checkCommitContentMergesMultipleWrites()) {
        std::cerr << "Multi-write commit merge check failed\n";
        return 1;
    }
    if (!checkPitchShiftKeepsManualBaselineAligned()) {
        std::cerr << "Pitch-shift manual baseline check failed\n";
        return 1;
    }
    if (!checkPureCurveCommitKeepsNoteDomain()) {
        std::cerr << "Manual correction pure-curve note domain check failed\n";
        return 1;
    }
    if (!testManualCorrectionRedoRestoresThreeSegments()) {
        std::cerr << "Manual correction redo segment restoration check failed\n";
        return 1;
    }
    if (!testFrameEmptyShortNoteParameterEditCommits()) {
        std::cerr << "Frame-empty short note parameter commit check failed\n";
        return 1;
    }
    if (!testSameValueParameterEditDoesNotCommit()) {
        std::cerr << "Same-value parameter edit commit check failed\n";
        return 1;
    }
    if (!testSameValueParameterEditWithManualSegmentDoesNotCommit()) {
        std::cerr << "Same-value parameter edit across manual segment check failed\n";
        return 1;
    }
    if (!testNoteDraftChangedRangesExcludeGaps()) {
        std::cerr << "Note draft changed-range gap check failed\n";
        return 1;
    }
    if (!checkLineAnchorCapClampsLargeTargetDeviation()) {
        std::cerr << "Line-anchor semitone cap check failed\n";
        return 1;
    }
    if (!checkLineAnchorOctaveOutlierDoesNotJump()) {
        std::cerr << "Line-anchor octave-outlier check failed\n";
        return 1;
    }
    if (!checkLineAnchorPreservesSourceShapeAndShifts()) {
        std::cerr << "Line-anchor source-shape preservation check failed\n";
        return 1;
    }
    if (!checkLineAnchorLeavesFramesOutsideAnchorRangeUntouched()) {
        std::cerr << "Line-anchor write-region boundary check failed\n";
        return 1;
    }
    return 0;
}
