// Tests/PlayFromLastStartTests.cpp
//
// docs/播放头走带精简计划.md 波次 3 ④：复合起播命令「从上次起点播放」。
//
// 「从上次起点播放」收敛为一条完整命令（TransportCommand::PlayFromLastStart）：受理时一次
// 提交公开播放位置、播放意图与诊断。旧产品路径（编辑器/ControlEditorBridge）在同一处理器上
// 先 setPosition(起点)、再在未播放时 play()，运行中与淡入中只落点不重定位。复合命令在四种
// 入口各自走既有四个转移动作：淡出中续退、淡入中/稳态播放转淡出、空闲起播。
//
// 覆盖：空闲、运行中（重定位）、淡入中（重定位）、淡出中、无设备、单命令证据、
// Stop 后起播、pauseAtLastStart 落点、亚样本定位与换采样率。
//
// 确定性契约：命令受理前与每块状态读取前推进一次呈现代际（presentationEpoch），使投影锚失效、
// getPosition 落到规范秒（块尾），墙钟噪声不进入断言。
//
// 本文件只断言产品语义（转移动作与公开状态），不钉死逐块基线。

#include "../Source/Audio/NotePitchAudition.h"
#include "../Source/PluginProcessor.h"
#include "../Source/StandaloneArrangement.h"
#include "../Source/Inference/RenderCache.h"
#include "../Source/Utils/PlayHeadState.h"
#include "../Source/Utils/TimeCoordinate.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>

namespace {

using OpenTune::OpenTuneAudioProcessor;
using OpenTune::StandaloneArrangement;
using OpenTune::TimeCoordinate::samplesToSeconds;
using OpenTune::TimeCoordinate::secondsToSamples;
using Phase = OpenTuneAudioProcessor::RuntimePhase;
using Diagnostics = OpenTuneAudioProcessor::TransportStateDiagnostics;

constexpr double kSampleRate = 48000.0;
constexpr int kSmallBlock = 512;
// 0.2 s 淡变 = 9600 样本；5 块 × 2048 = 10240 样本，5 块内到达稳态。
constexpr int kSteadyBlock = 2048;
constexpr double kRampSeconds = 0.2;

// 四类入口的统一起点：1.0 s。
constexpr double kEntryStartSeconds = 1.0;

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

void expectDouble(const std::string& group, const char* field, double expected, double actual)
{
    constexpr double epsilon = 1e-12;
    if (!(std::abs(expected - actual) <= epsilon))
        fail(group + " " + field + ": expected " + fixed(expected, 15)
             + " actual " + fixed(actual, 15));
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

class Fixture
{
public:
    explicit Fixture(int blockSize, bool prepare = true)
        : blockSize_(blockSize)
    {
        if (prepare) {
            processor_.prepareToPlay(kSampleRate, blockSize_);
            processor_.getStandaloneArrangement()->setVisibleTrackCount(1);
        }
        output_.setSize(juce::jmax(2, processor_.getTotalNumOutputChannels()), blockSize_);
    }

    OpenTuneAudioProcessor& processor() noexcept { return processor_; }
    Diagnostics diag() const { return processor_.getTransportStateDiagnostics(); }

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
    juce::ScopedJuceInitialiser_GUI juceInitialiser_;
    OpenTuneAudioProcessor processor_;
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
    fixture.runBlock();   // Seek 落地：暂停态直接落在 2.5 秒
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
              + " tc=" + std::to_string(after.transportSeconds)
              + " g=" + fixed(after.currentOutputGain, 9)
              + " tg=" + fixed(after.targetOutputGain, 9)
              + " ramp=" + std::to_string(after.rampSamplesRemaining));

    expectPhase(group, "ph", Phase::Playing, after.phase);
    // 块首从起点秒建立呈现锚和读取地址，本块各自推进一个块长。
    expectInt(group, "arc", secondsToSamples(2.5, kSampleRate) + kSmallBlock,
              after.audioReadCursor);
    expectDouble(group, "tc", 2.5 + samplesToSeconds(kSmallBlock, kSampleRate), after.transportSeconds);
    expectFloat(group, "g", envelope.first, after.currentOutputGain);
    expectFloat(group, "tg", 1.0f, after.targetOutputGain);
    expectInt(group, "ramp", ramp - kSmallBlock, after.rampSamplesRemaining);
}

// ---------------------------------------------------------------------------
// 运行中入口：稳态播放时受理必须重定位到起点 —— 从当前增益转淡出，落点秒为起点、完成态为 Playing。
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
              + " tc=" + std::to_string(after.transportSeconds)
              + " tcc=" + std::to_string(after.transitionCompletionSeconds)
              + " tcp=" + phaseName(after.transitionCompletionPhase)
              + " tg=" + fixed(after.targetOutputGain, 9)
              + " ramp=" + std::to_string(after.rampSamplesRemaining));
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expect(after.transitionActive, group + " 运行中受理必须开启转移");
    expectFloat(group, "tg", 0.0f, after.targetOutputGain);
    expectInt(group, "ramp", ramp - kSteadyBlock, after.rampSamplesRemaining);
    expectDouble(group, "tc", kEntryStartSeconds, after.transportSeconds);
    expectDouble(group, "tcc", kEntryStartSeconds, after.transitionCompletionSeconds);
    expectPhase(group, "tcp", Phase::Playing, after.transitionCompletionPhase);
    expectInt(group, "arc", steady.audioReadCursor + kSteadyBlock, after.audioReadCursor);
}

