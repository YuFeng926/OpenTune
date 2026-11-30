// Tests/PlayFromLastStartTests.cpp
//
// docs/播放头走带精简计划.md 波次 3 ④：复合起播命令「从上次起点播放」。
//
// 「从上次起点播放」收敛为一条完整命令（TransportCommand::PlayFromLastStart）：受理时一次
// 提交公开播放位置、播放意图与诊断。旧产品路径（编辑器/ControlEditorBridge）在同一处理器上
// 先 setPosition(起点)、再在未播放时 play()，运行中与淡入中只落点不重定位。复合命令在四种
// 入口各自走既有四个转移动作：淡出中续退、淡入中/稳态播放转淡出、空闲起播。
//
// 覆盖：空闲、运行中（重定位）、淡入中（重定位）、淡出中、无设备、单命令证据，
// 以及与旧两次调用逐块轨迹 + 逐样本 PCM 的等价比对（含旧路径中间块）。
//
// 确定性契约（与 TransportStateMachineTests 同一接缝）：命令受理前与每块状态读取前推进一次
// 呈现代代（presentationEpoch），使投影锚失效、getPosition 落到规范秒（块尾），墙钟噪声不进入
// 断言与比对。

#include "../Source/Content/StandaloneClipContent.h"
#include "../Source/Content/StandaloneContentRepository.h"
#include "../Source/PluginProcessor.h"
#include "../Source/Render/ContentRenderService.h"
#include "../Source/Render/PlaybackReadSource.h"
#include "../Source/StandaloneArrangement.h"
#include "../Source/Utils/PlayHeadState.h"
#include "../Source/Utils/TimeCoordinate.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using OpenTune::OpenTuneAudioProcessor;
using OpenTune::StandaloneArrangement;
using OpenTune::TimeCoordinate::secondsToSamples;
using Phase = OpenTuneAudioProcessor::RuntimePhase;
using Diagnostics = OpenTuneAudioProcessor::TransportStateDiagnostics;

constexpr double kSampleRate = 48000.0;
constexpr int kSmallBlock = 512;
// 0.2 s 淡变 = 9600 样本；5 块 × 2048 = 10240 样本，5 块内到达稳态。
constexpr int kSteadyBlock = 2048;
constexpr double kRampSeconds = 0.2;

// 等价比对的内容接缝：4.0 s 确定性双声道非恒定 PCM。
constexpr double kContentSeconds = 4.0;
constexpr double kTwoPi = 6.283185307179586476925286766559;
constexpr double kEntryStartSeconds = 1.0;
constexpr int kEquivalenceBlock = 512;
constexpr int kEquivalenceBlocks = 6;

int gFailures = 0;

std::string fixed(double value, int decimals)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(decimals) << value;
    return out.str();
}

const char* phaseName(Phase phase)
{
    switch (phase)
    {
        case Phase::Stopped: return "Stopped";
        case Phase::Paused: return "Paused";
        case Phase::Playing: return "Playing";
    }
    return "Unknown";
}

void fail(const std::string& message)
{
    ++gFailures;
    std::cerr << "FAIL: " << message << '\n';
}

void expect(bool condition, const std::string& message)
{
    if (!condition)
        fail(message);
}

void expectInt(const std::string& group, const char* field, long long expected, long long actual)
{
    if (expected != actual)
        fail(group + " " + field + ": expected " + std::to_string(expected)
             + " actual " + std::to_string(actual));
}

void expectFloat(const std::string& group, const char* field, float expected, float actual)
{
    if (expected != actual)
        fail(group + " " + field + ": expected " + fixed(expected, 9)
             + " actual " + fixed(actual, 9));
}

void expectPhase(const std::string& group, const char* field, Phase expected, Phase actual)
{
    if (expected != actual)
        fail(group + " " + field + ": expected " + phaseName(expected)
             + " actual " + phaseName(actual));
}

void printCase(const std::string& line)
{
    std::cout << line << '\n';
}

int rampTotal()
{
    return static_cast<int>(secondsToSamples(kRampSeconds, kSampleRate));
}

// 产品增益包络递推的逐样本复刻（processBlock 内先乘当前增益再向目标递推）。
std::pair<float, int> advanceEnvelope(float gain, int remaining, float target, int numSamples)
{
    for (int i = 0; i < numSamples; ++i) {
        if (remaining > 0) {
            gain += (target - gain) / static_cast<float>(remaining);
            --remaining;
            if (remaining == 0)
                gain = target;
        }
    }
    return { gain, remaining };
}

// 命令受理前/状态读取前钉死呈现读：推进呈现代代使投影锚失效，呈现读落到规范秒。
void pinPresentedRead(OpenTuneAudioProcessor& processor)
{
    const_cast<OpenTune::PlayHeadState&>(processor.getPlayHeadState())
        .presentationEpoch.fetch_add(1, std::memory_order_release);
}

std::shared_ptr<juce::AudioBuffer<float>> makeTestPcm(double sampleRate)
{
    const int numSamples = static_cast<int>(std::llround(sampleRate * kContentSeconds));
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(2, numSamples);
    for (int i = 0; i < numSamples; ++i) {
        const double seconds = static_cast<double>(i) / sampleRate;
        pcm->setSample(0, i, static_cast<float>(0.45 * std::sin(kTwoPi * 440.0 * seconds)));
        pcm->setSample(1, i, static_cast<float>(0.45 * std::sin(kTwoPi * 587.0 * seconds)));
    }
    // 0.5 s 处幅度识别脉冲（两声道不同极性，便于区分声道与内容偏移）。
    const int pulse = static_cast<int>(std::llround(sampleRate * 0.5));
    pcm->setSample(0, pulse, 0.95f);
    pcm->setSample(1, pulse, -0.70f);
    pcm->setSample(0, pulse + 1, -0.80f);
    pcm->setSample(1, pulse + 1, 0.60f);
    return pcm;
}

class Fixture
{
public:
    Fixture(int blockSize, bool prepare = true, bool withContent = false)
        : blockSize_(blockSize)
    {
        if (prepare) {
            processor_.prepareToPlay(kSampleRate, blockSize_);
            processor_.getStandaloneArrangement()->setVisibleTrackCount(1);
            if (withContent)
                installTestClip();
        }
        output_.setSize(juce::jmax(2, processor_.getTotalNumOutputChannels()), blockSize_);
    }

