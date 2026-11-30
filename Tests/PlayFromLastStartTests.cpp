// Tests/PlayFromLastStartTests.cpp
//
// docs/播放头走带精简计划.md 波次 3 ④：复合起播命令「从上次起点播放」。
//
// 「从上次起点播放」收敛为一条完整命令：受理时一次提交公开播放位置、播放意图与诊断。
// 原实现（setPosition + play 两次调用）之间的中间块随原子化消失；GUI 与 API 走同一
// 产品命令（OpenTuneAudioProcessor::playFromLastStart）。
//
// 夹具只观察命令与状态，不需要内容 PCM：全部断言来自 getTransportStateDiagnostics /
// getPlayHeadState / getPlayStartPosition / getPosition / isPlaying。
//
// 覆盖：运行中、空闲、淡变中、无设备四类入口，以及单命令证据（两次受理之间没有
// 独立的 Seek 命令、每次受理只发布一次状态）。

#include "../Source/PluginProcessor.h"
#include "../Source/StandaloneArrangement.h"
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
using OpenTune::TimeCoordinate::secondsToSamples;
using Phase = OpenTuneAudioProcessor::RuntimePhase;
using Diagnostics = OpenTuneAudioProcessor::TransportStateDiagnostics;

constexpr double kSampleRate = 48000.0;
constexpr int kSmallBlock = 512;
// 0.2 s 淡变 = 9600 样本；5 块 × 2048 = 10240 样本，5 块内到达稳态。
constexpr int kSteadyBlock = 2048;
constexpr double kRampSeconds = 0.2;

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
// 运行中入口：稳态播放时一次受理即回显起点；Play 在稳态无事可做，块照常推进。
// ---------------------------------------------------------------------------
void caseRunning()
{
    const std::string group = "running";
    Fixture fixture(kSteadyBlock);
    auto& processor = fixture.processor();

    processor.setPosition(1.0);
    fixture.runBlock();   // Seek 落地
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
    expect(processor.getPlayStartPosition() == 1.0, group + " play 未把起点置为 1.0");

    processor.playFromLastStart();

    const double echo = processor.getPosition();
    const bool playing = processor.isPlaying();
    printCase("case=running echo pos=" + fixed(echo, 6) + " iso=" + (playing ? "1" : "0")
              + " psp=" + fixed(processor.getPlayStartPosition(), 6));
    expect(echo == 1.0, group + " 受理即回显起点 expected=1.0 actual=" + fixed(echo, 9));
    expect(playing, group + " 受理即公开播放意图 true");

    fixture.runBlock();
    const auto after = fixture.diag();
    printCase("case=running after ph=" + std::string(phaseName(after.phase))
              + " act=" + (after.transitionActive ? "1" : "0")
              + " arc=" + std::to_string(after.audioReadCursor)
              + " tc=" + std::to_string(after.transportCursor)
              + " tg=" + fixed(after.targetOutputGain, 9));
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expect(!after.transitionActive, group + " 稳态 Play 不应开启新转移");
    expectInt(group, "arc", steady.audioReadCursor + kSteadyBlock, after.audioReadCursor);
    expectInt(group, "tc", after.audioReadCursor, after.transportCursor);
    expectFloat(group, "tg", 1.0f, after.targetOutputGain);
}

// ---------------------------------------------------------------------------
// 淡变中入口：淡出中受理，按同向续退把冻结游标改回起点，落点相位为 Playing。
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
    // 两次受理之间不跑块：块首只看到最后一条 Play，读前沿只能从起点样本推进一个块长。
    // 若中间存在一条独立 Seek 命令并先被消费，块后会落在别处。
    expectPhase(group, "ph", Phase::Playing, after.phase);
    expectInt(group, "arc", secondsToSamples(2.5, kSampleRate) + kSmallBlock,
              after.audioReadCursor);
    expectInt(group, "tc", after.audioReadCursor, after.transportCursor);
}

} // namespace

int main()
{
    caseIdle();
    caseRunning();
    caseFadingOut();
    caseNoDevice();
    caseSingleCommand();

    if (gFailures != 0) {
        std::cerr << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "OK\n";
    return 0;
}