// ---------------------------------------------------------------------------
// 淡入中入口：从当前增益转淡出，落点秒为起点、完成态为 Playing；本块继续推进一个块长。
// ---------------------------------------------------------------------------
void caseFadingIn()
{
    const std::string group = "fading-in";
    Fixture fixture(kSteadyBlock);
    auto& processor = fixture.processor();
    const int ramp = rampTotal();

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
              + " tc=" + std::to_string(after.transportSeconds)
              + " tcc=" + std::to_string(after.transitionCompletionSeconds)
              + " tcp=" + phaseName(after.transitionCompletionPhase)
              + " tg=" + fixed(after.targetOutputGain, 9)
              + " ramp=" + std::to_string(after.rampSamplesRemaining));
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expect(after.transitionActive, group + " 淡入中受理必须开启转移");
    expectFloat(group, "tg", 0.0f, after.targetOutputGain);
    expectInt(group, "ramp", ramp - kSteadyBlock, after.rampSamplesRemaining);
    expectDouble(group, "tc", kEntryStartSeconds, after.transportSeconds);
    expectDouble(group, "tcc", kEntryStartSeconds, after.transitionCompletionSeconds);
    expectPhase(group, "tcp", Phase::Playing, after.transitionCompletionPhase);
    expectInt(group, "arc", fadingIn.audioReadCursor + kSteadyBlock, after.audioReadCursor);
}

// ---------------------------------------------------------------------------
// 淡出中入口：按同向续退把冻结秒改回起点，落点相位为 Playing。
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
    printCase("case=fading-out after ph=" + std::string(phaseName(after.phase))
              + " tcp=" + std::string(phaseName(after.transitionCompletionPhase))
              + " act=" + (after.transitionActive ? "1" : "0")
              + " tc=" + std::to_string(after.transportSeconds)
              + " tcc=" + std::to_string(after.transitionCompletionSeconds)
              + " tg=" + fixed(after.targetOutputGain, 9)
              + " ramp=" + std::to_string(after.rampSamplesRemaining));

    expectPhase(group, "ph", Phase::Playing, after.phase);
    expect(after.transitionActive, group + " 续退后应保持淡出转移");
    expectFloat(group, "tg", 0.0f, after.targetOutputGain);
    expectDouble(group, "tc", 1.5, after.transportSeconds);
    expectDouble(group, "tcc", 1.5, after.transitionCompletionSeconds);
    expectPhase(group, "tcp", Phase::Playing, after.transitionCompletionPhase);
    expectInt(group, "ramp", fadingOut.rampSamplesRemaining - kSmallBlock,
              after.rampSamplesRemaining);
}