    OpenTuneAudioProcessor& processor() noexcept { return processor_; }
    Diagnostics diag() const { return processor_.getTransportStateDiagnostics(); }
    const juce::AudioBuffer<float>& lastBlock() const noexcept { return output_; }

    void runBlock()
    {
        output_.setSize(juce::jmax(2, processor_.getTotalNumOutputChannels()), blockSize_,
                        false, false, true);
        output_.clear();
        juce::MidiBuffer midi;
        processor_.processBlock(output_, midi);
    }

    void runBlocks(int count)
    {
        for (int i = 0; i < count; ++i)
            runBlock();
    }

private:
    // 内容接缝（与 TransportStateMachineTests 相同）：createClip → applyImportedSource +
    // applyAudioBuffer → publishPlaybackSource → insertPlacement → refreshStandalonePlaybackSnapshot。
    void installTestClip()
    {
        auto* arrangement = processor_.getStandaloneArrangement();
        auto* repository = processor_.getStandaloneContentRepository();
        auto* renderService = processor_.getContentRenderService();

        const auto key = repository->createClip();
        auto* clip = repository->findClip(key);

        pcm_ = makeTestPcm(kSampleRate);
        OpenTune::SourceWindow window;
        window.sourceId = 1;
        window.sourceEndSeconds = kContentSeconds;
        OpenTune::NativePcmSource native;
        native.buffer = pcm_;
        native.sampleRate = kSampleRate;
        native.audioRevision = 1;
        clip->applyImportedSource(window, native, 0);
        clip->applyAudioBuffer(pcm_, kSampleRate);

        const auto snapshot = processor_.getContentSnapshot(key);
        renderService->publishPlaybackSource(
            key,
            OpenTune::makePlaybackReadSource(
                key, snapshot, snapshot->nativeSource, snapshot->audioBuffer,
                snapshot->audioSampleRate, snapshot->firstCanonicalSample,
                renderService->getOrCreateRenderCache(key),
                renderService->getTimeStretchCache()));

        StandaloneArrangement::Placement placement;
        placement.contentKey = key;
        placement.timelineStartSeconds = 0.0;
        placement.durationSeconds = kContentSeconds;
        placement.name = "play-from-last-start";
        arrangement->insertPlacement(0, placement);
        processor_.refreshStandalonePlaybackSnapshot();
    }

    juce::ScopedJuceInitialiser_GUI juceInitialiser_;
    OpenTuneAudioProcessor processor_;
    std::shared_ptr<juce::AudioBuffer<float>> pcm_;
    juce::AudioBuffer<float> output_;
    int blockSize_;
};

// ---------------------------------------------------------------------------
// 空闲入口：暂停态 Seek 落点后，一次受理即公开起点与播放意图；块首从零增益起播。
// ---------------------------------------------------------------------------
void caseIdle()
{
    const std::string group = "idle";
    Fixture fixture(kSmallBlock);
    auto& processor = fixture.processor();
    const int ramp = rampTotal();

    processor.setPosition(2.5);
    fixture.runBlock();   // Seek 落地：暂停态直接落点，双游标到 2.5
    const auto landed = fixture.diag();
    expectPhase(group, "seek.ph", Phase::Paused, landed.phase);
    expectInt(group, "seek.arc", secondsToSamples(2.5, kSampleRate), landed.audioReadCursor);
    expect(processor.getPlayStartPosition() == 2.5, group + " setPosition 未把起点置为 2.5");

    processor.playFromLastStart();

    const double echo = processor.getPosition();
    const bool playing = processor.isPlaying();
    const double start = processor.getPlayStartPosition();
    const auto beforeBlock = fixture.diag();
    printCase("case=idle echo pos=" + fixed(echo, 6) + " iso=" + (playing ? "1" : "0")
              + " psp=" + fixed(start, 6)
              + " blockStartGain=" + fixed(beforeBlock.currentOutputGain, 9));

    expect(echo == 2.5, group + " 受理即回显位置 expected=2.5 actual=" + fixed(echo, 9));
    expect(playing, group + " 受理即公开播放意图 true");
    expect(start == 2.5, group + " 受理不得改写起点 actual=" + fixed(start, 9));
    // 块首样本增益：淡入从 0 起（受理块的块首值就是块前诊断的当前增益）。
    expectFloat(group, "blockStart.g", 0.0f, beforeBlock.currentOutputGain);

    fixture.runBlock();
    const auto after = fixture.diag();
    const auto envelope = advanceEnvelope(0.0f, ramp, 1.0f, kSmallBlock);
    printCase("case=idle after ph=" + std::string(phaseName(after.phase))
              + " arc=" + std::to_string(after.audioReadCursor)
              + " tc=" + std::to_string(after.transportCursor)
              + " g=" + fixed(after.currentOutputGain, 9)
              + " tg=" + fixed(after.targetOutputGain, 9)
              + " ramp=" + std::to_string(after.rampSamplesRemaining));

    expectPhase(group, "ph", Phase::Playing, after.phase);
    // 块首双游标对齐起点样本，本块推进一个块长。
    expectInt(group, "arc", secondsToSamples(2.5, kSampleRate) + kSmallBlock,
              after.audioReadCursor);
    expectInt(group, "tc", after.audioReadCursor, after.transportCursor);
    expectFloat(group, "g", envelope.first, after.currentOutputGain);
    expectFloat(group, "tg", 1.0f, after.targetOutputGain);
    expectInt(group, "ramp", ramp - kSmallBlock, after.rampSamplesRemaining);
}