// ---------------------------------------------------------------------------
// 亚样本定位：两个命令可共用样本读取地址，但暂停呈现与换设备采样率仍以命令秒为准。
// ---------------------------------------------------------------------------
void caseSubsampleCanonicalSeconds()
{
    const std::string group = "subsample-canonical";
    constexpr double commandSeconds = 1.000001234567;
    constexpr double rate44100 = 44100.0;
    Fixture fixture(kSmallBlock);
    auto& processor = fixture.processor();

    processor.releaseResources();
    processor.prepareToPlay(rate44100, kSmallBlock);
    processor.setPosition(commandSeconds);
    fixture.runBlock();

    auto state = fixture.diag();
    expectDouble(group, "44100.command", commandSeconds,
                 processor.getPlayHeadState().getCanonicalPositionSeconds());
    expectDouble(group, "44100.transport", commandSeconds, state.transportSeconds);
    expectInt(group, "44100.read", secondsToSamples(commandSeconds, rate44100),
              state.audioReadCursor);

    // 同一个 44.1 kHz 读取地址；到 48 kHz 后，第二条命令落到不同的样本地址。
    constexpr double secondCommandSeconds = 1.000021999999;
    processor.setPosition(secondCommandSeconds);
    fixture.runBlock();
    state = fixture.diag();
    expectDouble(group, "44100.second-command", secondCommandSeconds, state.transportSeconds);
    expectInt(group, "44100.same-read", secondsToSamples(commandSeconds, rate44100),
              state.audioReadCursor);

    processor.releaseResources();
    processor.prepareToPlay(kSampleRate, kSmallBlock);
    state = fixture.diag();
    expectDouble(group, "48000.transport", secondCommandSeconds, state.transportSeconds);
    expectInt(group, "48000.read", secondsToSamples(secondCommandSeconds, kSampleRate),
              state.audioReadCursor);
    fixture.runBlock();
    expectDouble(group, "48000.first-block", secondCommandSeconds, fixture.diag().transportSeconds);
    expectDouble(group, "48000.first-block-mirror", secondCommandSeconds,
                 processor.getPlayHeadState().getCanonicalPositionSeconds());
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
              + " tc=" + std::to_string(after.transportSeconds));
    // 两次受理之间不跑块：块首只看到最后一条复合命令，读前沿只能从起点样本推进一个块长。
    // 若复合命令被降级为两次提交，中间块会先消费独立的 Seek 并落在别处。
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expectInt(group, "arc", secondsToSamples(2.5, kSampleRate) + kSmallBlock,
              after.audioReadCursor);
    expectDouble(group, "tc", 2.5 + samplesToSeconds(kSmallBlock, kSampleRate), after.transportSeconds);
}

// ---------------------------------------------------------------------------
// Stop 后从上次起点播放：Stop 只提交落点 0（不改写起点）；停止态受理复合命令
// 一次公开起点与播放意图，块首以起点秒对齐读取地址后开始淡入。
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
              + " tc=" + std::to_string(stopped.transportSeconds)
              + " g=" + fixed(stopped.currentOutputGain, 9)
              + " psp=" + fixed(processor.getPlayStartPosition(), 6));
    expectPhase(group, "stopped.ph", Phase::Stopped, stopped.phase);
    expectInt(group, "stopped.arc", 0, stopped.audioReadCursor);
    expectDouble(group, "stopped.tc", 0.0, stopped.transportSeconds);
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
    // 空闲起播：块首以起点秒对齐读取地址，本块各自推进一个块长。
    printCase("case=stop-then-play after ph=" + std::string(phaseName(after.phase))
              + " arc=" + std::to_string(after.audioReadCursor)
              + " tc=" + std::to_string(after.transportSeconds)
              + " start=" + std::to_string(startSample)
              + " g=" + fixed(after.currentOutputGain, 9)
              + " tg=" + fixed(after.targetOutputGain, 9));
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expectInt(group, "arc", startSample + kSteadyBlock, after.audioReadCursor);
    expectDouble(group, "tc", kEntryStartSeconds + samplesToSeconds(kSteadyBlock, kSampleRate),
                 after.transportSeconds);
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
              + " tc=" + std::to_string(landed.transportSeconds)
              + " g=" + fixed(landed.currentOutputGain, 9)
              + " tg=" + fixed(landed.targetOutputGain, 9)
              + " ramp=" + std::to_string(landed.rampSamplesRemaining));
    expectPhase(group, "ph", Phase::Paused, landed.phase);
    expectInt(group, "arc", landing, landed.audioReadCursor);
    expectDouble(group, "tc", 3.0, landed.transportSeconds);
    expectFloat(group, "g", 0.0f, landed.currentOutputGain);
    expectFloat(group, "tg", 0.0f, landed.targetOutputGain);
    expectInt(group, "ramp", 0, landed.rampSamplesRemaining);
    expect(!landed.transitionActive, group + " 落点后 transition 未结束");
    expect(landing == secondsToSamples(3.0, kSampleRate),
           group + " 落点应为 3.0 actual=" + std::to_string(landing));
}
} // namespace

namespace OpenTune {

struct PluginProcessorARALifecycleTestAccess
{
    static NotePitchAudition* localAudition(OpenTuneAudioProcessor& processor) noexcept
    {
        return processor.localNotePitchAudition_.get();
    }

    static double preparedPlaybackSampleRate(const OpenTuneAudioProcessor& processor) noexcept
    {
        return processor.preparedPlaybackSampleRate_;
    }
};

struct AuditionRealtimeTestAccess
{
    static bool stageLocal(NotePitchAudition& audition, ContentKey key, float sampleValue, double sampleRate)
    {
        PlaybackReadSource source;
        source.contentKey = key;
        if (audition.requestLocal(source, 0.0, 1.0, 440.0f, sampleRate) == 0)
            return false;
        NotePitchAudition::Request work;
        {
            std::lock_guard lock(audition.controlMutex_);
            audition.hasPending_ = false;
            audition.stopRequested_.store(false, std::memory_order_release);
            work.source = source;
            work.generation = audition.routeGeneration_;
            work.serial = audition.serial_;
        }
        audition.publish(work, {std::vector<float>(4096, sampleValue), sampleRate});
        return work.generation != 0
            && NotePitchAudition::unpackGen(audition.ready_.load(std::memory_order_acquire)) == work.generation;
    }

    static int voiceCount(const NotePitchAudition& audition)
    {
        int count = 0;
        for (const auto& voice : audition.voices_)
            if (voice.active())
                ++count;
        return count;
    }
};

} // namespace OpenTune