// ---------------------------------------------------------------------------
// 运行中入口：稳态播放时受理必须重定位到起点 —— 从当前增益转淡出，落点游标与终态是起点。
// 旧实现（普通 Play）在稳态不额外动作，会吞掉目标位置；这里逐字段钉住转移动作。
// ---------------------------------------------------------------------------
void caseRunning()
{
    const std::string group = "running";
    Fixture fixture(kSteadyBlock);
    auto& processor = fixture.processor();
    const int ramp = rampTotal();
    const int64_t startSample = secondsToSamples(kEntryStartSeconds, kSampleRate);

    processor.setPosition(kEntryStartSeconds);
    fixture.runBlock();   // Seek 落地，起点 = 1.0 s
    processor.play();
    fixture.runBlocks(5);   // 5 * 2048 = 10240 > 9600：淡入结束，稳态

    const auto steady = fixture.diag();
    printCase("case=running steady ph=" + std::string(phaseName(steady.phase))
              + " act=" + (steady.transitionActive ? "1" : "0")
              + " arc=" + std::to_string(steady.audioReadCursor)
              + " g=" + fixed(steady.currentOutputGain, 9)
              + " ramp=" + std::to_string(steady.rampSamplesRemaining));
    expectPhase(group, "steady.ph", Phase::Playing, steady.phase);
    expect(!steady.transitionActive, group + " 5 块后应已到达稳态");
    expectFloat(group, "steady.g", 1.0f, steady.currentOutputGain);
    expect(processor.getPlayStartPosition() == kEntryStartSeconds, group + " play 未把起点置为 1.0");
    // 播放头已按块推进远离起点：重定位必须是真位移，而不是「无事可做」。
    expect(steady.audioReadCursor > startSample, group + " 稳态播放头未推进到起点之后");

    processor.playFromLastStart();

    const double echo = processor.getPosition();
    const bool playing = processor.isPlaying();
    printCase("case=running echo pos=" + fixed(echo, 6) + " iso=" + (playing ? "1" : "0")
              + " psp=" + fixed(processor.getPlayStartPosition(), 6));
    expect(echo == kEntryStartSeconds,
           group + " 受理即回显起点 expected=1.0 actual=" + fixed(echo, 9));
    expect(playing, group + " 受理即公开播放意图 true");

    fixture.runBlock();
    const auto after = fixture.diag();
    printCase("case=running after ph=" + std::string(phaseName(after.phase))
              + " act=" + (after.transitionActive ? "1" : "0")
              + " arc=" + std::to_string(after.audioReadCursor)
              + " tc=" + std::to_string(after.transportCursor)
              + " tcc=" + std::to_string(after.transitionCompletionCursor)
              + " tcp=" + phaseName(after.transitionCompletionPhase)
              + " tg=" + fixed(after.targetOutputGain, 9)
              + " ramp=" + std::to_string(after.rampSamplesRemaining));
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expect(after.transitionActive, group + " 运行中受理必须开启转移");
    expectFloat(group, "tg", 0.0f, after.targetOutputGain);
    expectInt(group, "ramp", ramp - kSteadyBlock, after.rampSamplesRemaining);
    expectInt(group, "tc", startSample, after.transportCursor);
    expectInt(group, "tcc", startSample, after.transitionCompletionCursor);
    expectPhase(group, "tcp", Phase::Playing, after.transitionCompletionPhase);
    expectInt(group, "arc", steady.audioReadCursor + kSteadyBlock, after.audioReadCursor);
}

// ---------------------------------------------------------------------------
// 淡入中入口：从当前增益转淡出，落点游标与终态是起点；本块继续推进一个块长。
// ---------------------------------------------------------------------------
void caseFadingIn()
{
    const std::string group = "fading-in";
    Fixture fixture(kSteadyBlock);
    auto& processor = fixture.processor();
    const int ramp = rampTotal();
    const int64_t startSample = secondsToSamples(kEntryStartSeconds, kSampleRate);

    processor.setPosition(kEntryStartSeconds);
    fixture.runBlock();   // Seek 落地
    processor.play();
    fixture.runBlock();   // 正在淡入

    const auto fadingIn = fixture.diag();
    printCase("case=fading-in before ph=" + std::string(phaseName(fadingIn.phase))
              + " act=" + (fadingIn.transitionActive ? "1" : "0")
              + " arc=" + std::to_string(fadingIn.audioReadCursor)
              + " tg=" + fixed(fadingIn.targetOutputGain, 9)
              + " ramp=" + std::to_string(fadingIn.rampSamplesRemaining));
    expect(fadingIn.transitionActive && fadingIn.targetOutputGain == 1.0f,
           group + " 前置未处于淡入");
    expect(processor.getPlayStartPosition() == kEntryStartSeconds, group + " 前置起点不是 1.0");

    processor.playFromLastStart();

    const double echo = processor.getPosition();
    expect(echo == kEntryStartSeconds,
           group + " 受理即回显起点 expected=1.0 actual=" + fixed(echo, 9));
    expect(processor.isPlaying(), group + " 受理即公开播放意图 true");

    fixture.runBlock();
    const auto after = fixture.diag();
    printCase("case=fading-in after ph=" + std::string(phaseName(after.phase))
              + " act=" + (after.transitionActive ? "1" : "0")
              + " arc=" + std::to_string(after.audioReadCursor)
              + " tc=" + std::to_string(after.transportCursor)
              + " tcc=" + std::to_string(after.transitionCompletionCursor)
              + " tcp=" + phaseName(after.transitionCompletionPhase)
              + " tg=" + fixed(after.targetOutputGain, 9)
              + " ramp=" + std::to_string(after.rampSamplesRemaining));
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expect(after.transitionActive, group + " 淡入中受理必须开启转移");
    expectFloat(group, "tg", 0.0f, after.targetOutputGain);
    expectInt(group, "ramp", ramp - kSteadyBlock, after.rampSamplesRemaining);
    expectInt(group, "tc", startSample, after.transportCursor);
    expectInt(group, "tcc", startSample, after.transitionCompletionCursor);
    expectPhase(group, "tcp", Phase::Playing, after.transitionCompletionPhase);
    expectInt(group, "arc", fadingIn.audioReadCursor + kSteadyBlock, after.audioReadCursor);
}