namespace {

juce::AudioBuffer<float> makeConstantBuffer(int numSamples, float value)
{
    juce::AudioBuffer<float> buf(2, numSamples);
    for (int ch = 0; ch < 2; ++ch)
        juce::FloatVectorOperations::fill(buf.getWritePointer(ch), value, numSamples);
    return buf;
}

void caseStandaloneLocalAuditionFirstBlockAndRelease()
{
    const std::string group = "standalone_local_audition";
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(kSampleRate, kSteadyBlock);
    processor.getStandaloneArrangement()->setVisibleTrackCount(2);

    auto* localAudition = OpenTune::PluginProcessorARALifecycleTestAccess::localAudition(processor);
    expect(localAudition != nullptr, group + " missing localNotePitchAudition_");
    if (localAudition == nullptr)
        return;

    const int clipSamples = static_cast<int>(kSampleRate * 2.0);
    OpenTuneAudioProcessor::PreparedImport prepA;
    OpenTuneAudioProcessor::PreparedImport prepB;
    expect(OpenTuneAudioProcessor::prepareImport(makeConstantBuffer(clipSamples, 0.2f), kSampleRate, "ClipA", {}, prepA),
           group + " prepareImport ClipA failed");
    expect(OpenTuneAudioProcessor::prepareImport(makeConstantBuffer(clipSamples, 0.3f), kSampleRate, "ClipB", {}, prepB),
           group + " prepareImport ClipB failed");
    const auto clipA = processor.commitPreparedImportAsPlacement(std::move(prepA), {0, 0.0}, false);
    const auto clipB = processor.commitPreparedImportAsPlacement(std::move(prepB), {1, 0.0}, false);
    expect(clipA.isValid() && clipB.isValid(), group + " commitPreparedImportAsPlacement failed");
    if (!clipA.isValid() || !clipB.isValid())
        return;
    processor.refreshStandalonePlaybackSnapshot();

    processor.setPosition(0.0);
    processor.play();

    juce::AudioBuffer<float> audio(2, kSteadyBlock);
    juce::MidiBuffer midi;
    for (int i = 0; i < 6; ++i) {
        audio.clear();
        processor.processBlock(audio, midi);
    }

    const float drySum = audio.getSample(0, kSteadyBlock - 1);
    expect(std::abs(drySum - 0.5f) < 1e-4f,
           group + " dry_two_track_sum expected=0.5 actual=" + fixed(drySum, 6));

    expect(OpenTune::AuditionRealtimeTestAccess::stageLocal(*localAudition, clipA.contentKey, 0.4f, kSampleRate),
           group + " stageLocal failed");

    // Offline block must not claim or mix audition and must keep both dry tracks.
    processor.setNonRealtime(true);
    audio.clear();
    processor.processBlock(audio, midi);
    expect(std::abs(audio.getSample(0, 0) - 0.5f) < 1e-4f
               && OpenTune::AuditionRealtimeTestAccess::voiceCount(*localAudition) == 0,
           group + " offline_block_keeps_dry_and_skips_audition actual=" + fixed(audio.getSample(0, 0), 6));

    // First realtime block suppresses target ClipA (0.2), preserves non-target ClipB (0.3), and mixes audition (0.4).
    processor.setNonRealtime(false);
    audio.clear();
    processor.processBlock(audio, midi);
    expect(std::abs(audio.getSample(0, 0) - 0.7f) < 1e-4f
               && std::abs(audio.getSample(0, kSteadyBlock - 1) - 0.7f) < 1e-4f,
           group + " first_realtime_block expected=0.7 actual=" + fixed(audio.getSample(0, 0), 6)
               + "/" + fixed(audio.getSample(0, kSteadyBlock - 1), 6));

    // Same-rate releaseResources + prepareToPlay must hard-revoke with zero tail on the first realtime block.
    processor.releaseResources();
    expect(localAudition->suppressionView().phase == 0,
           group + " releaseResources did not revoke local audition");
    processor.prepareToPlay(kSampleRate, kSteadyBlock);
    audio.clear();
    processor.processBlock(audio, midi);
    expect(audio.getMagnitude(0, 0, kSteadyBlock) == 0.0f
               && OpenTune::AuditionRealtimeTestAccess::voiceCount(*localAudition) == 0,
           group + " same_rate_reprepare_has_no_audition_tail");

    processor.setPosition(0.0);
    processor.play();
    for (int i = 0; i < 6; ++i) {
        audio.clear();
        processor.processBlock(audio, midi);
    }
    expect(std::abs(audio.getSample(0, kSteadyBlock - 1) - 0.5f) < 1e-4f,
           group + " same_rate_reprepare_restores_both_dry_tracks actual="
               + fixed(audio.getSample(0, kSteadyBlock - 1), 6));

    processor.releaseResources();
}

void caseStandaloneRateFailureKeepsPreparedRateAndArrangement()
{
    const std::string group = "standalone_rate_failure";
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(kSampleRate, kSteadyBlock);
    auto* arrangement = processor.getStandaloneArrangement();
    expect(arrangement != nullptr, group + " missing standalone arrangement");
    if (arrangement == nullptr)
        return;
    arrangement->setVisibleTrackCount(1);

    OpenTuneAudioProcessor::PreparedImport prep;
    const int clipSamples = static_cast<int>(kSampleRate);
    expect(OpenTuneAudioProcessor::prepareImport(makeConstantBuffer(clipSamples, 0.25f),
                                                 kSampleRate, "RateFailure", {}, prep),
           group + " prepareImport failed");
    const auto committed = processor.commitPreparedImportAsPlacement(
        std::move(prep), {0, 0.0}, false);
    expect(committed.isValid(), group + " commitPreparedImportAsPlacement failed");
    if (!committed.isValid())
        return;

    auto* crs = processor.getContentRenderService();
    const auto contentSnapshot = processor.getContentSnapshot(committed.contentKey);
    auto cache = std::shared_ptr<OpenTune::RenderCache>{};
    if (crs != nullptr)
        cache = crs->getRenderCache(committed.contentKey);
    const bool fixtureReady = crs != nullptr && contentSnapshot != nullptr
        && contentSnapshot->audioBuffer != nullptr && cache != nullptr;
    expect(fixtureReady, group + " content render fixture missing");
    if (!fixtureReady)
        return;

    // 预置一个真实 canonical chunk，使后续目标率准备必须分配新的 prepared PCM。
    crs->pauseRenderWorker();
    const int64_t canonicalLength = contentSnapshot->audioBuffer->getNumSamples();
    const uint64_t contentRevision = contentSnapshot->contentRevision;
    cache->reconcileFullPlanAndRequest(
        {{0, canonicalLength}}, {{0, canonicalLength}}, contentRevision);
    const auto jobs = cache->getPendingJobs();
    bool completed = true;
    for (const auto& job : jobs)
    {
        if (!completed)
            break;
        completed = cache->claimPendingJob(job);
        if (!completed)
            break;
        auto transaction = cache->prepareChunkCompletion(
            job.startSample, job.endSampleExclusive, job.targetRevision,
            std::vector<float>(
                static_cast<size_t>(job.endSampleExclusive - job.startSample), 0.75f));
        const bool committedChunk = transaction.commit();
        const auto outcome = transaction.finish();
        completed = committedChunk
            && outcome == OpenTune::RenderCache::ChunkRenderResult::Published;
    }
    crs->resumeRenderWorker();
    expect(completed && cache->getChunkStats().idle > 0,
           group + " canonical chunk completion failed");
    if (!completed || cache->getChunkStats().idle <= 0)
        return;

    processor.refreshStandalonePlaybackSnapshot();
    uint64_t epochBeforeFailure = 0;
    {
        const auto snapshot = arrangement->loadPlaybackSnapshot();
        epochBeforeFailure = snapshot->epoch;
    }
    expect(OpenTune::PluginProcessorARALifecycleTestAccess::preparedPlaybackSampleRate(processor)
               == kSampleRate,
           group + " initial preparedPlaybackSampleRate_ expected=48000 actual="
               + fixed(OpenTune::PluginProcessorARALifecycleTestAccess::
                           preparedPlaybackSampleRate(processor), 3));

    // 同率未就绪重试：先发布空的目标率 prepared（prepareOutput=false），再用
    // 预算拒绝 prepareOutput=true 的新 source 替换，留下旧 prepared 为空且
    // preparedReady=false；同率 prepareToPlay 必须再次进入 CRS 重建。
    OpenTune::PlaybackReadSource readSource;
    const bool gotReadSource = crs->getPlaybackReadSource(committed.contentKey, readSource);
    expect(gotReadSource && readSource.nativeSource.buffer != nullptr,
           group + " getPlaybackReadSource failed");
    if (!gotReadSource || readSource.nativeSource.buffer == nullptr)
        return;

    cache->setCanonicalSource(contentSnapshot->audioBuffer,
                              readSource.firstCanonicalSample,
                              readSource.nativeSource, false);
    auto replacementBuffer = std::make_shared<juce::AudioBuffer<float>>(
        contentSnapshot->audioBuffer->getNumChannels(),
        contentSnapshot->audioBuffer->getNumSamples());
    replacementBuffer->clear();
    for (int channel = 0; channel < replacementBuffer->getNumChannels(); ++channel)
        replacementBuffer->copyFrom(channel, 0, *contentSnapshot->audioBuffer,
                                    channel, 0, replacementBuffer->getNumSamples());
    {
        const size_t limitBefore =
            OpenTune::RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire);
        struct SameRateLimitRestore {
            size_t previous;
            ~SameRateLimitRestore() {
                OpenTune::RenderCache::renderCachePcmLimitBytes().store(
                    previous, std::memory_order_release);
            }
        } sameRateRestore{limitBefore};
        OpenTune::RenderCache::renderCachePcmLimitBytes().store(
            OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire),
            std::memory_order_release);
        cache->setCanonicalSource(replacementBuffer, readSource.firstCanonicalSample,
                                  readSource.nativeSource, true);
        juce::AudioBuffer<float> unreadyOverlay(1, 4096);
        unreadyOverlay.clear();
        cache->overlayPreparedAudio(unreadyOverlay, 0, 4096, 0, kSampleRate, contentRevision);
        expect(unreadyOverlay.getSample(0, 0) == 0.0f,
               group + " failed source replace exposed stale prepared PCM actual="
                   + fixed(unreadyOverlay.getSample(0, 0), 6));
        OpenTune::RenderCache::renderCachePcmLimitBytes().store(
            limitBefore, std::memory_order_release);
    }

    processor.prepareToPlay(kSampleRate, kSteadyBlock);
    {
        juce::AudioBuffer<float> retriedOverlay(1, 4096);
        retriedOverlay.clear();
        cache->overlayPreparedAudio(retriedOverlay, 0, 4096, 0, kSampleRate, contentRevision);
        expect(retriedOverlay.getSample(0, 0) != 0.0f
                   && std::abs(retriedOverlay.getSample(0, 512) - 0.75f) < 1.0e-3f,
               group + " same-rate retry did not rebuild prepared PCM actual="
                   + fixed(retriedOverlay.getSample(0, 0), 6) + "/"
                   + fixed(retriedOverlay.getSample(0, 512), 6));
    }

    const size_t previousLimit =
        OpenTune::RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire);
    struct LimitRestore {
        size_t previous;
        ~LimitRestore() {
            OpenTune::RenderCache::renderCachePcmLimitBytes().store(
                previous, std::memory_order_release);
        }
    } restore{previousLimit};

    OpenTune::RenderCache::renderCachePcmLimitBytes().store(
        OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire),
        std::memory_order_release);
    processor.prepareToPlay(96000.0, kSteadyBlock);
    expect(OpenTune::PluginProcessorARALifecycleTestAccess::preparedPlaybackSampleRate(processor)
               == kSampleRate,
           group + " failed target-rate prepare changed preparedPlaybackSampleRate_ expected=48000 actual="
               + fixed(OpenTune::PluginProcessorARALifecycleTestAccess::
                           preparedPlaybackSampleRate(processor), 3));
    uint64_t epochAfterFailure = 0;
    {
        const auto snapshot = arrangement->loadPlaybackSnapshot();
        epochAfterFailure = snapshot->epoch;
    }
    expect(epochAfterFailure == epochBeforeFailure,
           group + " failed target-rate prepare published arrangement snapshot epoch="
               + std::to_string(epochAfterFailure) + " expected="
               + std::to_string(epochBeforeFailure));

    OpenTune::RenderCache::renderCachePcmLimitBytes().store(
        previousLimit, std::memory_order_release);
    processor.prepareToPlay(96000.0, kSteadyBlock);
    expect(OpenTune::PluginProcessorARALifecycleTestAccess::preparedPlaybackSampleRate(processor)
               == 96000.0,
           group + " successful retry did not update preparedPlaybackSampleRate_ actual="
               + fixed(OpenTune::PluginProcessorARALifecycleTestAccess::
                           preparedPlaybackSampleRate(processor), 3));
    uint64_t epochAfterRetry = 0;
    {
        const auto snapshot = arrangement->loadPlaybackSnapshot();
        epochAfterRetry = snapshot->epoch;
    }
    expect(epochAfterRetry > epochBeforeFailure,
           group + " successful retry did not publish a new arrangement snapshot");

    processor.prepareToPlay(kSampleRate, kSteadyBlock);
    expect(OpenTune::PluginProcessorARALifecycleTestAccess::preparedPlaybackSampleRate(processor)
               == kSampleRate,
           group + " restoring device rate did not restore preparedPlaybackSampleRate_");
}

} // namespace

int main()
{
    caseIdle();
    caseRunning();
    caseFadingIn();
    caseFadingOut();
    caseSubsampleCanonicalSeconds();
    caseNoDevice();
    caseSingleCommand();
    casePlayFromLastStartAfterStop();
    casePauseAtLastStart();
    caseStandaloneLocalAuditionFirstBlockAndRelease();
    caseStandaloneRateFailureKeepsPreparedRateAndArrangement();

    if (gFailures != 0) {
        std::cerr << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "OK\n";
    return 0;
}