// ---------------------------------------------------------------------------
// 淡出中入口：按同向续退把冻结游标改回起点，落点相位为 Playing。
// ---------------------------------------------------------------------------
void caseFadingOut()
{
    const std::string group = "fading-out";
    Fixture fixture(kSmallBlock);
    auto& processor = fixture.processor();

    processor.setPosition(1.5);
    fixture.runBlock();   // Seek 落地，起点 = 1.5
    processor.play();
    fixture.runBlock();   // 淡入中
    const auto fadingIn = fixture.diag();
    expect(fadingIn.transitionActive && fadingIn.targetOutputGain == 1.0f,
           group + " 前置未进入淡入");

    processor.pause();   // pause 不写起点，playStartPosition_ 保持 1.5
    fixture.runBlock();  // 正在淡出
    const auto fadingOut = fixture.diag();
    printCase("case=fading-out before ph=" + std::string(phaseName(fadingOut.phase))
              + " tcp=" + std::string(phaseName(fadingOut.transitionCompletionPhase))
              + " act=" + (fadingOut.transitionActive ? "1" : "0")
              + " tg=" + fixed(fadingOut.targetOutputGain, 9)
              + " ramp=" + std::to_string(fadingOut.rampSamplesRemaining));
    expect(fadingOut.transitionActive && fadingOut.targetOutputGain == 0.0f,
           group + " 前置未处于淡出");
    expect(processor.getPlayStartPosition() == 1.5, group + " pause 不得改写起点");

    processor.playFromLastStart();
    fixture.runBlock();

    const auto after = fixture.diag();
    const int64_t startSample = secondsToSamples(1.5, kSampleRate);
    printCase("case=fading-out after ph=" + std::string(phaseName(after.phase))
              + " tcp=" + std::string(phaseName(after.transitionCompletionPhase))
              + " act=" + (after.transitionActive ? "1" : "0")
              + " tc=" + std::to_string(after.transportCursor)
              + " tcc=" + std::to_string(after.transitionCompletionCursor)
              + " tg=" + fixed(after.targetOutputGain, 9)
              + " ramp=" + std::to_string(after.rampSamplesRemaining));

    expectPhase(group, "ph", Phase::Playing, after.phase);
    expect(after.transitionActive, group + " 续退后应保持淡出转移");
    expectFloat(group, "tg", 0.0f, after.targetOutputGain);
    expectInt(group, "tc", startSample, after.transportCursor);
    expectInt(group, "tcc", startSample, after.transitionCompletionCursor);
    expectPhase(group, "tcp", Phase::Playing, after.transitionCompletionPhase);
    expectInt(group, "ramp", fadingOut.rampSamplesRemaining - kSmallBlock,
              after.rampSamplesRemaining);
}

// ---------------------------------------------------------------------------
// 无设备入口：不 prepare、不跑块，受理后立刻读到目标秒与播放意图。
// ---------------------------------------------------------------------------
void caseNoDevice()
{
    const std::string group = "no-device";
    Fixture fixture(kSmallBlock, /*prepare=*/ false);
    auto& processor = fixture.processor();

    processor.setPosition(3.25);
    processor.playFromLastStart();

    const double pos = processor.getPosition();
    const bool playing = processor.isPlaying();
    const double start = processor.getPlayStartPosition();
    printCase("case=no-device pos=" + fixed(pos, 6) + " iso=" + (playing ? "1" : "0")
              + " psp=" + fixed(start, 6));

    expect(pos == 3.25, group + " 无设备时未立刻读到目标秒 expected=3.25 actual="
                            + fixed(pos, 9));
    expect(playing, group + " 无设备时未立刻读到播放意图 true");
    expect(start == 3.25, group + " 受理不得改写起点 actual=" + fixed(start, 9));
}

// ---------------------------------------------------------------------------
// 单命令证据：两次受理之间没有独立的 Seek 生效，每次受理只发布一次状态。
// ---------------------------------------------------------------------------
void caseSingleCommand()
{
    const std::string group = "single-command";
    Fixture fixture(kSmallBlock);
    auto& processor = fixture.processor();

    processor.setPosition(2.5);
    fixture.runBlock();   // Seek 落地

    const auto& state = processor.getPlayHeadState();
    const uint64_t epochBefore = state.presentationEpoch.load(std::memory_order_acquire);

    processor.playFromLastStart();
    const uint64_t epochFirst = state.presentationEpoch.load(std::memory_order_acquire);
    const double posFirst = processor.getPosition();
    processor.playFromLastStart();
    const uint64_t epochSecond = state.presentationEpoch.load(std::memory_order_acquire);
    const double posSecond = processor.getPosition();
    const double start = processor.getPlayStartPosition();

    printCase("case=single-command pos1=" + fixed(posFirst, 6)
              + " pos2=" + fixed(posSecond, 6)
              + " psp=" + fixed(start, 6)
              + " epochDelta1=" + std::to_string(epochFirst - epochBefore)
              + " epochDelta2=" + std::to_string(epochSecond - epochFirst));
    expect(posFirst == posSecond, group + " 两次受理回显位置不同 expected="
                                       + fixed(posFirst, 9) + " actual=" + fixed(posSecond, 9));
    expect(posFirst == 2.5, group + " 回显位置 expected=2.5 actual=" + fixed(posFirst, 9));
    expect(start == 2.5, group + " 受理不得改写起点 actual=" + fixed(start, 9));
    // 一次受理 = 一次状态发布：presentationEpoch 每次只 +1（旧的两次调用会 +2）。
    expect(epochFirst - epochBefore == 1,
           group + " 首次受理发布次数 expected=1 actual="
               + std::to_string(epochFirst - epochBefore));
    expect(epochSecond - epochFirst == 1,
           group + " 第二次受理发布次数 expected=1 actual="
               + std::to_string(epochSecond - epochFirst));

    fixture.runBlock();
    const auto after = fixture.diag();
    printCase("case=single-command after ph=" + std::string(phaseName(after.phase))
              + " arc=" + std::to_string(after.audioReadCursor)
              + " tc=" + std::to_string(after.transportCursor));
    // 两次受理之间不跑块：块首只看到最后一条复合命令，读前沿只能从起点样本推进一个块长。
    // 若复合命令被降级为两次提交，中间块会先消费独立的 Seek 并落在别处。
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expectInt(group, "arc", secondsToSamples(2.5, kSampleRate) + kSmallBlock,
              after.audioReadCursor);
    expectInt(group, "tc", after.audioReadCursor, after.transportCursor);
}

// ---------------------------------------------------------------------------
// Stop 后从上次起点播放：Stop 只提交落点 0（不改写起点）；停止态受理复合命令
// 一次公开起点与播放意图，块首双游标对齐起点后开始淡入。
// ---------------------------------------------------------------------------
void casePlayFromLastStartAfterStop()
{
    const std::string group = "play-from-last-start-after-stop";
    Fixture fixture(kSteadyBlock);
    auto& processor = fixture.processor();
    const int ramp = rampTotal();
    const int64_t startSample = secondsToSamples(kEntryStartSeconds, kSampleRate);

    processor.setPosition(kEntryStartSeconds);
    fixture.runBlock();   // Seek 落地：暂停态直接落点，起点 = 1.0 s
    pinPresentedRead(processor);
    processor.play();
    fixture.runBlocks(5);   // 5 * 2048 = 10240 > 9600：淡入结束，稳态

    pinPresentedRead(processor);
    processor.stop();
    fixture.runBlocks(25);   // 9600 样本淡出在 5 块内完成，其余块停在 Stopped

    const auto stopped = fixture.diag();
    printCase("case=stop-then-play stopped ph=" + std::string(phaseName(stopped.phase))
              + " arc=" + std::to_string(stopped.audioReadCursor)
              + " tc=" + std::to_string(stopped.transportCursor)
              + " g=" + fixed(stopped.currentOutputGain, 9)
              + " psp=" + fixed(processor.getPlayStartPosition(), 6));
    expectPhase(group, "stopped.ph", Phase::Stopped, stopped.phase);
    expectInt(group, "stopped.arc", 0, stopped.audioReadCursor);
    expectInt(group, "stopped.tc", 0, stopped.transportCursor);
    expectFloat(group, "stopped.g", 0.0f, stopped.currentOutputGain);
    expect(!stopped.transitionActive, group + " Stop 落点后 transition 未结束");
    expect(!processor.isPlaying(), group + " Stop 落点后 isPlaying 仍为真");
    expect(processor.getPlayStartPosition() == kEntryStartSeconds,
           group + " Stop 不得改写起点 actual="
               + fixed(processor.getPlayStartPosition(), 9));

    processor.playFromLastStart();

    const double echo = processor.getPosition();
    const bool playing = processor.isPlaying();
    printCase("case=stop-then-play echo pos=" + fixed(echo, 6) + " iso=" + (playing ? "1" : "0")
              + " psp=" + fixed(processor.getPlayStartPosition(), 6));
    expect(echo == kEntryStartSeconds,
           group + " 受理即回显起点 expected=1.0 actual=" + fixed(echo, 9));
    expect(playing, group + " 受理即公开播放意图 true");
    expect(processor.getPlayStartPosition() == kEntryStartSeconds,
           group + " 受理不得改写起点 actual="
               + fixed(processor.getPlayStartPosition(), 9));

    fixture.runBlock();
    const auto after = fixture.diag();
    const auto envelope = advanceEnvelope(0.0f, ramp, 1.0f, kSteadyBlock);
    // 空闲起播：块首双游标对齐起点样本，本块推进一个块长（起点样本本身是块首值）。
    printCase("case=stop-then-play after ph=" + std::string(phaseName(after.phase))
              + " arc=" + std::to_string(after.audioReadCursor)
              + " tc=" + std::to_string(after.transportCursor)
              + " start=" + std::to_string(startSample)
              + " g=" + fixed(after.currentOutputGain, 9)
              + " tg=" + fixed(after.targetOutputGain, 9));
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expectInt(group, "arc", startSample + kSteadyBlock, after.audioReadCursor);
    expectInt(group, "tc", after.audioReadCursor, after.transportCursor);
    expectFloat(group, "tg", 1.0f, after.targetOutputGain);
    expectFloat(group, "g", envelope.first, after.currentOutputGain);
    expectInt(group, "ramp", envelope.second, after.rampSamplesRemaining);
}

// ---------------------------------------------------------------------------
// pauseAtLastStart 落到 playStart：编辑器入口 = pauseAtPosition(getPlayStartPosition())。
// setPosition 同时写起点（3.0），Seek 的 F 与 L 都是目标秒，块尾镜像也回到 3.0；随后
// play() 的起点取受理时的呈现秒（同样是 3.0），因此复合入口落到起点 3.0。
// ---------------------------------------------------------------------------
void casePauseAtLastStart()
{
    const std::string group = "pause-at-last-start";
    Fixture fixture(kSteadyBlock);
    auto& processor = fixture.processor();

    processor.setPosition(kEntryStartSeconds);
    fixture.runBlock();   // Seek 落地
    pinPresentedRead(processor);
    processor.play();
    fixture.runBlocks(5);   // 稳态

    pinPresentedRead(processor);
    processor.setPosition(3.0);   // Seek 同时把起点写为 3.0（既有语义）
    fixture.runBlock();           // 稳态 Seek：从当前增益转淡出，落点 3.0
    const double startAfterSeek = processor.getPlayStartPosition();
    expect(startAfterSeek == 3.0, group + " setPosition 应把起点写为 3.0 actual="
                                     + fixed(startAfterSeek, 9));

    pinPresentedRead(processor);
    processor.play();
    fixture.runBlock();   // 淡出中受理：起点仍是 3.0
    const double startAtPauseAt = processor.getPlayStartPosition();
    expect(startAtPauseAt == 3.0, group + " play 受理后起点应保持 3.0 actual="
                                     + fixed(startAtPauseAt, 9));

    pinPresentedRead(processor);
    processor.pauseAtPosition(processor.getPlayStartPosition());
    fixture.runBlocks(25);

    const auto landed = fixture.diag();
    const int64_t landing = secondsToSamples(startAtPauseAt, kSampleRate);
    printCase("case=pause-at-last-start startAfterSeek=" + fixed(startAfterSeek, 6)
              + " startAtPauseAt=" + fixed(startAtPauseAt, 6)
              + " ph=" + phaseName(landed.phase)
              + " arc=" + std::to_string(landed.audioReadCursor)
              + " tc=" + std::to_string(landed.transportCursor)
              + " g=" + fixed(landed.currentOutputGain, 9)
              + " tg=" + fixed(landed.targetOutputGain, 9)
              + " ramp=" + std::to_string(landed.rampSamplesRemaining));
    expectPhase(group, "ph", Phase::Paused, landed.phase);
    expectInt(group, "arc", landing, landed.audioReadCursor);
    expectInt(group, "tc", landing, landed.transportCursor);
    expectFloat(group, "g", 0.0f, landed.currentOutputGain);
    expectFloat(group, "tg", 0.0f, landed.targetOutputGain);
    expectInt(group, "ramp", 0, landed.rampSamplesRemaining);
    expect(!landed.transitionActive, group + " 落点后 transition 未结束");
    expect(landing == secondsToSamples(3.0, kSampleRate),
           group + " 落点应为 3.0 actual=" + std::to_string(landing));
}

// ===========================================================================
// 第 7 组：与旧两次调用（setPosition + play）的逐块轨迹与逐样本 PCM 等价。
// ===========================================================================

enum class Entry { Idle, FadingOut, FadingIn, SteadyPlaying };

const char* entryName(Entry entry)
{
    switch (entry) {
        case Entry::Idle: return "Idle";
        case Entry::FadingOut: return "FadingOut";
        case Entry::FadingIn: return "FadingIn";
        case Entry::SteadyPlaying: return "SteadyPlaying";
    }
    return "Unknown";
}

struct BlockSnapshot
{
    Diagnostics diagnostics;
    double position{0.0};
    bool playing{false};
    std::vector<float> channel[2];
};

std::vector<BlockSnapshot> recordBlocks(Fixture& fixture, int count)
{
    std::vector<BlockSnapshot> blocks;
    blocks.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        fixture.runBlock();
        // 钉死呈现读：每块状态读取前推进呈现代际，getPosition 落到规范秒（块尾）。
        pinPresentedRead(fixture.processor());
        BlockSnapshot snapshot;
        snapshot.diagnostics = fixture.diag();
        snapshot.position = fixture.processor().getPosition();
        snapshot.playing = fixture.processor().isPlaying();
        const auto& block = fixture.lastBlock();
        for (int ch = 0; ch < 2; ++ch) {
            snapshot.channel[ch].resize(static_cast<size_t>(kEquivalenceBlock));
            std::copy(block.getReadPointer(ch), block.getReadPointer(ch) + kEquivalenceBlock,
                      snapshot.channel[ch].begin());
        }
        blocks.push_back(std::move(snapshot));
    }
    return blocks;
}

std::string tupleText(const BlockSnapshot& snapshot)
{
    const auto& d = snapshot.diagnostics;
    return "ph=" + std::string(phaseName(d.phase))
        + " arc=" + std::to_string(d.audioReadCursor)
        + " tc=" + std::to_string(d.transportCursor)
        + " tcc=" + std::to_string(d.transitionCompletionCursor)
        + " tcp=" + phaseName(d.transitionCompletionPhase)
        + " g=" + fixed(d.currentOutputGain, 9)
        + " tg=" + fixed(d.targetOutputGain, 9)
        + " ramp=" + std::to_string(d.rampSamplesRemaining)
        + " act=" + (d.transitionActive ? "1" : "0")
        + " pos=" + fixed(snapshot.position, 9)
        + " iso=" + (snapshot.playing ? "1" : "0");
}

// 四类入口的起始状态搭建（两条路径共用同一搭建序列）。
// 命令受理前钉死呈现读：pause() 在稳态/淡入中受理，F 取规范秒而非墙钟投影。
void setupEntry(Fixture& fixture, Entry entry)
{
    auto& processor = fixture.processor();

    pinPresentedRead(processor);
    processor.setPosition(kEntryStartSeconds);
    fixture.runBlock();   // Seek 落地：暂停态直接落点，起点 = 播放头 = 1.0 s
    if (entry == Entry::Idle)
        return;

    pinPresentedRead(processor);
    processor.play();     // 起点 = 1.0 s，启动淡入
    fixture.runBlock();
    if (entry == Entry::FadingIn)
        return;

    if (entry == Entry::SteadyPlaying) {
        fixture.runBlocks(19);   // 20 * 512 = 10240 > 9600：淡入结束，稳态
        return;
    }

    pinPresentedRead(processor);
    processor.pause();    // 起点不变；淡出到冻结秒
    fixture.runBlock();
}

void expectEntryState(const std::string& group, Entry entry, Fixture& fixture)
{
    pinPresentedRead(fixture.processor());
    const auto d = fixture.diag();
    const int ramp = rampTotal();
    const int64_t startSample = secondsToSamples(kEntryStartSeconds, kSampleRate);
    const BlockSnapshot entryState{ d, fixture.processor().getPosition(),
                                    fixture.processor().isPlaying(), {} };
    printCase("case=" + group + " entry=" + entryName(entry)
              + " entryState " + tupleText(entryState));

    expect(fixture.processor().getPlayStartPosition() == kEntryStartSeconds,
           group + " 起始状态起点不是 1.0");

    switch (entry) {
        case Entry::Idle:
            expectPhase(group, "entry.ph", Phase::Paused, d.phase);
            expect(!d.transitionActive, group + " Idle 起始状态不应有 transition");
            expectInt(group, "entry.arc", startSample, d.audioReadCursor);
            expectInt(group, "entry.tc", startSample, d.transportCursor);
            break;
        case Entry::FadingIn:
            expectPhase(group, "entry.ph", Phase::Playing, d.phase);
            expect(d.transitionActive && d.targetOutputGain == 1.0f,
                   group + " FadingIn 起始状态应为淡入");
            expectInt(group, "entry.arc", startSample + kEquivalenceBlock, d.audioReadCursor);
            expectInt(group, "entry.tc", startSample + kEquivalenceBlock, d.transportCursor);
            expectInt(group, "entry.ramp", ramp - kEquivalenceBlock, d.rampSamplesRemaining);
            break;
        case Entry::SteadyPlaying:
            expectPhase(group, "entry.ph", Phase::Playing, d.phase);
            expect(!d.transitionActive, group + " SteadyPlaying 起始状态应已结束淡入");
            expectFloat(group, "entry.g", 1.0f, d.currentOutputGain);
            expectInt(group, "entry.arc", startSample + 20 * kEquivalenceBlock,
                      d.audioReadCursor);
            expectInt(group, "entry.tc", startSample + 20 * kEquivalenceBlock,
                      d.transportCursor);
            expect(d.audioReadCursor > startSample, group + " 播放头未远离起点");
            break;
        case Entry::FadingOut:
            expectPhase(group, "entry.ph", Phase::Playing, d.phase);
            expect(d.transitionActive && d.targetOutputGain == 0.0f,
                   group + " FadingOut 起始状态应为淡出");
            expectPhase(group, "entry.tcp", Phase::Paused, d.transitionCompletionPhase);
            expectInt(group, "entry.arc", startSample + 2 * kEquivalenceBlock,
                      d.audioReadCursor);
            break;
    }
}

class EntryTrajectory
{
public:
    EntryTrajectory(const char* pathLabel, Entry entry, bool oldPath, bool interleavedBlock)
    {
        Fixture fixture(kEquivalenceBlock, /*prepare=*/ true, /*withContent=*/ true);
        setupEntry(fixture, entry);
        expectEntryState(pathLabel, entry, fixture);

        auto& processor = fixture.processor();
        if (oldPath) {
            // 旧产品路径（波次 3 之前编辑器/ControlEditorBridge 的实现）：
            //   setPosition(getPlayStartPosition());
            //   if (!isPlaying()) play();
            const double start = processor.getPlayStartPosition();
            processor.setPosition(start);
            if (interleavedBlock) {
                // 旧路径的中间块：控制线程两次调用之间插入一个音频块，Seek 先被消费。
                // 中间块本身也入轨迹（旧路径的第 0 块），第二次调用后的块从索引 1 起。
                blocks_ = recordBlocks(fixture, 1);
                if (!processor.isPlaying())
                    processor.play();
                auto rest = recordBlocks(fixture, kEquivalenceBlocks);
                blocks_.insert(blocks_.end(), rest.begin(), rest.end());
            } else {
                if (!processor.isPlaying())
                    processor.play();
                blocks_ = recordBlocks(fixture, kEquivalenceBlocks);
            }
        } else {
            processor.playFromLastStart();
            blocks_ = recordBlocks(fixture, kEquivalenceBlocks);
        }
    }

    const std::vector<BlockSnapshot>& blocks() const noexcept { return blocks_; }

private:
    std::vector<BlockSnapshot> blocks_;
};

// 对齐后逐字段比对；淡出中入口的旧路径中间块允许一个已命名的差异：
// 旧中间 Seek 以 Q = isPlaying() = false（Paused）续退，复合命令以 Q = Playing 续退。
struct CompareOptions
{
    bool allowCompletionPhaseOnFirstBlock{false};
};

void compareTrajectories(const std::string& group, Entry entry, int offset,
                         const std::vector<BlockSnapshot>& reference,
                         const std::vector<BlockSnapshot>& candidate,
                         CompareOptions options)
{
    int tupleEqual = 0;
    int pcmEqual = 0;
    double maxPcmDiff = 0.0;
    int pcmDiffSamples = 0;
    bool completionPhaseDiff = false;

    for (int i = 0; i < kEquivalenceBlocks; ++i) {
        const auto& expected = reference[static_cast<size_t>(i)];
        const auto& actual = candidate[static_cast<size_t>(offset + i)];
        const std::string where = group + " entry=" + entryName(entry)
            + " new.b=" + std::to_string(i) + " old.b=" + std::to_string(offset + i);
        const auto& e = expected.diagnostics;
        const auto& a = actual.diagnostics;
        bool tupleOk = true;

        if (e.phase != a.phase) {
            fail(where + " phase expected=" + phaseName(e.phase) + " actual=" + phaseName(a.phase));
            tupleOk = false;
        }
        if (e.audioReadCursor != a.audioReadCursor) {
            fail(where + " audioReadCursor expected=" + std::to_string(e.audioReadCursor)
                 + " actual=" + std::to_string(a.audioReadCursor));
            tupleOk = false;
        }
        if (e.transportCursor != a.transportCursor) {
            fail(where + " transportCursor expected=" + std::to_string(e.transportCursor)
                 + " actual=" + std::to_string(a.transportCursor));
            tupleOk = false;
        }
        if (e.transitionCompletionCursor != a.transitionCompletionCursor) {
            fail(where + " transitionCompletionCursor expected="
                 + std::to_string(e.transitionCompletionCursor)
                 + " actual=" + std::to_string(a.transitionCompletionCursor));
            tupleOk = false;
        }
        if (e.transitionCompletionPhase != a.transitionCompletionPhase) {
            if (options.allowCompletionPhaseOnFirstBlock && i == 0
                && e.transitionCompletionPhase == Phase::Playing
                && a.transitionCompletionPhase == Phase::Paused) {
                completionPhaseDiff = true;
            } else {
                fail(where + " transitionCompletionPhase expected="
                     + phaseName(e.transitionCompletionPhase)
                     + " actual=" + phaseName(a.transitionCompletionPhase));
                tupleOk = false;
            }
        }
        if (e.currentOutputGain != a.currentOutputGain) {
            fail(where + " currentOutputGain expected=" + fixed(e.currentOutputGain, 9)
                 + " actual=" + fixed(a.currentOutputGain, 9));
            tupleOk = false;
        }
        if (e.targetOutputGain != a.targetOutputGain) {
            fail(where + " targetOutputGain expected=" + fixed(e.targetOutputGain, 9)
                 + " actual=" + fixed(a.targetOutputGain, 9));
            tupleOk = false;
        }
        if (e.rampSamplesRemaining != a.rampSamplesRemaining) {
            fail(where + " rampSamplesRemaining expected="
                 + std::to_string(e.rampSamplesRemaining)
                 + " actual=" + std::to_string(a.rampSamplesRemaining));
            tupleOk = false;
        }
        if (e.transitionActive != a.transitionActive) {
            fail(where + " transitionActive expected=" + std::to_string(e.transitionActive)
                 + " actual=" + std::to_string(a.transitionActive));
            tupleOk = false;
        }
        if (expected.position != actual.position) {
            fail(where + " getPosition expected=" + fixed(expected.position, 9)
                 + " actual=" + fixed(actual.position, 9));
            tupleOk = false;
        }
        if (expected.playing != actual.playing) {
            if (options.allowCompletionPhaseOnFirstBlock && i == 0 && expected.playing
                && !actual.playing) {
                completionPhaseDiff = true;
            } else {
                fail(where + " isPlaying expected=" + std::to_string(expected.playing)
                     + " actual=" + std::to_string(actual.playing));
                tupleOk = false;
            }
        }
        if (tupleOk)
            ++tupleEqual;

        for (int ch = 0; ch < 2; ++ch) {
            for (int s = 0; s < kEquivalenceBlock; ++s) {
                const float ev = expected.channel[ch][static_cast<size_t>(s)];
                const float av = actual.channel[ch][static_cast<size_t>(s)];
                if (ev == av)
                    continue;
                ++pcmDiffSamples;
                maxPcmDiff = std::max(maxPcmDiff, std::abs(static_cast<double>(ev - av)));
                if (pcmDiffSamples <= 8)
                    fail(where + " pcm ch=" + std::to_string(ch) + " s=" + std::to_string(s)
                         + " expected=" + fixed(ev, 9) + " actual=" + fixed(av, 9));
            }
        }
        bool blockPcmEqual = true;
        for (int ch = 0; ch < 2 && blockPcmEqual; ++ch)
            blockPcmEqual = expected.channel[ch] == actual.channel[ch];
        if (blockPcmEqual)
            ++pcmEqual;
    }

    if (pcmDiffSamples > 0)
        fail(group + " entry=" + entryName(entry) + " PCM 不相等样本数="
             + std::to_string(pcmDiffSamples) + " 最大绝对差值=" + fixed(maxPcmDiff, 9));

    if (options.allowCompletionPhaseOnFirstBlock && !completionPhaseDiff)
        fail(group + " entry=" + entryName(entry)
             + " 预期中间块存在 completionPhase/isPlaying 差异（Paused vs Playing），实际未出现");

    printCase("case=" + group + " entry=" + entryName(entry)
              + " oldOffset=" + std::to_string(offset)
              + " blocks=" + std::to_string(kEquivalenceBlocks)
              + " tupleEq=" + std::to_string(tupleEqual) + "/" + std::to_string(kEquivalenceBlocks)
              + " pcmEq=" + std::to_string(pcmEqual) + "/" + std::to_string(kEquivalenceBlocks)
              + " pcmDiffSamples=" + std::to_string(pcmDiffSamples)
              + " maxPcmDiff=" + fixed(maxPcmDiff, 9)
              + (completionPhaseDiff ? " firstBlockCompletionPhaseDiff=Paused->Playing" : ""));

    printCase("case=" + group + " entry=" + entryName(entry) + " new.b0 " + tupleText(reference[0]));
    printCase("case=" + group + " entry=" + entryName(entry) + " old.b"
              + std::to_string(offset) + " " + tupleText(candidate[static_cast<size_t>(offset)]));
    printCase("case=" + group + " entry=" + entryName(entry) + " new.b5 "
              + tupleText(reference[static_cast<size_t>(kEquivalenceBlocks - 1)]));
    printCase("case=" + group + " entry=" + entryName(entry) + " old.b"
              + std::to_string(offset + kEquivalenceBlocks - 1) + " "
              + tupleText(candidate[static_cast<size_t>(offset + kEquivalenceBlocks - 1)]));

    // 非静音装置证据：参与比对的 PCM 至少有一个块幅度可辨（不是全零轨迹上的伪相等）。
    double peak = 0.0;
    for (const auto& block : reference)
        for (int ch = 0; ch < 2; ++ch)
            for (const float value : block.channel[ch])
                peak = std::max(peak, std::abs(static_cast<double>(value)));
    expect(peak > 1.0e-3, group + " entry=" + entryName(entry)
                              + " 参照轨迹 PCM 全零，比对不成立 peak=" + fixed(peak, 9));
}

// 原子化等价：旧两次调用在同一消息线程上连续执行（中间没有音频块）。
// 这正是复合命令要复现的可见行为：四类入口逐块字段与逐样本 PCM 完全一致。
void compareAtomicOldPath(Entry entry)
{
    const std::string group = "equivalence-atomic";
    const EntryTrajectory reference("atomic.reference", entry, /*oldPath=*/ false,
                                    /*interleavedBlock=*/ false);
    const EntryTrajectory oldPath("atomic.old", entry, /*oldPath=*/ true,
                                  /*interleavedBlock=*/ false);
    compareTrajectories(group, entry, /*offset=*/ 0, reference.blocks(), oldPath.blocks(),
                        CompareOptions{});
}

// 旧路径中间块：两次调用之间插入一个音频块（计划 4.3 里随原子化消失的中间块）。
// 中间 Seek 块入轨迹后实测钉住的对齐：空闲入口的 Seek 只是落点（块内无动作），旧路径的
// Play 落在第 1 块，故旧路径比新路径晚一块；其余三类入口的 Seek 块就是同一次转移，
// 块对齐。淡出中入口的中间 Seek 以 Q = isPlaying() = false（Paused）续退，复合命令以
// Q = Playing 续退：这是中间块唯一留下的差异（首块终态与播放态），其余字段与 PCM 一致。
void compareInterleavedOldPath(Entry entry)
{
    const std::string group = "equivalence-interleaved";
    const EntryTrajectory reference("interleaved.reference", entry, /*oldPath=*/ false,
                                    /*interleavedBlock=*/ false);
    const EntryTrajectory oldPath("interleaved.old", entry, /*oldPath=*/ true,
                                  /*interleavedBlock=*/ true);

    // 旧路径第 0 块就是 Seek 消费块（中间块入轨迹）：空闲入口它只是落点（块内无动作），
    // 其余三类入口它就是同一次转移（块尾冻结游标已到起点、目标增益 0）。这就是对齐
    // 偏移 1 / 0 的实测来源。
    const auto& first = oldPath.blocks()[0];
    const int64_t startSample = secondsToSamples(kEntryStartSeconds, kSampleRate);
    if (entry == Entry::Idle) {
        expect(first.diagnostics.phase == Phase::Paused
                   && !first.diagnostics.transitionActive
                   && first.diagnostics.audioReadCursor == startSample
                   && first.diagnostics.transportCursor == startSample
                   && first.position == kEntryStartSeconds && !first.playing,
               group + " 空闲入口旧路径 b0 必须是 Seek 落点（无动作），故旧路径晚一块");
    } else {
        expect(first.diagnostics.transportCursor == startSample
                   && first.diagnostics.targetOutputGain == 0.0f
                   && first.diagnostics.transitionActive,
               group + " " + entryName(entry)
                   + " 旧路径 b0 必须已是同一次转移（冻结游标到起点、目标增益 0），故块对齐");
    }

    const int offset = entry == Entry::Idle ? 1 : 0;
    CompareOptions options;
    options.allowCompletionPhaseOnFirstBlock = entry == Entry::FadingOut;
    compareTrajectories(group, entry, offset, reference.blocks(), oldPath.blocks(), options);
}

} // namespace

int main()
{
    caseIdle();
    caseRunning();
    caseFadingIn();
    caseFadingOut();
    caseNoDevice();
    caseSingleCommand();
    casePlayFromLastStartAfterStop();
    casePauseAtLastStart();

    const Entry entries[] = { Entry::Idle, Entry::FadingOut, Entry::FadingIn,
                              Entry::SteadyPlaying };
    for (const auto entry : entries)
        compareAtomicOldPath(entry);
    for (const auto entry : entries)
        compareInterleavedOldPath(entry);

    if (gFailures != 0) {
        std::cerr << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "OK\n";
    return 0;
}
