// Tests/TransportStateMachineTests.cpp
//
// 走带状态机基线夹具（docs/播放头走带精简计划.md 波次 0）。
// 基线：f21d4110，Recording 于 2026-11-30。
// 新增 seq9/seq10 录制于 05748dd3（同块后写覆盖语义）。
//
// 夹具由既有接缝组成，不引入任何新生产 API（唯一的生产改动是只读诊断访问器
// OpenTuneAudioProcessor::getTransportStateDiagnostics）：
//   - 内容接缝：StandaloneContentRepository::createClip / StandaloneClipContent::
//     applyImportedSource + applyAudioBuffer，经 ContentRenderService::publishPlaybackSource
//     与 StandaloneArrangement::insertPlacement 发布播放快照（与工程恢复同一路径）。
//   - 状态接缝：processBlock + getTransportStateDiagnostics + getPlayHeadState。
//
// 确定性契约（这是本文件的硬约束，不是可选优化）：
//   呈现读 getPresentedPositionSeconds() 在有效投影上是墙钟函数，命令受理冻结值 F
//   因此带墙钟噪声。夹具在**每条命令受理前**推进一次呈现代际（getPlayHeadState()，
//   公开原子），使投影锚失效、呈现读落到规范秒 timeInSeconds（上一块块尾，确定值）。
//   生产里该分支在每条命令受理后与设备边沿自然出现；这里钉死它，让冻结值 F 可复现。
//   播放态块的呈现读仍是墙钟函数：dump 以 `pos=live` 记录该分支，数值关系由断言覆盖，
//   墙钟噪声不进入基线。
//
// 逐块记录：相位、读前沿、冻结游标、落点游标、落点相位、当前/目标增益、剩余 ramp、
// transition 活动、getPosition、isPlaying、playStartPosition、timeInSeconds 镜像、
// 两声道逐样本 FNV-1a 64 哈希与前 8 个样本值。整个矩阵与序列场景拼成一份 dump，
// 每块另有独立哈希；dump 在同一份基线独立重放两次后必须逐字节相同。
//
// 覆盖：内容逐样本包络（48000/512）、20 格命令矩阵（5 命令 × 4 起始状态）、
// 48000/512 与 44100/1024 的 Play→Pause→Seek→Play→Stop→PauseAt 序列、
// Seek→Play→Seek→Seek、淡出中 Play（同向续退后起播）、同块多命令、
// 同块 Play→Seek 与 Seek→Play（后写覆盖）、Pause→Seek 竞态格、重新 prepare、
// 可变块长（淡变在块尾结束）。

#include "../Source/Content/StandaloneClipContent.h"
#include "../Source/Content/StandaloneContentRepository.h"
#include "../Source/PluginProcessor.h"
#include "../Source/Render/ContentRenderService.h"
#include "../Source/Render/PlaybackReadSource.h"
#include "../Source/StandaloneArrangement.h"
#include "../Source/Utils/PlayHeadState.h"
#include "../Source/Utils/TimeCoordinate.h"

#include <juce_gui_basics/juce_gui_basics.h>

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
using OpenTune::TimeCoordinate::samplesToSeconds;
using OpenTune::TimeCoordinate::secondsToSamples;
using Phase = OpenTuneAudioProcessor::RuntimePhase;
using Diagnostics = OpenTuneAudioProcessor::TransportStateDiagnostics;

// 内容：4.0 s 确定性双声道非恒定 PCM（44.1/48 kHz 均为整数样本）。
constexpr double kContentSeconds = 4.0;
constexpr double kTwoPi = 6.283185307179586476925286766559;
constexpr double kRampSeconds = 0.2;
constexpr double kSeekTargetSeconds = 1.25;
constexpr double kPauseAtTargetSeconds = 1.75;
constexpr int kCellBlock = 512;
constexpr double kCellRate = 48000.0;

int gFailures = 0;

std::string fixed(double value, int decimals)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(decimals) << value;
    return out.str();
}

std::string hex16(uint64_t value)
{
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << value;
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

std::string at(const std::string& scene, int block, const char* field)
{
    return scene + " b=" + std::to_string(block) + " " + field;
}

void expect(bool condition, const std::string& message)
{
    if (!condition)
        fail(message);
}

void expectInt(const std::string& scene, int block, const char* field,
               long long expected, long long actual)
{
    if (expected != actual)
        fail(at(scene, block, field) + ": expected " + std::to_string(expected)
             + " actual " + std::to_string(actual));
}

void expectFloat(const std::string& scene, int block, const char* field,
                 float expected, float actual)
{
    if (expected != actual)
        fail(at(scene, block, field) + ": expected " + fixed(expected, 9)
             + " actual " + fixed(actual, 9));
}

void expectPhase(const std::string& scene, int block, const char* field,
                 Phase expected, Phase actual)
{
    if (expected != actual)
        fail(at(scene, block, field) + ": expected " + phaseName(expected)
             + " actual " + phaseName(actual));
}

uint64_t fnv1a(const unsigned char* bytes, size_t size, uint64_t hash = 1469598103934665603ull)
{
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

uint64_t hashChannel(const juce::AudioBuffer<float>& buffer, int channel, int numSamples)
{
    uint64_t hash = 1469598103934665603ull;
    const float* data = buffer.getReadPointer(channel);
    for (int i = 0; i < numSamples; ++i) {
        uint32_t bits = 0;
        std::memcpy(&bits, data + i, sizeof(bits));
        hash = fnv1a(reinterpret_cast<const unsigned char*>(&bits), sizeof(bits), hash);
    }
    return hash;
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

enum class StartState { Idle, FadingOut, FadingIn, SteadyPlaying };
enum class Command { Play, Pause, Stop, Seek, PauseAtPosition };

const char* stateName(StartState state)
{
    switch (state)
    {
        case StartState::Idle: return "Idle";
        case StartState::FadingOut: return "FadingOut";
        case StartState::FadingIn: return "FadingIn";
        case StartState::SteadyPlaying: return "SteadyPlaying";
    }
    return "Unknown";
}

const char* commandName(Command command)
{
    switch (command)
    {
        case Command::Play: return "Play";
        case Command::Pause: return "Pause";
        case Command::Stop: return "Stop";
        case Command::Seek: return "Seek";
        case Command::PauseAtPosition: return "PauseAtPosition";
    }
    return "Unknown";
}

struct RunLog
{
    struct Scene
    {
        std::string name;
        size_t firstHash{0};
        int blockCount{0};
    };

    std::string dump;
    std::vector<uint64_t> hashes;
    std::vector<std::string> lines;
    std::vector<Scene> scenes;

    void beginScene(const std::string& name, double sampleRate, int blockSize)
    {
        scenes.push_back({ name, hashes.size(), 0 });
        dump += "== " + name + " sr=" + fixed(sampleRate, 1) + " blk="
            + std::to_string(blockSize) + "\n";
    }

    void appendBlock(const std::string& line, uint64_t hash)
    {
        scenes.back().blockCount++;
        lines.push_back(line);
        hashes.push_back(hash);
        dump += line;
        dump += '\n';
    }
};

class Fixture
{
public:
    Fixture(RunLog& log, const char* scene, double sampleRate, int preparedBlockSize)
        : log_(log), scene_(scene), sampleRate_(sampleRate), preparedBlockSize_(preparedBlockSize)
    {
        processor_.prepareToPlay(sampleRate_, preparedBlockSize_);
        processor_.getStandaloneArrangement()->setVisibleTrackCount(1);
        installTestClip();
        output_.setSize(juce::jmax(2, processor_.getTotalNumOutputChannels()), preparedBlockSize_);
        log_.beginScene(scene_, sampleRate_, preparedBlockSize_);
    }

    OpenTuneAudioProcessor& processor() noexcept { return processor_; }
    const std::string& scene() const noexcept { return scene_; }
    const juce::AudioBuffer<float>& lastBlock() const noexcept { return output_; }
    int64_t lastBlockStartSample() const noexcept { return lastBlockStartSample_; }
    int blockIndex() const noexcept { return blockIndex_; }

    Diagnostics diag() const { return processor_.getTransportStateDiagnostics(); }

    void setVerifySamplesPerBlock(bool enabled) noexcept { verifySamples_ = enabled; }

    // 逐样本校验的期望包络：块首消费命令之后的值，由驱动显式给出。
    void setExpectedEnvelope(float gain, int rampSamplesRemaining, float target) noexcept
    {
        envelopeGain_ = gain;
        envelopeRamp_ = rampSamplesRemaining;
        envelopeTarget_ = target;
    }

    // 命令受理前钉死呈现读：推进呈现代际使投影锚失效，getPosition 落到规范秒（块尾）。
    double beginCommand()
    {
        auto& state = const_cast<OpenTune::PlayHeadState&>(processor_.getPlayHeadState());
        state.presentationEpoch.fetch_add(1, std::memory_order_release);
        return processor_.getPosition();
    }

    void applyCommand(Command command)
    {
        switch (command)
        {
            case Command::Play: processor_.play(); break;
            case Command::Pause: processor_.pause(); break;
            case Command::Stop: processor_.stop(); break;
            case Command::Seek: processor_.setPosition(kSeekTargetSeconds); break;
            case Command::PauseAtPosition: processor_.pauseAtPosition(kPauseAtTargetSeconds); break;
        }
    }

    void runBlocks(int count)
    {
        for (int i = 0; i < count; ++i)
            runBlock(preparedBlockSize_);
    }

    void runVariableBlocks(std::initializer_list<int> blockSizes)
    {
        for (const int numSamples : blockSizes)
            runBlock(numSamples);
    }

    // 不跑块，只按既有块记录格式写一行（无设备场景：命令只提交公开状态）。
    void recordObservation()
    {
        output_.clear();
        recordBlock(0);
    }

private:
    void installTestClip()
    {
        auto* arrangement = processor_.getStandaloneArrangement();
        auto* repository = processor_.getStandaloneContentRepository();
        auto* renderService = processor_.getContentRenderService();

        const auto key = repository->createClip();
        auto* clip = repository->findClip(key);

        pcm_ = makeTestPcm(sampleRate_);
        OpenTune::SourceWindow window;
        window.sourceId = 1;
        window.sourceEndSeconds = kContentSeconds;
        OpenTune::NativePcmSource native;
        native.buffer = pcm_;
        native.sampleRate = sampleRate_;
        native.audioRevision = 1;
        clip->applyImportedSource(window, native, 0);
        clip->applyAudioBuffer(pcm_, sampleRate_);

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
        placement.name = "baseline";
        arrangement->insertPlacement(0, placement);
        processor_.refreshStandalonePlaybackSnapshot();

        expect(snapshot != nullptr && snapshot->timeGrid != nullptr
                   && snapshot->timeGrid->isIdentity(),
               scene_ + " 内容快照不是 identity TimeGrid，读取域与预期不符");
    }

    void runBlock(int numSamples)
    {
        expect(numSamples <= preparedBlockSize_,
               scene_ + " b=" + std::to_string(blockIndex_) + " 块长超过 prepare 块长");
        const auto before = processor_.getTransportStateDiagnostics();
        lastBlockStartSample_ = before.audioReadCursor;

        output_.setSize(juce::jmax(2, processor_.getTotalNumOutputChannels()), numSamples,
                        false, false, true);
        output_.clear();
        juce::MidiBuffer midi;
        processor_.processBlock(output_, midi);

        if (verifySamples_)
            verifySampleEnvelope(before.audioReadCursor, numSamples);
        recordBlock(numSamples);
        ++blockIndex_;
    }

    // 内容从 0 起播且从未 seek 时，每个样本都必须是「输入信号 × 当前增益包络」。
    void verifySampleEnvelope(int64_t arcBefore, int numSamples)
    {
        float gain = envelopeGain_;
        int remaining = envelopeRamp_;
        const float target = envelopeTarget_;
        const float firstGain = gain;
        float lastGain = gain;

        for (int n = 0; n < numSamples; ++n) {
            const int64_t hostSample = arcBefore + n;
            const int sourceIndex = static_cast<int>(hostSample);
            const float sourceL = sourceIndex < pcm_->getNumSamples()
                ? pcm_->getSample(0, sourceIndex) : 0.0f;
            const float sourceR = sourceIndex < pcm_->getNumSamples()
                ? pcm_->getSample(1, sourceIndex) : 0.0f;
            const float expectedL = sourceL * gain;
            const float expectedR = sourceR * gain;
            const float actualL = output_.getSample(0, n);
            const float actualR = output_.getSample(1, n);
            if (std::abs(expectedL - actualL) > 1.0e-7f || std::abs(expectedR - actualR) > 1.0e-7f) {
                fail(at(scene_, blockIndex_, "逐样本增益包络")
                     + " n=" + std::to_string(n) + " host=" + std::to_string(hostSample)
                     + " expectedL=" + fixed(expectedL, 9) + " actualL=" + fixed(actualL, 9)
                     + " expectedR=" + fixed(expectedR, 9) + " actualR=" + fixed(actualR, 9));
                return;
            }
            lastGain = gain;
            if (remaining > 0) {
                gain += (target - gain) / static_cast<float>(remaining);
                --remaining;
                if (remaining == 0)
                    gain = target;
            }
        }

        // 淡变方向单调：淡出块末样本包络严格小于块首，淡入严格大于。
        if (target == 0.0f && envelopeRamp_ > 0) {
            expect(lastGain < firstGain,
                   at(scene_, blockIndex_, "淡出包络单调") + " first=" + fixed(firstGain, 9)
                       + " last=" + fixed(lastGain, 9));
        } else if (target == 1.0f && envelopeRamp_ > 0) {
            expect(lastGain > firstGain,
                   at(scene_, blockIndex_, "淡入包络单调") + " first=" + fixed(firstGain, 9)
                       + " last=" + fixed(lastGain, 9));
        }

        const auto advanced = advanceEnvelope(envelopeGain_, envelopeRamp_, envelopeTarget_,
                                              numSamples);
        envelopeGain_ = advanced.first;
        envelopeRamp_ = advanced.second;
        const auto diagnostics = processor_.getTransportStateDiagnostics();
        expectFloat(scene_, blockIndex_, "envelope.g", envelopeGain_,
                    diagnostics.currentOutputGain);
        expectInt(scene_, blockIndex_, "envelope.ramp", envelopeRamp_,
                  diagnostics.rampSamplesRemaining);
    }

    void recordBlock(int numSamples)
    {
        const auto diagnostics = processor_.getTransportStateDiagnostics();
        const auto& state = processor_.getPlayHeadState();
        const auto projection = state.presentationProjection.load();
        const bool projectedRead = state.isPlaying.load(std::memory_order_acquire)
            && projection.valid && projection.epoch == state.presentationEpoch.load(std::memory_order_acquire);
        const double presented = processor_.getPosition();
        const double timeSeconds = state.timeInSeconds.load(std::memory_order_relaxed);
        const std::string where = scene_ + " b=" + std::to_string(blockIndex_);

        if (projectedRead) {
            expect(presented >= projection.anchorPosition - 1.0e-9
                       && presented <= projection.horizon + 1.0e-9,
                   where + " pos 越出投影区间 [" + fixed(projection.anchorPosition, 9) + ", "
                       + fixed(projection.horizon, 9) + "] actual=" + fixed(presented, 9));
        } else {
            expect(presented == timeSeconds,
                   where + " 投影无效时 getPosition 必须等于规范秒 expected="
                       + fixed(timeSeconds, 9) + " actual=" + fixed(presented, 9));
        }

        std::ostringstream line;
        line << '[' << scene_ << "] b=" << std::setw(3) << std::setfill('0') << blockIndex_
             << std::setfill(' ');
        line << " n=" << numSamples;
        line << " ph=" << phaseName(diagnostics.phase);
        line << " tcp=" << phaseName(diagnostics.transitionCompletionPhase);
        line << " act=" << (diagnostics.transitionActive ? 1 : 0);
        line << " arc=" << diagnostics.audioReadCursor;
        line << " tc=" << diagnostics.transportCursor;
        line << " tcc=" << diagnostics.transitionCompletionCursor;
        line << " g=" << fixed(diagnostics.currentOutputGain, 9);
        line << " tg=" << fixed(diagnostics.targetOutputGain, 9);
        line << " ramp=" << diagnostics.rampSamplesRemaining;
        line << " psp=" << secondsToSamples(processor_.getPlayStartPosition(), sampleRate_);
        line << " ts=" << secondsToSamples(timeSeconds, sampleRate_);
        line << " pos=" << (projectedRead ? std::string("live") : fixed(presented, 9));
        line << " iso=" << (processor_.isPlaying() ? 1 : 0);
        line << " hL=" << hex16(hashChannel(output_, 0, numSamples));
        line << " hR=" << hex16(hashChannel(output_, 1, numSamples));

        line << " L=";
        for (int i = 0; i < 8; ++i)
            line << (i == 0 ? "" : ",") << fixed(output_.getSample(0, i), 9);
        line << " R=";
        for (int i = 0; i < 8; ++i)
            line << (i == 0 ? "" : ",") << fixed(output_.getSample(1, i), 9);

        const std::string text = line.str();
        log_.appendBlock(text, fnv1a(reinterpret_cast<const unsigned char*>(text.data()),
                                     text.size()));
    }

    RunLog& log_;
    std::string scene_;
    double sampleRate_{0.0};
    int preparedBlockSize_{0};
    juce::ScopedJuceInitialiser_GUI juceInitialiser_;
    OpenTuneAudioProcessor processor_;
    std::shared_ptr<juce::AudioBuffer<float>> pcm_;
    juce::AudioBuffer<float> output_;
    int64_t lastBlockStartSample_{0};
    int blockIndex_{0};
    bool verifySamples_{false};
    float envelopeGain_{0.0f};
    int envelopeRamp_{0};
    float envelopeTarget_{0.0f};
};

// ---------------------------------------------------------------------------
// 内容接缝：确定性能源、非静音、双声道不同、0.5 s 识别脉冲。
// ---------------------------------------------------------------------------
void sceneContent(RunLog& log)
{
    Fixture fixture(log, "content-48000-512", kCellRate, kCellBlock);
    const std::string scene = fixture.scene();
    const int rampTotal = static_cast<int>(secondsToSamples(kRampSeconds, kCellRate));
    fixture.setVerifySamplesPerBlock(true);

    fixture.beginCommand();
    fixture.processor().play();
    fixture.setExpectedEnvelope(0.0f, rampTotal, 1.0f);
    fixture.runBlocks(47);   // 47 * 512 = 24064，覆盖 0.5 s 脉冲与淡入结束

    const int64_t pulseSample = static_cast<int64_t>(std::llround(kCellRate * 0.5));
    const int local = static_cast<int>(pulseSample - fixture.lastBlockStartSample());
    const auto& block = fixture.lastBlock();
    expectFloat(scene, fixture.blockIndex() - 1, "pulse.L", 0.95f, block.getSample(0, local));
    expectFloat(scene, fixture.blockIndex() - 1, "pulse.R", -0.70f, block.getSample(1, local));
    expectFloat(scene, fixture.blockIndex() - 1, "pulse.L+1", -0.80f, block.getSample(0, local + 1));
    expectFloat(scene, fixture.blockIndex() - 1, "pulse.R+1", 0.60f, block.getSample(1, local + 1));
    expect(std::abs(block.getSample(0, local) - block.getSample(1, local)) > 0.5f,
           scene + " 两声道内容相同，无法区分声道");

    const auto steady = fixture.diag();
    expectPhase(scene, fixture.blockIndex(), "ph", Phase::Playing, steady.phase);
    expect(!steady.transitionActive, scene + " 淡入未在 47 块内结束");
    expectFloat(scene, fixture.blockIndex(), "g", 1.0f, steady.currentOutputGain);
    expectInt(scene, fixture.blockIndex(), "ramp", 0, steady.rampSamplesRemaining);

    fixture.beginCommand();
    fixture.processor().stop();
    fixture.setExpectedEnvelope(1.0f, rampTotal, 0.0f);
    fixture.runBlocks(20);   // 9600 样本淡出在 19 块内完成并落点 0

    const auto landed = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "stop.arc", 0, landed.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "stop.tc", 0, landed.transportCursor);
    expectPhase(scene, fixture.blockIndex(), "stop.ph", Phase::Stopped, landed.phase);
    expectFloat(scene, fixture.blockIndex(), "stop.g", 0.0f, landed.currentOutputGain);
    expect(!fixture.processor().isPlaying(), scene + " Stop 完成后 isPlaying 仍为真");
}

// ---------------------------------------------------------------------------
// 20 格：四类起始状态 × 五条命令，每格独立 fixture，命令后只跑 1 块。
// ---------------------------------------------------------------------------
void runCell(RunLog& log, StartState state, Command command)
{
    const std::string scene = std::string("cell-") + stateName(state) + "-" + commandName(command);
    Fixture fixture(log, scene.c_str(), kCellRate, kCellBlock);

    // 搭建起始状态（命令前钉住呈现读，让 F 与随后的命令同一确定值）。
    switch (state)
    {
        case StartState::Idle:
            break;
        case StartState::FadingOut:
            fixture.beginCommand();
            fixture.processor().play();
            fixture.runBlocks(1);
            fixture.beginCommand();
            fixture.processor().pause();
            fixture.runBlocks(1);
            break;
        case StartState::FadingIn:
            fixture.beginCommand();
            fixture.processor().play();
            fixture.runBlocks(1);
            break;
        case StartState::SteadyPlaying:
            fixture.beginCommand();
            fixture.processor().play();
            fixture.runBlocks(19);   // 19 * 512 = 9728 > 9600：ramp 已结束
            break;
    }

    const int rampTotal = static_cast<int>(secondsToSamples(kRampSeconds, kCellRate));
    const int64_t seekLanding = secondsToSamples(kSeekTargetSeconds, kCellRate);
    const int64_t pauseAtLanding = secondsToSamples(kPauseAtTargetSeconds, kCellRate);
    const int64_t setupFreeze = secondsToSamples(samplesToSeconds(kCellBlock, kCellRate), kCellRate);

    const auto pre = fixture.diag();
    expectPhase(scene, 0, "pre.ph", state == StartState::Idle ? Phase::Stopped : Phase::Playing,
                pre.phase);
    switch (state)
    {
        case StartState::Idle:
            expectInt(scene, 0, "pre.arc", 0, pre.audioReadCursor);
            expectInt(scene, 0, "pre.tc", 0, pre.transportCursor);
            expect(!pre.transitionActive, scene + " Idle 起始状态不应有 transition");
            expectFloat(scene, 0, "pre.g", 0.0f, pre.currentOutputGain);
            break;
        case StartState::FadingOut:
            expect(pre.transitionActive && pre.targetOutputGain == 0.0f,
                   scene + " FadingOut 起始状态应为淡出");
            expectInt(scene, 0, "pre.arc", 2 * kCellBlock, pre.audioReadCursor);
            expectInt(scene, 0, "pre.tc", setupFreeze, pre.transportCursor);
            expectInt(scene, 0, "pre.tcc", setupFreeze, pre.transitionCompletionCursor);
            expectPhase(scene, 0, "pre.tcp", Phase::Paused, pre.transitionCompletionPhase);
            break;
        case StartState::FadingIn:
            expect(pre.transitionActive && pre.targetOutputGain == 1.0f,
                   scene + " FadingIn 起始状态应为淡入");
            expectInt(scene, 0, "pre.arc", kCellBlock, pre.audioReadCursor);
            expectInt(scene, 0, "pre.tc", kCellBlock, pre.transportCursor);
            expectInt(scene, 0, "pre.ramp", rampTotal - kCellBlock, pre.rampSamplesRemaining);
            break;
        case StartState::SteadyPlaying:
            expect(!pre.transitionActive && pre.phase == Phase::Playing,
                   scene + " SteadyPlaying 起始状态应已结束淡入");
            expectInt(scene, 0, "pre.arc", 19 * kCellBlock, pre.audioReadCursor);
            expectInt(scene, 0, "pre.tc", 19 * kCellBlock, pre.transportCursor);
            expectFloat(scene, 0, "pre.g", 1.0f, pre.currentOutputGain);
            break;
    }

    const double freezeSeconds = fixture.beginCommand();
    const int64_t freeze = secondsToSamples(freezeSeconds, kCellRate);

    // 期望值：默认按「块首消费命令 + 本块运行」推导，分支只改命令语义相关项。
    int64_t expectedArc = pre.audioReadCursor + kCellBlock;
    int64_t expectedTransport = freeze;
    int64_t expectedCompletion = pre.transitionCompletionCursor;
    Phase expectedPhase = pre.phase;
    Phase expectedCompletionPhase = pre.transitionCompletionPhase;
    bool expectedActive = pre.transitionActive;
    bool checkCompletion = false;
    int rampStart = pre.rampSamplesRemaining;
    float target = pre.targetOutputGain;

    const bool fadingOut = pre.transitionActive && pre.targetOutputGain == 0.0f;
    switch (command)
    {
        case Command::Play:
            if (fadingOut) {
                expectedCompletion = freeze;
                expectedCompletionPhase = Phase::Playing;
                checkCompletion = true;
            } else if (pre.phase == Phase::Playing) {
                expectedTransport = expectedArc;   // 淡入中/稳态：本块不额外动作
            } else {
                // 空闲起播：双游标对齐 F，随后本块推进并开始完整淡入
                expectedArc = freeze + kCellBlock;
                expectedTransport = expectedArc;
                expectedPhase = Phase::Playing;
                expectedActive = true;
                rampStart = rampTotal;
                target = 1.0f;
            }
            break;

        case Command::Pause:
            if (fadingOut) {
                expectedCompletion = freeze;
                expectedCompletionPhase = Phase::Paused;
                checkCompletion = true;
            } else if (pre.phase == Phase::Playing) {
                // 从当前增益转淡出（淡入中反向），完成到 F
                expectedCompletion = freeze;
                expectedCompletionPhase = Phase::Paused;
                expectedActive = true;
                rampStart = rampTotal;
                target = 0.0f;
                checkCompletion = true;
            } else {
                expectedArc = freeze;
                expectedTransport = freeze;
                expectedPhase = Phase::Paused;
                expectedActive = false;
                rampStart = 0;
                target = 0.0f;
            }
            break;

        case Command::Stop:
            if (fadingOut) {
                expectedCompletion = 0;
                expectedCompletionPhase = Phase::Stopped;
                checkCompletion = true;
            } else if (pre.phase == Phase::Playing) {
                expectedCompletion = 0;
                expectedCompletionPhase = Phase::Stopped;
                expectedActive = true;
                rampStart = rampTotal;
                target = 0.0f;
                checkCompletion = true;
            } else {
                expectedArc = 0;
                expectedTransport = 0;
                expectedPhase = Phase::Stopped;
                expectedActive = false;
                rampStart = 0;
                target = 0.0f;
            }
            break;

        case Command::Seek:
            // Seek 取 F = L = 目标秒：冻结游标就是目标，本块无需等待落点即生效。
            expectedTransport = seekLanding;
            if (fadingOut) {
                expectedCompletion = seekLanding;
                expectedCompletionPhase = Phase::Paused;   // Q = 受理时公开播放态（false）
                checkCompletion = true;
            } else if (pre.phase == Phase::Playing) {
                expectedCompletion = seekLanding;
                expectedCompletionPhase = Phase::Playing;  // Q = 受理时公开播放态（true）
                expectedActive = true;
                rampStart = rampTotal;
                target = 0.0f;
                checkCompletion = true;
            } else {
                expectedArc = seekLanding;
                expectedPhase = Phase::Paused;
                expectedActive = false;
                rampStart = 0;
                target = 0.0f;
            }
            break;

        case Command::PauseAtPosition:
            if (fadingOut) {
                expectedCompletion = pauseAtLanding;
                expectedCompletionPhase = Phase::Paused;
                checkCompletion = true;
            } else if (pre.phase == Phase::Playing) {
                expectedCompletion = pauseAtLanding;
                expectedCompletionPhase = Phase::Paused;
                expectedActive = true;
                rampStart = rampTotal;
                target = 0.0f;
                checkCompletion = true;
            } else {
                expectedArc = pauseAtLanding;
                expectedTransport = pauseAtLanding;
                expectedPhase = Phase::Paused;
                expectedActive = false;
                rampStart = 0;
                target = 0.0f;
            }
            break;
    }

    fixture.applyCommand(command);
    fixture.runBlocks(1);
    const auto after = fixture.diag();
    const int block = fixture.blockIndex();

    const auto envelope = advanceEnvelope(pre.currentOutputGain, rampStart, target, kCellBlock);
    expectPhase(scene, block, "ph", expectedPhase, after.phase);
    expectPhase(scene, block, "tcp", expectedCompletionPhase, after.transitionCompletionPhase);
    expectInt(scene, block, "arc", expectedArc, after.audioReadCursor);
    expectInt(scene, block, "tc", expectedTransport, after.transportCursor);
    expectInt(scene, block, "ramp", envelope.second, after.rampSamplesRemaining);
    expectFloat(scene, block, "g", envelope.first, after.currentOutputGain);
    expectFloat(scene, block, "tg", target, after.targetOutputGain);
    expect(after.transitionActive == expectedActive,
           at(scene, block, "act") + ": expected " + std::to_string(expectedActive)
               + " actual " + std::to_string(after.transitionActive));
    if (checkCompletion)
        expectInt(scene, block, "tcc", expectedCompletion, after.transitionCompletionCursor);

    const bool expectedIso = (after.transitionActive && target == 0.0f)
        ? expectedCompletionPhase == Phase::Playing
        : expectedPhase == Phase::Playing;
    expect(fixture.processor().isPlaying() == expectedIso,
           at(scene, block, "iso") + ": expected " + std::to_string(expectedIso)
               + " actual " + std::to_string(fixture.processor().isPlaying()));

    // 续退格只改冻结游标/落点/终态，读前沿与包络按块推进（不减益、不重置 ramp）。
    if (fadingOut) {
        expectInt(scene, block, "续退.arc", pre.audioReadCursor + kCellBlock, after.audioReadCursor);
        expectInt(scene, block, "续退.ramp", pre.rampSamplesRemaining - kCellBlock,
                  after.rampSamplesRemaining);
        expectFloat(scene, block, "续退.tg", pre.targetOutputGain, after.targetOutputGain);
    }
}

void runMatrix(RunLog& log)
{
    const StartState states[] = { StartState::Idle, StartState::FadingOut,
                                 StartState::FadingIn, StartState::SteadyPlaying };
    const Command commands[] = { Command::Play, Command::Pause, Command::Stop, Command::Seek,
                                 Command::PauseAtPosition };
    for (const auto state : states)
        for (const auto command : commands)
            runCell(log, state, command);
}

// ---------------------------------------------------------------------------
// 序列场景 1/2：Play→Pause→Seek→Play→Stop→PauseAt。
// ---------------------------------------------------------------------------
void scenePlayPauseSeekStop(RunLog& log, const char* name, double sampleRate, int blockSize)
{
    Fixture fixture(log, name, sampleRate, blockSize);
    const std::string scene = fixture.scene();

    fixture.beginCommand();
    fixture.processor().play();
    fixture.runBlocks(30);

    const double pauseFreezeSeconds = fixture.beginCommand();
    const int64_t pauseFreeze = secondsToSamples(pauseFreezeSeconds, sampleRate);
    const int64_t arcAtPause = fixture.diag().audioReadCursor;
    fixture.processor().pause();
    fixture.runBlocks(1);

    // 淡出：读前沿按块长推进（不被冻结），冻结游标保持 F；落点后双游标到 F。
    bool pausedLanding = false;
    for (int i = 1; i < 25; ++i) {
        const auto before = fixture.diag();
        fixture.runBlocks(1);
        const auto after = fixture.diag();
        if (after.transitionActive && after.targetOutputGain == 0.0f) {
            expectInt(scene, fixture.blockIndex(), "fadeout.arc",
                      before.audioReadCursor + blockSize, after.audioReadCursor);
            expectInt(scene, fixture.blockIndex(), "fadeout.tc", pauseFreeze, after.transportCursor);
            expectInt(scene, fixture.blockIndex(), "fadeout.tcc", pauseFreeze,
                      after.transitionCompletionCursor);
        } else {
            expectInt(scene, fixture.blockIndex(), "land.arc", pauseFreeze, after.audioReadCursor);
            expectInt(scene, fixture.blockIndex(), "land.tc", pauseFreeze, after.transportCursor);
            expectPhase(scene, fixture.blockIndex(), "land.ph", Phase::Paused, after.phase);
            expectFloat(scene, fixture.blockIndex(), "land.g", 0.0f, after.currentOutputGain);
            expectInt(scene, fixture.blockIndex(), "land.ramp", 0, after.rampSamplesRemaining);
            expect(!after.transitionActive, scene + " Pause 落点后 transition 未结束");
            expect(!fixture.processor().isPlaying(), scene + " Pause 落点后 isPlaying 仍为真");
            pausedLanding = true;
        }
    }
    expect(pausedLanding, scene + " Pause 淡出未在 25 块内完成落点");
    expectInt(scene, fixture.blockIndex(), "pause.arcAtPause", 30 * blockSize, arcAtPause);

    // Seek 在暂停态：直接落点，增益归零，不启动淡变。
    fixture.beginCommand();
    fixture.processor().setPosition(2.0);
    fixture.runBlocks(5);
    const int64_t seekLanding = secondsToSamples(2.0, sampleRate);
    auto after = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "seek.arc", seekLanding, after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "seek.tc", seekLanding, after.transportCursor);
    expectPhase(scene, fixture.blockIndex(), "seek.ph", Phase::Paused, after.phase);
    expectFloat(scene, fixture.blockIndex(), "seek.g", 0.0f, after.currentOutputGain);
    expectFloat(scene, fixture.blockIndex(), "seek.tg", 0.0f, after.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "seek.ramp", 0, after.rampSamplesRemaining);
    expect(!after.transitionActive, scene + " 直接落点后 transition 未结束");

    // Play：淡入完整结束，稳态推进。
    fixture.beginCommand();
    fixture.processor().play();
    fixture.runBlocks(30);
    after = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "play.arc", seekLanding + 30 * blockSize,
              after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "play.tc", seekLanding + 30 * blockSize,
              after.transportCursor);
    expectPhase(scene, fixture.blockIndex(), "play.ph", Phase::Playing, after.phase);
    expect(!after.transitionActive, scene + " 淡入未在 30 块内结束");
    expectFloat(scene, fixture.blockIndex(), "play.g", 1.0f, after.currentOutputGain);
    expectInt(scene, fixture.blockIndex(), "play.ramp", 0, after.rampSamplesRemaining);
    expect(fixture.processor().isPlaying(), scene + " Play 后 isPlaying 为假");

    // Stop：淡出落点 0，终态 Stopped。
    const double stopFreezeSeconds = fixture.beginCommand();
    const int64_t stopFreeze = secondsToSamples(stopFreezeSeconds, sampleRate);
    fixture.processor().stop();
    bool stopLanding = false;
    for (int i = 1; i <= 25; ++i) {
        const auto before = fixture.diag();
        fixture.runBlocks(1);
        const auto afterStop = fixture.diag();
        if (afterStop.transitionActive && afterStop.targetOutputGain == 0.0f) {
            expectInt(scene, fixture.blockIndex(), "stopFadeout.arc",
                      before.audioReadCursor + blockSize, afterStop.audioReadCursor);
            expectInt(scene, fixture.blockIndex(), "stopFadeout.tc", stopFreeze,
                      afterStop.transportCursor);
            expectInt(scene, fixture.blockIndex(), "stopFadeout.tcc", 0,
                      afterStop.transitionCompletionCursor);
        } else {
            expectInt(scene, fixture.blockIndex(), "stopLand.arc", 0, afterStop.audioReadCursor);
            expectInt(scene, fixture.blockIndex(), "stopLand.tc", 0, afterStop.transportCursor);
            expectPhase(scene, fixture.blockIndex(), "stopLand.ph", Phase::Stopped, afterStop.phase);
            expectFloat(scene, fixture.blockIndex(), "stopLand.g", 0.0f, afterStop.currentOutputGain);
            expect(!fixture.processor().isPlaying(), scene + " Stop 完成后 isPlaying 仍为真");
            stopLanding = true;
        }
    }
    expect(stopLanding, scene + " Stop 淡出未在 25 块内完成落点 0");

    // PauseAtPosition 在停止态：直接落点到显式 L。
    fixture.beginCommand();
    fixture.processor().pauseAtPosition(0.5);
    fixture.runBlocks(3);
    after = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "pauseAt.arc", secondsToSamples(0.5, sampleRate),
              after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "pauseAt.tc", secondsToSamples(0.5, sampleRate),
              after.transportCursor);
    expectPhase(scene, fixture.blockIndex(), "pauseAt.ph", Phase::Paused, after.phase);
    expectFloat(scene, fixture.blockIndex(), "pauseAt.g", 0.0f, after.currentOutputGain);
    expect(!after.transitionActive, scene + " 定点暂停直接落点后 transition 未结束");
    expect(!fixture.processor().isPlaying(), scene + " 定点暂停后 isPlaying 为真");
}

// ---------------------------------------------------------------------------
// 序列场景 3：Seek → Play → Seek → Seek（间隔各 1 块）。
// ---------------------------------------------------------------------------
void sceneSeekPlaySeekSeek(RunLog& log)
{
    Fixture fixture(log, "seq3-seek-play-seek-seek-48000-512", kCellRate, kCellBlock);
    const std::string scene = fixture.scene();
    const int rampTotal = static_cast<int>(secondsToSamples(kRampSeconds, kCellRate));

    fixture.beginCommand();
    fixture.processor().setPosition(1.0);
    fixture.runBlocks(1);
    const int64_t firstLanding = secondsToSamples(1.0, kCellRate);
    auto after = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "seek1.arc", firstLanding, after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "seek1.tc", firstLanding, after.transportCursor);
    expectPhase(scene, fixture.blockIndex(), "seek1.ph", Phase::Paused, after.phase);
    expectFloat(scene, fixture.blockIndex(), "seek1.g", 0.0f, after.currentOutputGain);

    fixture.beginCommand();
    fixture.processor().play();
    fixture.runBlocks(1);
    after = fixture.diag();
    const auto fadeInEnvelope = advanceEnvelope(0.0f, rampTotal, 1.0f, kCellBlock);
    expectInt(scene, fixture.blockIndex(), "play.arc", firstLanding + kCellBlock,
              after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "play.tc", firstLanding + kCellBlock,
              after.transportCursor);
    expectPhase(scene, fixture.blockIndex(), "play.ph", Phase::Playing, after.phase);
    expect(after.transitionActive, scene + " 起播未进入淡入");
    expectFloat(scene, fixture.blockIndex(), "play.g", fadeInEnvelope.first,
                after.currentOutputGain);
    expectInt(scene, fixture.blockIndex(), "play.ramp", fadeInEnvelope.second,
              after.rampSamplesRemaining);

    fixture.beginCommand();
    fixture.processor().setPosition(1.5);
    fixture.runBlocks(1);
    const auto afterSeekOne = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "seek2.tc", secondsToSamples(1.5, kCellRate),
              afterSeekOne.transportCursor);
    expectInt(scene, fixture.blockIndex(), "seek2.tcc", secondsToSamples(1.5, kCellRate),
              afterSeekOne.transitionCompletionCursor);
    expectPhase(scene, fixture.blockIndex(), "seek2.tcp", Phase::Playing,
                afterSeekOne.transitionCompletionPhase);
    expectFloat(scene, fixture.blockIndex(), "seek2.tg", 0.0f, afterSeekOne.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "seek2.ramp", rampTotal - kCellBlock,
              afterSeekOne.rampSamplesRemaining);
    expectInt(scene, fixture.blockIndex(), "seek2.arc", firstLanding + 2 * kCellBlock,
              afterSeekOne.audioReadCursor);

    const auto beforeSecondSeek = fixture.diag();
    fixture.beginCommand();
    fixture.processor().setPosition(2.5);
    fixture.runBlocks(1);
    const auto afterSeekTwo = fixture.diag();
    const auto continued = advanceEnvelope(beforeSecondSeek.currentOutputGain,
                                           beforeSecondSeek.rampSamplesRemaining,
                                           beforeSecondSeek.targetOutputGain, kCellBlock);
    // 同向续退：冻结游标与落点改到新目标，读前沿/当前增益/剩余 ramp 照旧推进。
    expectInt(scene, fixture.blockIndex(), "seek3.tc", secondsToSamples(2.5, kCellRate),
              afterSeekTwo.transportCursor);
    expectInt(scene, fixture.blockIndex(), "seek3.tcc", secondsToSamples(2.5, kCellRate),
              afterSeekTwo.transitionCompletionCursor);
    expectPhase(scene, fixture.blockIndex(), "seek3.tcp", Phase::Playing,
                afterSeekTwo.transitionCompletionPhase);
    expectFloat(scene, fixture.blockIndex(), "seek3.g", continued.first,
                afterSeekTwo.currentOutputGain);
    expectInt(scene, fixture.blockIndex(), "seek3.ramp", continued.second,
              afterSeekTwo.rampSamplesRemaining);
    expectInt(scene, fixture.blockIndex(), "seek3.arc", beforeSecondSeek.audioReadCursor + kCellBlock,
              afterSeekTwo.audioReadCursor);
    expectFloat(scene, fixture.blockIndex(), "seek3.tg", 0.0f, afterSeekTwo.targetOutputGain);

    // Seek 完成落点 L、Q=Playing：淡出完成后立即起淡入。
    fixture.runBlocks(17);
    const auto landed = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "land.arc", secondsToSamples(2.5, kCellRate),
              landed.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "land.tc", secondsToSamples(2.5, kCellRate),
              landed.transportCursor);
    expectPhase(scene, fixture.blockIndex(), "land.ph", Phase::Playing, landed.phase);
    expect(landed.transitionActive, scene + " Seek 落点后未起淡入");
    expectFloat(scene, fixture.blockIndex(), "land.tg", 1.0f, landed.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "land.ramp", rampTotal, landed.rampSamplesRemaining);
    expectFloat(scene, fixture.blockIndex(), "land.g", 0.0f, landed.currentOutputGain);

    fixture.runBlocks(2);
    const auto fadeIn = fixture.diag();
    const auto advanced = advanceEnvelope(0.0f, rampTotal, 1.0f, 2 * kCellBlock);
    expectInt(scene, fixture.blockIndex(), "fadeIn.arc",
              secondsToSamples(2.5, kCellRate) + 2 * kCellBlock, fadeIn.audioReadCursor);
    expectFloat(scene, fixture.blockIndex(), "fadeIn.g", advanced.first, fadeIn.currentOutputGain);
}

// ---------------------------------------------------------------------------
// 序列场景 4：淡出中 play()（同向续退后起播）。
// ---------------------------------------------------------------------------
void sceneFadeOutThenPlay(RunLog& log)
{
    Fixture fixture(log, "seq4-fadeout-play-again-48000-512", kCellRate, kCellBlock);
    const std::string scene = fixture.scene();
    const int rampTotal = static_cast<int>(secondsToSamples(kRampSeconds, kCellRate));

    fixture.beginCommand();
    fixture.processor().play();
    fixture.runBlocks(1);
    const int64_t fadeInFreeze = secondsToSamples(samplesToSeconds(kCellBlock, kCellRate), kCellRate);

    fixture.beginCommand();
    fixture.processor().pause();
    fixture.runBlocks(1);
    auto after = fixture.diag();
    expect(after.transitionActive && after.targetOutputGain == 0.0f,
           scene + " pause 后未进入淡出");
    expectInt(scene, fixture.blockIndex(), "pause.tc", fadeInFreeze, after.transportCursor);
    expectInt(scene, fixture.blockIndex(), "pause.tcc", fadeInFreeze,
              after.transitionCompletionCursor);
    expectPhase(scene, fixture.blockIndex(), "pause.tcp", Phase::Paused,
                after.transitionCompletionPhase);
    expectInt(scene, fixture.blockIndex(), "pause.ramp", rampTotal - kCellBlock,
              after.rampSamplesRemaining);

    const auto beforePlay = fixture.diag();
    fixture.beginCommand();
    fixture.processor().play();
    fixture.runBlocks(1);
    after = fixture.diag();
    const auto continued = advanceEnvelope(beforePlay.currentOutputGain,
                                           beforePlay.rampSamplesRemaining,
                                           beforePlay.targetOutputGain, kCellBlock);
    // 同向续退：只改冻结游标、落点与终态为 Playing；读前沿/增益/剩余 ramp 照旧推进。
    expectInt(scene, fixture.blockIndex(), "play.tc", beforePlay.transportCursor,
              after.transportCursor);
    expectInt(scene, fixture.blockIndex(), "play.tcc", beforePlay.transportCursor,
              after.transitionCompletionCursor);
    expectPhase(scene, fixture.blockIndex(), "play.tcp", Phase::Playing,
                after.transitionCompletionPhase);
    expectFloat(scene, fixture.blockIndex(), "play.g", continued.first, after.currentOutputGain);
    expectInt(scene, fixture.blockIndex(), "play.ramp", continued.second,
              after.rampSamplesRemaining);
    expectFloat(scene, fixture.blockIndex(), "play.tg", 0.0f, after.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "play.arc", beforePlay.audioReadCursor + kCellBlock,
              after.audioReadCursor);

    // 剩余淡出在 17 块内完成，落点 F 后立刻起淡入。
    fixture.runBlocks(17);
    after = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "land.arc", fadeInFreeze, after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "land.tc", fadeInFreeze, after.transportCursor);
    expectPhase(scene, fixture.blockIndex(), "land.ph", Phase::Playing, after.phase);
    expect(after.transitionActive, scene + " 落点后未起淡入");
    expectFloat(scene, fixture.blockIndex(), "land.tg", 1.0f, after.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "land.ramp", rampTotal, after.rampSamplesRemaining);
    expectFloat(scene, fixture.blockIndex(), "land.g", 0.0f, after.currentOutputGain);

    fixture.runBlocks(3);
    after = fixture.diag();
    const auto fadeIn = advanceEnvelope(0.0f, rampTotal, 1.0f, 3 * kCellBlock);
    expectInt(scene, fixture.blockIndex(), "fadeIn.arc", fadeInFreeze + 3 * kCellBlock,
              after.audioReadCursor);
    expectFloat(scene, fixture.blockIndex(), "fadeIn.g", fadeIn.first, after.currentOutputGain);
    expectInt(scene, fixture.blockIndex(), "fadeIn.ramp", fadeIn.second,
              after.rampSamplesRemaining);
}

// ---------------------------------------------------------------------------
// 序列场景 5：同块多命令（play() 与 pause() 在同一块之前连续发出）。
// ---------------------------------------------------------------------------
void sceneSameBlockCommands(RunLog& log)
{
    Fixture fixture(log, "seq5-multi-command-same-block-48000-512", kCellRate, kCellBlock);
    const std::string scene = fixture.scene();

    fixture.beginCommand();
    fixture.processor().play();
    fixture.processor().pause();   // 后写覆盖前写：块首只看到 Pause
    fixture.runBlocks(1);
    const auto after = fixture.diag();
    expectPhase(scene, fixture.blockIndex(), "ph", Phase::Paused, after.phase);
    expectInt(scene, fixture.blockIndex(), "arc", 0, after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "tc", 0, after.transportCursor);
    expectFloat(scene, fixture.blockIndex(), "g", 0.0f, after.currentOutputGain);
    expectFloat(scene, fixture.blockIndex(), "tg", 0.0f, after.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "ramp", 0, after.rampSamplesRemaining);
    expect(!after.transitionActive, scene + " 同块多命令后 transition 未结束");
    expect(!fixture.processor().isPlaying(), scene + " 同块多命令后 isPlaying 为真");
}

// ---------------------------------------------------------------------------
// 序列场景 6：Pause→Seek 竞态（Q=Paused，块首走直接落点）。
// ---------------------------------------------------------------------------
void scenePauseSeekRace(RunLog& log)
{
    Fixture fixture(log, "seq6-race-pause-seek-48000-512", kCellRate, kCellBlock);
    const std::string scene = fixture.scene();

    fixture.beginCommand();
    fixture.processor().play();
    fixture.runBlocks(19);   // 淡入结束，稳态 Playing
    const auto steady = fixture.diag();
    expect(!steady.transitionActive, scene + " 稳态前置未结束淡入");

    fixture.beginCommand();
    fixture.processor().pause();
    fixture.processor().setPosition(3.0);   // 同一消息线程连续两条命令，块前
    fixture.runBlocks(1);

    const auto after = fixture.diag();
    const int64_t seekLanding = secondsToSamples(3.0, kCellRate);
    expectPhase(scene, fixture.blockIndex(), "ph", Phase::Paused, after.phase);
    expectInt(scene, fixture.blockIndex(), "arc", seekLanding, after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "tc", seekLanding, after.transportCursor);
    expectFloat(scene, fixture.blockIndex(), "g", 0.0f, after.currentOutputGain);
    expectFloat(scene, fixture.blockIndex(), "tg", 0.0f, after.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "ramp", 0, after.rampSamplesRemaining);
    expect(!after.transitionActive, scene + " 直接落点后 transition 未结束");
    expect(!fixture.processor().isPlaying(), scene + " Seek(Q=Paused) 后 isPlaying 为真");
}

// ---------------------------------------------------------------------------
// 序列场景 7：重新 prepare。
// ---------------------------------------------------------------------------
void sceneReprepare(RunLog& log)
{
    Fixture fixture(log, "seq7-reprepare-48000-512", kCellRate, kCellBlock);
    const std::string scene = fixture.scene();

    fixture.beginCommand();
    fixture.processor().play();
    fixture.runBlocks(2);
    const auto playing = fixture.diag();
    expectPhase(scene, fixture.blockIndex(), "pre.ph", Phase::Playing, playing.phase);
    expect(playing.transitionActive, scene + " 重新 prepare 前应为淡入");

    fixture.processor().prepareToPlay(kCellRate, kCellBlock);
    const auto after = fixture.diag();
    expectPhase(scene, fixture.blockIndex(), "ph", Phase::Paused, after.phase);
    expect(!after.transitionActive, scene + " 重新 prepare 未取消 transition");
    expectFloat(scene, fixture.blockIndex(), "g", 0.0f, after.currentOutputGain);
    expectFloat(scene, fixture.blockIndex(), "tg", 0.0f, after.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "ramp", 0, after.rampSamplesRemaining);
    expectInt(scene, fixture.blockIndex(), "arc", playing.audioReadCursor, after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "tc", playing.transportCursor, after.transportCursor);

    fixture.runBlocks(1);
    const auto silent = fixture.diag();
    expectPhase(scene, fixture.blockIndex(), "silent.ph", Phase::Paused, silent.phase);
    expectInt(scene, fixture.blockIndex(), "silent.arc", after.audioReadCursor,
              silent.audioReadCursor);
    expectFloat(scene, fixture.blockIndex(), "silent.g", 0.0f, silent.currentOutputGain);
}

// ---------------------------------------------------------------------------
// 序列场景 8：可变块长，淡入恰好在块尾结束。
// ---------------------------------------------------------------------------
void sceneVariableBlocks(RunLog& log)
{
    Fixture fixture(log, "seq8-variable-blocks-48000-1024", kCellRate, 1024);
    const std::string scene = fixture.scene();
    const int rampTotal = static_cast<int>(secondsToSamples(kRampSeconds, kCellRate));

    fixture.beginCommand();
    fixture.processor().play();
    fixture.runVariableBlocks({ 1024, 1024, 1024, 1024, 1024, 1024, 1024, 1024, 1024, 384 });
    auto after = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "rampEnd.arc", rampTotal, after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "rampEnd.tc", rampTotal, after.transportCursor);
    expect(!after.transitionActive, scene + " 淡入未在块尾结束");
    expectFloat(scene, fixture.blockIndex(), "rampEnd.g", 1.0f, after.currentOutputGain);
    expectInt(scene, fixture.blockIndex(), "rampEnd.ramp", 0, after.rampSamplesRemaining);

    fixture.runVariableBlocks({ 256, 1024, 37 });
    after = fixture.diag();
    expectPhase(scene, fixture.blockIndex(), "ph", Phase::Playing, after.phase);
    expectInt(scene, fixture.blockIndex(), "arc", rampTotal + 256 + 1024 + 37,
              after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "tc", rampTotal + 256 + 1024 + 37,
              after.transportCursor);
    expectFloat(scene, fixture.blockIndex(), "g", 1.0f, after.currentOutputGain);
}

// ---------------------------------------------------------------------------
// 序列场景 9：同块 Play→Seek（后写覆盖：块首只看到 Seek，Q 取受理时播放态）。
// ---------------------------------------------------------------------------
void sceneSameBlockPlaySeek(RunLog& log)
{
    Fixture fixture(log, "seq9-same-block-play-seek-48000-512", kCellRate, kCellBlock);
    const std::string scene = fixture.scene();

    fixture.beginCommand();
    fixture.processor().play();
    fixture.processor().setPosition(2.0);   // 后写覆盖前写：块首只看到 Seek
    fixture.runBlocks(1);

    const int64_t seekLanding = secondsToSamples(2.0, kCellRate);
    auto after = fixture.diag();
    expectPhase(scene, fixture.blockIndex(), "ph", Phase::Playing, after.phase);
    expectInt(scene, fixture.blockIndex(), "arc", seekLanding + kCellBlock, after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "tc", seekLanding + kCellBlock, after.transportCursor);
    expectFloat(scene, fixture.blockIndex(), "g", 0.0f, after.currentOutputGain);
    expectFloat(scene, fixture.blockIndex(), "tg", 0.0f, after.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "ramp", 0, after.rampSamplesRemaining);
    expect(!after.transitionActive, scene + " Seek(Q=Playing) 直接落点后 transition 未结束");
    expect(fixture.processor().isPlaying(), scene + " Play 被同块 Seek 覆盖后 isPlaying 为假");
    expectInt(scene, fixture.blockIndex(), "psp", seekLanding,
              secondsToSamples(fixture.processor().getPlayStartPosition(), kCellRate));

    fixture.runBlocks(1);
    after = fixture.diag();
    expectPhase(scene, fixture.blockIndex(), "next.ph", Phase::Playing, after.phase);
    expectInt(scene, fixture.blockIndex(), "next.arc", seekLanding + 2 * kCellBlock,
              after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "next.tc", seekLanding + 2 * kCellBlock,
              after.transportCursor);
    expectFloat(scene, fixture.blockIndex(), "next.g", 0.0f, after.currentOutputGain);
    expectFloat(scene, fixture.blockIndex(), "next.tg", 0.0f, after.targetOutputGain);
    expectInt(scene, fixture.blockIndex(), "next.ramp", 0, after.rampSamplesRemaining);
    expect(!after.transitionActive, scene + " 次块 transition 未结束");
}

// ---------------------------------------------------------------------------
// 序列场景 10：同块 Seek→Play（后写覆盖：块首只看到 Play，从 Seek 规范秒起播）。
// ---------------------------------------------------------------------------
void sceneSameBlockSeekPlay(RunLog& log)
{
    Fixture fixture(log, "seq10-same-block-seek-play-48000-512", kCellRate, kCellBlock);
    const std::string scene = fixture.scene();
    const int rampTotal = static_cast<int>(secondsToSamples(kRampSeconds, kCellRate));

    fixture.beginCommand();
    fixture.processor().setPosition(2.0);
    fixture.processor().play();   // 后写覆盖前写：块首只看到 Play
    fixture.runBlocks(1);

    const int64_t playStart = secondsToSamples(2.0, kCellRate);
    auto after = fixture.diag();
    const auto envelope = advanceEnvelope(0.0f, rampTotal, 1.0f, kCellBlock);
    expectPhase(scene, fixture.blockIndex(), "ph", Phase::Playing, after.phase);
    expectInt(scene, fixture.blockIndex(), "arc", playStart + kCellBlock, after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "tc", playStart + kCellBlock, after.transportCursor);
    expectFloat(scene, fixture.blockIndex(), "g", envelope.first, after.currentOutputGain);
    expectInt(scene, fixture.blockIndex(), "ramp", envelope.second, after.rampSamplesRemaining);
    expectFloat(scene, fixture.blockIndex(), "tg", 1.0f, after.targetOutputGain);
    expect(after.transitionActive, scene + " Seek 被同块 Play 覆盖后未进入淡入");
    expect(fixture.processor().isPlaying(), scene + " 同块 Seek→Play 后 isPlaying 为假");

    fixture.runBlocks(1);
    after = fixture.diag();
    const auto advanced = advanceEnvelope(envelope.first, envelope.second, 1.0f, kCellBlock);
    expectPhase(scene, fixture.blockIndex(), "next.ph", Phase::Playing, after.phase);
    expectInt(scene, fixture.blockIndex(), "next.arc", playStart + 2 * kCellBlock,
              after.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "next.tc", playStart + 2 * kCellBlock,
              after.transportCursor);
    expectFloat(scene, fixture.blockIndex(), "next.g", advanced.first, after.currentOutputGain);
    expectInt(scene, fixture.blockIndex(), "next.ramp", advanced.second,
              after.rampSamplesRemaining);
    expectFloat(scene, fixture.blockIndex(), "next.tg", 1.0f, after.targetOutputGain);
    expect(after.transitionActive, scene + " 次块淡入未继续");
}

// ---------------------------------------------------------------------------
// 96 kHz 内容接缝：与 48000 场景同一确定性波形与 0.5 s 脉冲，采样率 96 kHz、块 512。
// 淡入总长 0.2 * 96000 = 19200 样本，在 b=37 内结束（38 块 = 19456 样本）；0.5 s
// 脉冲在 48000 样本（b=93，局部 384），故跑满 94 块（48128 样本）。
// ---------------------------------------------------------------------------
void sceneContent96k(RunLog& log)
{
    constexpr double kRate96 = 96000.0;
    Fixture fixture(log, "content-96000-512", kRate96, kCellBlock);
    const std::string scene = fixture.scene();
    const int rampTotal96 = static_cast<int>(secondsToSamples(kRampSeconds, kRate96));
    fixture.setVerifySamplesPerBlock(true);

    expectInt(scene, 0, "ramp.total", 19200, rampTotal96);

    fixture.beginCommand();
    fixture.processor().play();
    fixture.setExpectedEnvelope(0.0f, rampTotal96, 1.0f);
    fixture.runBlocks(38);   // 38 * 512 = 19456 > 19200：淡入在最后一记录行内结束

    const auto steady = fixture.diag();
    expectPhase(scene, fixture.blockIndex(), "ph", Phase::Playing, steady.phase);
    expect(!steady.transitionActive, scene + " 淡入未在 38 块内结束");
    expectFloat(scene, fixture.blockIndex() - 1, "end.g", 1.0f, steady.currentOutputGain);
    expectInt(scene, fixture.blockIndex() - 1, "end.ramp", 0, steady.rampSamplesRemaining);
    expectInt(scene, fixture.blockIndex() - 1, "end.arc", 38 * kCellBlock,
              steady.audioReadCursor);

    fixture.runBlocks(56);   // 共 94 块 = 48128 样本，覆盖 0.5 s 脉冲（48000）
    const int64_t pulseSample = static_cast<int64_t>(std::llround(kRate96 * 0.5));
    const int local = static_cast<int>(pulseSample - fixture.lastBlockStartSample());
    const auto& block = fixture.lastBlock();
    expect(local >= 0 && local + 1 < block.getNumSamples(), scene + " 脉冲不在最后一块内");
    expectFloat(scene, fixture.blockIndex() - 1, "pulse.L", 0.95f, block.getSample(0, local));
    expectFloat(scene, fixture.blockIndex() - 1, "pulse.R", -0.70f, block.getSample(1, local));
    expectFloat(scene, fixture.blockIndex() - 1, "pulse.L+1", -0.80f,
                block.getSample(0, local + 1));
    expectFloat(scene, fixture.blockIndex() - 1, "pulse.R+1", 0.60f,
                block.getSample(1, local + 1));
    expect(std::abs(block.getSample(0, local) - block.getSample(1, local)) > 0.5f,
           scene + " 两声道内容相同，无法区分声道");
    std::cout << scene << " pulse local=" << local
              << " L=" << fixed(block.getSample(0, local), 9)
              << " R=" << fixed(block.getSample(1, local), 9)
              << " L+1=" << fixed(block.getSample(0, local + 1), 9)
              << " R+1=" << fixed(block.getSample(1, local + 1), 9) << '\n';

    const auto end = fixture.diag();
    expectInt(scene, fixture.blockIndex(), "end.arc", 94 * kCellBlock, end.audioReadCursor);
    expectInt(scene, fixture.blockIndex(), "end.tc", end.audioReadCursor, end.transportCursor);
    expectFloat(scene, fixture.blockIndex(), "end.g", 1.0f, end.currentOutputGain);
}

// ---------------------------------------------------------------------------
// 无设备确定性场景：不跑块（prepare 后 release），命令只提交公开状态，
// 音频线程诊断保持初始值。0 块，只记录一行 dump。
// ---------------------------------------------------------------------------
void sceneNoDeviceEcho(RunLog& log)
{
    Fixture fixture(log, "no-device-echo", kCellRate, kCellBlock);
    const std::string scene = fixture.scene();
    auto& processor = fixture.processor();
    processor.releaseResources();

    processor.setPosition(3.25);
    processor.play();

    const double position = processor.getPosition();
    const bool playing = processor.isPlaying();
    const double start = processor.getPlayStartPosition();
    const auto diagnostics = fixture.diag();

    expect(position == 3.25, scene + " 无设备回显位置 expected=3.25 actual="
                               + fixed(position, 9));
    expect(playing, scene + " 无设备回显播放意图应为 true");
    expect(start == 3.25, scene + " 无设备回显起点 expected=3.25 actual="
                            + fixed(start, 9));
    expectPhase(scene, 0, "ph", Phase::Stopped, diagnostics.phase);
    expectPhase(scene, 0, "tcp", Phase::Stopped, diagnostics.transitionCompletionPhase);
    expectInt(scene, 0, "arc", 0, diagnostics.audioReadCursor);
    expectInt(scene, 0, "tc", 0, diagnostics.transportCursor);
    expectInt(scene, 0, "tcc", 0, diagnostics.transitionCompletionCursor);
    expectFloat(scene, 0, "g", 0.0f, diagnostics.currentOutputGain);
    expectFloat(scene, 0, "tg", 0.0f, diagnostics.targetOutputGain);
    expectInt(scene, 0, "ramp", 0, diagnostics.rampSamplesRemaining);
    expect(!diagnostics.transitionActive, scene + " 无设备受理不得触碰音频线程状态");

    fixture.recordObservation();   // 0 块，只记录一行 dump
}

// ---------------------------------------------------------------------------
// 投影有效时的受理冻结（计划第七节反例）：命令受理时投影锚有效，冻结值必须取
// 投影秒而不是规范秒。这是本文件唯一使用真实投影冻结（不推进呈现代代）的集成
// 用例；冻结秒是墙钟函数，重放只记录确定性判定，不把冻结秒写进 dump。
// ---------------------------------------------------------------------------
void sceneProjectedFreeze(RunLog& log)
{
    const std::string scene = "projected-freeze-48000-512";
    log.beginScene(scene, kCellRate, kCellBlock);

    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(kCellRate, kCellBlock);
    juce::AudioBuffer<float> output(2, kCellBlock);
    const auto runBlock = [&] {
        output.clear();
        juce::MidiBuffer midi;
        processor.processBlock(output, midi);
    };

    processor.play();
    runBlock();   // 进入播放：规范秒推进到块尾（512 样本）

    auto& state = const_cast<OpenTune::PlayHeadState&>(processor.getPlayHeadState());
    const double canonicalBefore = state.timeInSeconds.load(std::memory_order_relaxed);
    const uint64_t epoch = state.presentationEpoch.load(std::memory_order_acquire);

    // 手工有效锚：锚点 1.0 s、锚钟回拨 kDelay，此刻投影值 = 1.03125 s。
    constexpr double kAnchorPosition = 1.0;
    constexpr double kAnchorDelay = 0.03125;
    constexpr double kHorizon = 1.125;
    const double nowClock = juce::Time::getMillisecondCounterHiRes() * 0.001;
    state.presentationProjection.publish(kAnchorPosition, nowClock - kAnchorDelay,
                                         kHorizon, epoch);

    processor.pause();   // 不经过 beginCommand() 的代际推进：投影保持有效
    const double frozen = processor.getPosition();
    const bool frozenEcho = frozen == state.timeInSeconds.load(std::memory_order_relaxed);
    const bool playing = processor.isPlaying();

    expect(!playing, scene + " 受理后公开播放态应为 false");
    expect(frozen >= 1.02 && frozen <= 1.045,
           scene + " 冻结值必须取投影秒（1.03125 ± 采集抖动） actual=" + fixed(frozen, 9));
    expect(frozen - canonicalBefore > 0.02,
           scene + " 冻结值必须区别于规范秒 canonical=" + fixed(canonicalBefore, 9)
               + " frozen=" + fixed(frozen, 9));
    expect(frozen != canonicalBefore, scene + " 冻结值等于规范秒，投影未生效");
    expect(frozenEcho, scene + " 命令即时回显必须等于提交的呈现秒");
    std::cout << scene << " canonicalBefore=" << fixed(canonicalBefore, 9)
              << " frozen=" << fixed(frozen, 9)
              << " delta=" << fixed(frozen - canonicalBefore, 9) << '\n';

    runBlock();
    const auto after = processor.getTransportStateDiagnostics();
    expect(after.transitionActive, scene + " pause 受理后本块未开始淡出");
    expectFloat(scene, 1, "tg", 0.0f, after.targetOutputGain);
    expectInt(scene, 1, "tc", secondsToSamples(frozen, kCellRate), after.transportCursor);
    expectInt(scene, 1, "arc", kCellBlock + kCellBlock, after.audioReadCursor);

    // dump 只记确定性判定（冻结秒本身是墙钟函数，不入基线）。
    std::ostringstream line;
    line << '[' << scene << "] verdict n=2 projectionAnchored=1"
         << " frozenInBand=" << ((frozen >= 1.02 && frozen <= 1.045) ? 1 : 0)
         << " frozenDiffersFromCanonical=" << ((frozen - canonicalBefore > 0.02) ? 1 : 0)
         << " fadeOutStarted="
         << ((after.transitionActive && after.targetOutputGain == 0.0f) ? 1 : 0);
    const std::string text = line.str();
    log.appendBlock(text, fnv1a(reinterpret_cast<const unsigned char*>(text.data()),
                                 text.size()));
}

RunLog runBaseline()
{
    RunLog log;
    sceneContent(log);
    runMatrix(log);
    scenePlayPauseSeekStop(log, "seq1-48000-512", 48000.0, 512);
    scenePlayPauseSeekStop(log, "seq2-44100-1024", 44100.0, 1024);
    sceneSeekPlaySeekSeek(log);
    sceneFadeOutThenPlay(log);
    sceneSameBlockCommands(log);
    scenePauseSeekRace(log);
    sceneReprepare(log);
    sceneVariableBlocks(log);
    sceneSameBlockPlaySeek(log);
    sceneSameBlockSeekPlay(log);
    sceneContent96k(log);
    sceneNoDeviceEcho(log);
    sceneProjectedFreeze(log);
    return log;
}

// 录制基线：`--record` 打印可粘贴的场景表与逐块哈希。
// 基线：f21d4110，Recording 于 2026-11-30。
struct PinnedScene
{
    const char* name;
    int blockCount;
};
constexpr PinnedScene kPinnedScenes[] = {
    { "content-48000-512", 67 },
    { "cell-Idle-Play", 1 },
    { "cell-Idle-Pause", 1 },
    { "cell-Idle-Stop", 1 },
    { "cell-Idle-Seek", 1 },
    { "cell-Idle-PauseAtPosition", 1 },
    { "cell-FadingOut-Play", 3 },
    { "cell-FadingOut-Pause", 3 },
    { "cell-FadingOut-Stop", 3 },
    { "cell-FadingOut-Seek", 3 },
    { "cell-FadingOut-PauseAtPosition", 3 },
    { "cell-FadingIn-Play", 2 },
    { "cell-FadingIn-Pause", 2 },
    { "cell-FadingIn-Stop", 2 },
    { "cell-FadingIn-Seek", 2 },
    { "cell-FadingIn-PauseAtPosition", 2 },
    { "cell-SteadyPlaying-Play", 20 },
    { "cell-SteadyPlaying-Pause", 20 },
    { "cell-SteadyPlaying-Stop", 20 },
    { "cell-SteadyPlaying-Seek", 20 },
    { "cell-SteadyPlaying-PauseAtPosition", 20 },
    { "seq1-48000-512", 118 },
    { "seq2-44100-1024", 118 },
    { "seq3-seek-play-seek-seek-48000-512", 23 },
    { "seq4-fadeout-play-again-48000-512", 23 },
    { "seq5-multi-command-same-block-48000-512", 1 },
    { "seq6-race-pause-seek-48000-512", 20 },
    { "seq7-reprepare-48000-512", 3 },
    { "seq8-variable-blocks-48000-1024", 13 },
    { "seq9-same-block-play-seek-48000-512", 2 },
    { "seq10-same-block-seek-play-48000-512", 2 },
    // 录制于 68d97796 之后（96 kHz 补充与无设备/投影冻结补充场景）
    { "content-96000-512", 94 },
    { "no-device-echo", 1 },
    { "projected-freeze-48000-512", 1 },
};
constexpr uint64_t kPinnedBlockHashes[] = {
    0xf1b37aabc3ac9041ull, 0x6f428d093c0fd49aull, 0x4ef3706788580637ull, 0x70822fb4e7c672fdull, 0xa9b402ba04f5729eull, 0x6e371a7c0c3a1457ull,
    0x32ddcd13d88e5efeull, 0x25523eb74a40bf1cull, 0xe516b36d6ad69d24ull, 0xcdefc7904865e243ull, 0xe0d1d5b65d7f0e50ull, 0x59ee0aea6798a06cull,
    0xda5a0c760c2c43a9ull, 0xf1f2b16d3673aca5ull, 0x8acbc93147ad9ba1ull, 0x1559d38c515c597dull, 0x68f7ffd46ec47b67ull, 0x9cac63ee9c74385dull,
    0x9cc2e7ad1edcc98full, 0x2f63f54a3cb95916ull, 0x918bb58c64b18e66ull, 0x653c2bf9391c7599ull, 0x66e1023afd603852ull, 0x70c90f6d7b825a02ull,
    0x045a2a8a1abe272full, 0x4458e8036c1ab593ull, 0x75507af491ad38b4ull, 0xa3309ef628d69086ull, 0x164904c0d4ad9bf6ull, 0x0bdd5fb710b0cdb1ull,
    0x11cd31d93901a917ull, 0xf6f881194410e840ull, 0x60117eb4baf0d305ull, 0xf5b9a6b1020ffd2dull, 0xfdb1187239108186ull, 0x4d074079cec13e44ull,
    0xc709ba954379184full, 0x3f387396136e71b3ull, 0x890905486c4085eeull, 0x4203f11113cb4d03ull, 0x3e7955ab4d0922b4ull, 0x0ae0b9362780124full,
    0x9e45270425e3e3b3ull, 0x050e9effb526c265ull, 0x40a5a8de60c946a6ull, 0x496b6d401daefe56ull, 0x5df87d58c7c0273bull, 0x83dcf6e94c212281ull,
    0xf9580b5c54646d09ull, 0xc4339228e16c5940ull, 0xa140daa19d291597ull, 0xdaf79151909bf611ull, 0x043893076a871bc0ull, 0x62902ec9bfb5c523ull,
    0x18416c4b71bb5d4bull, 0xc3052020164447a6ull, 0xd694ed7bd404d492ull, 0x019e8d658de901f1ull, 0x09ec9021aa3205ebull, 0x3188a060a82218f0ull,
    0xf030cc3a2e43c1c1ull, 0xfcc20243efdf6240ull, 0x796f65212044c3acull, 0x199991386667230dull, 0x9e141e1342c0f1ffull, 0xf0bbdf001d3b76bfull,
    0xbbfa48f9215fec92ull, 0x56ce62071175f3ceull, 0xc39e63be3c23dac2ull, 0x30351465759ebeb3ull, 0x0091727e8416a940ull, 0xc3cdbc46c01234cbull,
    0x77420e9b6213f66bull, 0x93293cfdf276e403ull, 0xa29e29c384380099ull, 0xcb6ca756750e73f5ull, 0xb247809126b73fc1ull, 0x65d79402e038d86aull,
    0xccc4eb435ecb130dull, 0xd077892b57cd98f9ull, 0x16d43b6822c962f3ull, 0x4b8e80116ff787d1ull, 0x762ede354142469dull, 0x92b82457fe24c600ull,
    0x3bd8e6385ac3505bull, 0xb4e4eb2e79b09113ull, 0xc643577328057ba8ull, 0x55baeb2c76ed637eull, 0x04b0f3e8234b0d23ull, 0x4942932fbbc9e0beull,
    0x968c892994d7bae0ull, 0x72c8e9fdd9777bccull, 0x2b55015b525e61d7ull, 0x35efd251e7df5b2cull, 0x9209592172043645ull, 0xddd22d8b5ef372b0ull,
    0xec97315e2ba666f2ull, 0x6f68d41492473a8aull, 0xa3ad45a355c63d13ull, 0xaefc8514c87b1436ull, 0xcefa0550c246ce78ull, 0x9d1e00be22ba6fbfull,
    0xaa00d40bee36288aull, 0x01b3c5d91e6e284full, 0x5dde6fde98c1d925ull, 0x601d4fa458a37cf5ull, 0x791e49b811dfd29eull, 0x27f826efcf78ca15ull,
    0x54a38fe4fc7a07c1ull, 0xf0ac2e64c7ce2d00ull, 0xe0fd760d714bcc74ull, 0x43562c062b41bad0ull, 0x0b28a650cb4a7562ull, 0x086f599eca0e9e08ull,
    0x94c6d7662c50c918ull, 0xb8061e2fb2f391c6ull, 0x1f31cb69c74f2481ull, 0xa761cd37d0ebcafaull, 0xdbd5f66211c7fa83ull, 0x20c495fc68654e66ull,
    0xdabf32471d11e328ull, 0x212a58be74e4ff0full, 0xced04fe1d4389c5aull, 0xbf1ca2075660b43full, 0xc657a233a64ef115ull, 0x0296fac67e6d28c5ull,
    0x6b1e1c2e0b60222eull, 0xc7e8ae78f21aaa05ull, 0x3f134c1bc75c4631ull, 0x2ca0bdc229b79b30ull, 0xb3a5cc4a6ba39324ull, 0x28718e0efb628d20ull,
    0xd9a2e66c0edadd32ull, 0xf94f23f244ff8b58ull, 0x2ac642cc03400b08ull, 0xf6ef2e4ca550f9f6ull, 0x18775ec023505b58ull, 0xf1ef534150ca3df0ull,
    0xfcdf60dc82fb4449ull, 0x0cfbd5e69979ffa8ull, 0x9a36cdf74e718262ull, 0x337d31ad17a0c875ull, 0xba4c077e55c45a54ull, 0x31e2d94379810ad5ull,
    0xb500126fcee21387ull, 0xefc01036387bfa5full, 0x721fd4cf108707ccull, 0x9f1be0436fc757a3ull, 0x72c42793ef371d6bull, 0x874285e44951dd96ull,
    0xbef9616da6cf0802ull, 0x7832c1feb8f50caaull, 0x0330e4256c188ee4ull, 0x3d8413a67a4040f2ull, 0xcbc5d5d37b865ce2ull, 0x3f329a57aa3ffd24ull,
    0x2e38c91e732976c1ull, 0x37c851e3ee244120ull, 0x45d84304324445b9ull, 0xa3b2fb9b386b4b18ull, 0x826d3046249de512ull, 0xb2e4e2ea24da6285ull,
    0x92e03b6ba04c6124ull, 0xd789f9dcf0801105ull, 0xe675c883aee0c677ull, 0xfde175323f1f40afull, 0x618da30f1b8bcadcull, 0x9bacc25b7ef40413ull,
    0xab58a1955ce7115bull, 0xca78080caf4cf986ull, 0x36e85a512eeeebf2ull, 0x52be0b20a53879faull, 0xa0aa7c9d8f9cf774ull, 0xf1710a3a907379c2ull,
    0xae32cb0e754a8e12ull, 0xa51b0f3527532254ull, 0x6a1bf3671bba97d6ull, 0xb5e3951bdea75804ull, 0xf7a94decec3a30bdull, 0xecaddf66fd02a124ull,
    0xd7001340b255c3aeull, 0x8f12969b68f4e491ull, 0xe235e25b662c9fd0ull, 0xca3055308a3d7d21ull, 0x6a80a9ab63bbde8bull, 0x53893b3f595525a3ull,
    0x753f49c12118e730ull, 0xd712647eb1687587ull, 0x8d6ce464a558e88full, 0x21f4a4f088ae0d7aull, 0xcce960b295cd2b9eull, 0x1c1c2cc9c26698d6ull,
    0x17931d935e924198ull, 0xe68dfd4eec092d16ull, 0x0ec8ba36dbf118eeull, 0xc692e2d7b961d5e8ull, 0x6f66f2a40543d232ull, 0xd94910ee904a163aull,
    0x1664947ce130db43ull, 0x614f017f72794c26ull, 0xc7cb9637bc0b5ae8ull, 0x48eb2c247cf5414full, 0xe54086d2bfb7df9aull, 0xe4264a3e27d803ffull,
    0x59637cd2457280d5ull, 0xcf9acffefc88a005ull, 0x42ad02e5c3b4a06eull, 0x5efded7f16e3f5c5ull, 0xf66da541a19a73f1ull, 0xb0ca27d7048d45f0ull,
    0x6d3003b2d69f60e4ull, 0x87292a5e0094b160ull, 0xe9ab1fc040f93772ull, 0xe291b50245550418ull, 0xd2cf83b73389d648ull, 0x36695542e0d16436ull,
    0x8d7a6c048b4df525ull, 0x6e18282065e3b07bull, 0x4a376ac38b191c2eull, 0xc179f7cafb0324dfull, 0x72b9dd46a196ccd3ull, 0x0ddba99c93fcad4aull,
    0xde07d1c80abf90a2ull, 0xc2dca40db67e0eadull, 0x8b8d805c7787b50bull, 0xfc87475a0b5ddb9full, 0x29bf5809498e1750ull, 0x71f74385d788ec00ull,
    0x340716c3c4332a4cull, 0xe2abc96b7063c357ull, 0xb9c6589989d670e2ull, 0x73ce69dd69cf236dull, 0x48b3fb660c058de6ull, 0x5369c9883fbd1a43ull,
    0x91242be814872057ull, 0x71e6e3ea06c3d9bdull, 0xecc62276adfb7f62ull, 0x43463d21e71b1138ull, 0x73dd69392f7aa8e9ull, 0x01d353d0ef2d8f31ull,
    0xbbe30caead47aaf0ull, 0xec8db2431b5e54f9ull, 0xa3b0f24b8f253ff3ull, 0x23df1a0aa22c5f9cull, 0x3a3efe913343b7dcull, 0x0b7511a6f3c250bdull,
    0x2f1044d339667ddbull, 0x7c47259cbb713389ull, 0x04515e0ff2a15ae8ull, 0x0d2c7c1438887fb7ull, 0x2ddfa7f3de88de66ull, 0xe3cc0c8a963e0325ull,
    0xd0fd55414b8ee1beull, 0x311a276f89f90bc5ull, 0x393382dcee3fdcc8ull, 0x3a62d73f09fee70full, 0xde954d0fc89f10caull, 0x6edb765ff319e5b9ull,
    0x6755c4be81d8d458ull, 0x3f9688a56b1f07d9ull, 0xe7dd7f6a814a5bc7ull, 0xa97124b586f134c6ull, 0x2b3f0c1eed27de33ull, 0xa6ad6d78b912d653ull,
    0xd6629791af6a2478ull, 0xae40f4dc8041c0fbull, 0x7ad3b802fb77f61bull, 0xdbf00015a51241ccull, 0xc4ef604a3c3577f7ull, 0xec35546486bbcf45ull,
    0x958753c92e0b724aull, 0x141514cd8b65ca60ull, 0x29fb3158ea962035ull, 0xbb4ad7d60729fed0ull, 0x9f7435465e077e1cull, 0xeecccd51b1d6e613ull,
    0xf7de1ac3e9037acdull, 0x7314755c93a3c30eull, 0xa82f389cda942993ull, 0xe0cd001009748440ull, 0x224e6f977c6a6eb9ull, 0xb1b9be8024339719ull,
    0xf67b9cb03a2ec166ull, 0x396f30b988f6e32dull, 0x2fc42ce87cced12dull, 0x497c2bd23981b413ull, 0x92e082c76e971b53ull, 0x2252460acc3c2b2aull,
    0xc14f8d752ae4c914ull, 0x8195d7485822f06cull, 0xde704dd8883a39c2ull, 0xeabeed3a81ad488cull, 0x31c68ca37b81083dull, 0x17e9ec63c759296full,
    0x6dbbc187b3e320b8ull, 0x19123605741dd775ull, 0x964ffcf3fbad0bfeull, 0x6c4f21d958f7b04bull, 0xf888485607ef46caull, 0x3baecd737bd524ddull,
    0xef92152e42e12d7cull, 0x3e50019fc639e882ull, 0x72638cdc7d33f177ull, 0x7104cda719034efdull, 0x0143c50dedca915cull, 0x943516475659d768ull,
    0xd64a5ae6b30db5c6ull, 0x4f252b5d6a3015f4ull, 0x13fda73c6aaba2a9ull, 0x0c87238b1600b19eull, 0x65271f1eb3e426c3ull, 0x7093cf8ffebe93a8ull,
    0x523283696a77fcb5ull, 0x56301ed56bf33264ull, 0xf93ed04499b2c6c3ull, 0x51f6022186233cd7ull, 0xa5a18b8fa670f4ceull, 0xefd79f8f12b4d3bcull,
    0x822093f4bdb98b23ull, 0x25a7f047792c90e5ull, 0xe34b4f818c243acaull, 0xce8213ec31e1cfc6ull, 0x6e05490640a9d4aeull, 0x326d2345a289114cull,
    0x69845c55816533aaull, 0xdbf80faf145d22ecull, 0x021d40dd7fd9062eull, 0x57aca69a5a3f4321ull, 0x34cba29e27893020ull, 0xc2ffede8b67722faull,
    0xa5cc5a98d3ac00daull, 0x420575bad755037aull, 0xa4803563d99785ffull, 0x1a44690175afc03dull, 0x7de6303099453880ull, 0xf72ef7fe4cac6d21ull,
    0x285ad38bf5c6a4d2ull, 0xb7f6c7eb4cc1eb70ull, 0xeb26d339636fd18eull, 0x240d4f06d6aa67e5ull, 0xfe2c28f62bb8531full, 0x108442a60e1d5235ull,
    0xc7d5d79912bf6480ull, 0x5a0d795708166daeull, 0x2ef57b5bc8f18931ull, 0xf14f1b34bf4947baull, 0x8a59d895e8076047ull, 0x83440ec7c2b0d878ull,
    0x609d446731398657ull, 0x7fb4cbd13500d30full, 0x691440c01cc32a5eull, 0x8778008d3651c381ull, 0xc0c7bfa87ec57e1eull, 0x11689e9b46677259ull,
    0x5bc11eb9f7d8be18ull, 0x0b19dd6640a47af0ull, 0xf4db2a058939ee03ull, 0x0883df968570e616ull, 0xdec034bbf37e2ae9ull, 0x5fca611dba5fa4d4ull,
    0xc49f2f9270819d57ull, 0x7da3f20fe320067aull, 0xb9a90c0e2306286dull, 0x056e80c163f5d498ull, 0xdd528125c70f9e2bull, 0xde910261d04283f9ull,
    0x643e8bbd055d5866ull, 0x189da3166e28e253ull, 0xb1723fdafc617ac0ull, 0x926f0926ca47e37dull, 0x47e9b6381ac71f07ull, 0x61dff7a087070aaeull,
    0xdf0123aa257f0425ull, 0x5b6d60485e162c6cull, 0xaa49a462ed7ee5ebull, 0x1010c558f6a3f6ceull, 0x11a9109989019bc8ull, 0xa820a4dbade2cc86ull,
    0x7b6bdb8ef7cd667full, 0xbf231278303a79e6ull, 0xc4b04e59c43c1774ull, 0x528654c648fead74ull, 0x9bdd2902b5f0d3b7ull, 0x2f70bbc5e8479204ull,
    0xc8c499c4d6c68b87ull, 0x49ce3e4508f475d9ull, 0x8bfe002c12697075ull, 0xc407df52ba3070b1ull, 0xa6079d3112f9f173ull, 0x6f25dfeab4a39c0dull,
    0x4c9ab3b68832cfabull, 0x24bdc061a37111dfull, 0xaf68e5159cfc5606ull, 0xc60897eec27bd0eeull, 0xbbe7fc42e72fafaaull, 0x1a575ed10db30af5ull,
    0x1425e886989396c7ull, 0xd6a016b53bfd9e4eull, 0xd763d00924294a57ull, 0xe40ed46ee950ee1cull, 0xa65f7ce0ad333757ull, 0x06ac640d2b5b9facull,
    0xa9b42e8f0c65286aull, 0x3de6eb16a73788e9ull, 0xbd0225f5076bf1e9ull, 0x460a6a03796efb1full, 0x4e2edfbe706cc9faull, 0xd8aa7a7e59c6d0c0ull,
    0xa21a67652d548551ull, 0x88ead774ec575452ull, 0xde5a3801c7715a7eull, 0x4a45242eefe41ba8ull, 0xbe28ac294a4390feull, 0x849bd601e60ba195ull,
    0xa5c0734b33f9ad11ull, 0x32e7a44a432da2f8ull, 0xa7e132bf48a2dd1full, 0xc148dce415fa3ca2ull, 0xaac54b6ab61357b9ull, 0x2f5f9c6d9b8bd4ccull,
    0x90e1e5c88d012f53ull, 0xcae48fd07bd9cbb6ull, 0xb474fdd30ba0a7cdull, 0x841d09304cb20de0ull, 0x9787834550d4b447ull, 0x8f2eb6f32d1f17a5ull,
    0x9d8b6c0ffeeda54eull, 0xc8bbc6287b8d48ebull, 0xf3e85f3f230f2a04ull, 0x123a9e6bae8c9f51ull, 0xe3e6316fce3e10e7ull, 0x81334b2bde534e84ull,
    0x557b422a2ef189bdull, 0x3edd8c6d06a720bdull, 0x31a9fd5809325efcull, 0xf35b1db68ee07414ull, 0x812fd995f976d12aull, 0xc0a3c96a056b8ef9ull,
    0x36fdf63c65a55387ull, 0x63f02c312adea972ull, 0x2fb81f484f337e0bull, 0xd7e655232d882ef5ull, 0x46c62f7807fab3b0ull, 0x23c6472e83d4fffaull,
    0x9b90de0220d32419ull, 0xf9fcabaa2a7ddefdull, 0x5b49707cb71c8e99ull, 0x77d547626ab59f5cull, 0x5b1513c3979abc16ull, 0xb17ef8fababad220ull,
    0x669f4d40b03e3ecfull, 0x787c87745105ef83ull, 0x866a49d102f33660ull, 0x2f745f32210c4349ull, 0xe246e85441ca36bfull, 0xaaaaef6bab3afdb4ull,
    0x35b8f493c6ecd97eull, 0xaaee7565e4740d20ull, 0xefeed95b6b4244a0ull, 0x039ce1aa2bebf57aull, 0x2ad26e6613137525ull, 0xe8fcf412015145afull,
    0x2bf1b346664f950eull, 0xc3c2559a65762f51ull, 0x7588539ffcf6cc0eull, 0x3cb202a66614a4efull, 0x805d34d7d4b5e657ull, 0x6869a90111e74bb1ull,
    0x4872bb07d5102dc4ull, 0x8e3ebebf1f115ad3ull, 0xcfdece7d331d4202ull, 0x5a3a04749aaf4413ull, 0xafed026721dc6759ull, 0xc76e804cc22652d4ull,
    0xf836347cda85aa6dull, 0xb8ccb7b94a8192ecull, 0x289cc418b03cd875ull, 0x40833ef9d077d19eull, 0xd57464e11e83fcaeull, 0xc9f238f773c5ba11ull,
    0x8889a6b34b960423ull, 0x4dddea2bbc77292cull, 0x848c8424f844b255ull, 0x919aa419f851ac23ull, 0x3c3a2f86115dd648ull, 0x3a5f6c1c39354a7dull,
    0xfcb17bc01afd6b90ull, 0x7f3114ff6fca3a92ull, 0x443b46cb9455808aull, 0xc2fe63c569111e6dull, 0x5c3345c1536bcb52ull, 0x3305c08614c18f62ull,
    0x2bb3b59035c59c8bull, 0xa81723eacee469f7ull, 0x9da7448ffa2a37cfull, 0x38090f57e7b4c0f3ull, 0xe6f6e88177f9edb5ull, 0x9c06466c231cb7c3ull,
    0x7b1e5e4fa0510521ull, 0xd2a1fc9242d407daull, 0x3e57925aac3d6101ull, 0xc1ec3ea1a72b2adaull, 0xe127a05a5cc70201ull, 0x195a080b844d7bf0ull,
    0xcb3fd45e080cea88ull, 0xd981035f03137509ull, 0xf64d0a34c764ba37ull, 0x19f4471bef56bb5bull, 0xeff509fb3531f8dbull, 0x5da1191ac50d3fa9ull,
    0x4f990246b6d7d9efull, 0xdd8b32e7ff8cc375ull, 0x734f1c5f094ecd24ull, 0x9bf2bc14cb5f433bull, 0xb3dae798776bf5faull, 0xdb70ef16f00a8c7bull,
    0xfa92b4e5750c42dfull, 0x22a8674da368c9eeull, 0x669238611c326174ull, 0x77567230e048d6e9ull,
    // 录制于 68d97796 之后：content-96000-512（96 kHz 补充）、no-device-echo、
    // projected-freeze-48000-512（投影有效时的受理冻结判定）。
    0x5ac5f9fad7e27ac6ull, 0x913dd83588942060ull, 0xd6932507dc5dbec7ull, 0x8fdadf6b12f0a7edull, 0x7b2936ae7cf31ef4ull, 0x4ee7b3a6a4344e48ull,
    0xfb3e727c28deae04ull, 0x6e9af6803ceb96d2ull, 0xca65101ca90617caull, 0xae4e1ff2d9e6fc54ull, 0xe2c33cd7bd54835eull, 0xada5d60508ddea11ull,
    0x3df9ceb6c2c7832cull, 0x70c9c768786ad9feull, 0xcabf546dbbd8befeull, 0xa1b615831f53526full, 0xfccba76752bce9ebull, 0xe0cf2a950f945efcull,
    0xd67add7a640d35a3ull, 0x67693ba77cc35303ull, 0x41cc8b29fbe8ed43ull, 0x8e69b1d78514e387ull, 0x8229e65e46aad7fdull, 0x258692dae5aeb151ull,
    0x1c8e868eef8d5ad9ull, 0xfed337c68e9614e4ull, 0xef91ddb8d60d6544ull, 0xbf87e0943470e30aull, 0x5a29f29ffe62ec7eull, 0x02bad55cd42cf252ull,
    0x41d33b49b5e6d53aull, 0x32a48b6680467c03ull, 0xad6c9e8e869151cfull, 0xe69e62e08bc60259ull, 0xf224e4dbb0c1f863ull, 0x052a0248310bae27ull,
    0xeddd84f961fdd20bull, 0xce888bb0c6fd13b8ull, 0x1b707cfb02b1a9e5ull, 0xafe52909be884722ull, 0x7ad1beccb54795ffull, 0xb1217b6620b50467ull,
    0xbcc032d8a8e5571dull, 0x49e1757527b1249bull, 0xc7668280ca253786ull, 0x6c5531d8ecb7fe10ull, 0xc21519672fbb1b54ull, 0x4aad969d3a9e163eull,
    0x5d85483fc55464f3ull, 0x6b20d09e15b1a59cull, 0x142f00ac8688e9beull, 0xc1601cc33ad6528full, 0x402302d582a26372ull, 0x987e27c6349a41b7ull,
    0xbdf893a5058f086dull, 0x5d4529277e174813ull, 0xcb2671b63d2a1a22ull, 0x12fbd1221dbc4a7bull, 0x46feca489d835fceull, 0x3fb9f9ad03d71674ull,
    0xd3e074b3ec05b55full, 0x44e03f35f2836e5aull, 0x0c6ced4fdf9ebbb4ull, 0xf17eccd10cb732e8ull, 0xf5bfd93d24152473ull, 0xdb5abb19909ee8a2ull,
    0x5661d2429cfe94abull, 0xc1f491e0aa8bddbcull, 0x6f936c4274c85b46ull, 0x7969ae554988e0f7ull, 0xd4da1b606f9b9978ull, 0x32964a8b6acec4b3ull,
    0x2ab1fc91ddc5e449ull, 0xd65c82f323370deaull, 0x284563e66040d9daull, 0x49ab866d41eb6d14ull, 0x864da6017aa6580aull, 0xc7eff245bce7c4d3ull,
    0xd426d6f3b89169fdull, 0x15f6901827796649ull, 0xa1c831e77070d3acull, 0xdd6479a76a450b56ull, 0xfeb38c95c712a780ull, 0x5e16b44bc5da2d62ull,
    0x4bca41e21bfd15baull, 0x551fb3d33ba9a8e5ull, 0x62e2de634adc0633ull, 0x66531a030d5443f6ull, 0xde6c9c08ce07c057ull, 0x96e6602b1e84093full,
    0xb68d0add14637e67ull, 0xf4782e05ccb5424cull, 0x62990111e06f47aeull, 0x6eb76581b9a40dc3ull, 0xfe4fcaca34c368e8ull, 0xbaf5406af5e44e00ull,
};
constexpr size_t kPinnedBlockHashCount = sizeof(kPinnedBlockHashes) / sizeof(kPinnedBlockHashes[0]);

std::string firstDifferingLine(const std::string& lhs, const std::string& rhs)
{
    size_t left = 0;
    size_t right = 0;
    int line = 0;
    while (left < lhs.size() && right < rhs.size()) {
        const size_t leftEnd = lhs.find('\n', left);
        const size_t rightEnd = rhs.find('\n', right);
        const std::string leftLine = lhs.substr(left, leftEnd == std::string::npos ? std::string::npos : leftEnd - left);
        const std::string rightLine = rhs.substr(right, rightEnd == std::string::npos ? std::string::npos : rightEnd - right);
        if (leftLine != rightLine)
            return "line " + std::to_string(line) + "\n  run1: " + leftLine + "\n  run2: " + rightLine;
        left = leftEnd == std::string::npos ? lhs.size() : leftEnd + 1;
        right = rightEnd == std::string::npos ? rhs.size() : rightEnd + 1;
        ++line;
    }
    if (left < lhs.size() || right < rhs.size())
        return "runs differ in trailing lines";
    return "";
}

void compareAgainstPinned(const RunLog& run)
{
    if (run.hashes.size() != kPinnedBlockHashCount) {
        fail("基线块数变化: expected " + std::to_string(kPinnedBlockHashCount)
             + " actual " + std::to_string(run.hashes.size()));
        return;
    }
    if (run.scenes.size() != sizeof(kPinnedScenes) / sizeof(kPinnedScenes[0])) {
        fail("基线场景数变化: expected "
             + std::to_string(sizeof(kPinnedScenes) / sizeof(kPinnedScenes[0]))
             + " actual " + std::to_string(run.scenes.size()));
        return;
    }
    for (size_t sceneIndex = 0; sceneIndex < run.scenes.size(); ++sceneIndex) {
        const auto& scene = run.scenes[sceneIndex];
        const auto& pinned = kPinnedScenes[sceneIndex];
        if (scene.name != pinned.name) {
            fail("基线场景名变化: expected " + std::string(pinned.name) + " actual " + scene.name);
            continue;
        }
        if (scene.blockCount != pinned.blockCount) {
            fail("基线场景块数变化 [" + scene.name + "]: expected "
                 + std::to_string(pinned.blockCount) + " actual "
                 + std::to_string(scene.blockCount));
            continue;
        }
        for (size_t block = 0; block < static_cast<size_t>(scene.blockCount); ++block) {
            const size_t index = scene.firstHash + block;
            if (run.hashes[index] != kPinnedBlockHashes[index])
                fail("基线块哈希变化 [" + scene.name + "] b=" + std::to_string(block)
                     + " 实际行: " + run.lines[index]);
        }
    }
}

void printSceneSummary(const RunLog& run)
{
    for (const auto& scene : run.scenes) {
        uint64_t digest = 1469598103934665603ull;
        for (size_t block = 0; block < static_cast<size_t>(scene.blockCount); ++block) {
            const auto& line = run.lines[scene.firstHash + block];
            digest = fnv1a(reinterpret_cast<const unsigned char*>(line.data()), line.size(), digest);
            digest = fnv1a(reinterpret_cast<const unsigned char*>("\n"), 1, digest);
        }
        std::cout << "scene=" << scene.name << " blocks=" << scene.blockCount
                  << " fnv=" << hex16(digest) << '\n';
    }
    std::cout << "dump lines=" << run.lines.size() << " fnv="
              << hex16(fnv1a(reinterpret_cast<const unsigned char*>(run.dump.data()),
                             run.dump.size())) << '\n';
}

void printPinnedConstants(const RunLog& run)
{
    std::cout << "// ---- 基线常量（Recording 于 2026-11-30，基线 f21d4110） ----\n";
    std::cout << "constexpr PinnedScene kPinnedScenes[] = {\n";
    for (const auto& scene : run.scenes)
        std::cout << "    { \"" << scene.name << "\", " << scene.blockCount << " },\n";
    std::cout << "};\nconstexpr uint64_t kPinnedBlockHashes[] = {\n";
    for (size_t i = 0; i < run.hashes.size(); ++i) {
        if (i % 6 == 0)
            std::cout << "    ";
        std::cout << "0x" << hex16(run.hashes[i]) << "ull,";
        std::cout << ((i % 6 == 5 || i + 1 == run.hashes.size()) ? "\n" : " ");
    }
    std::cout << "};\n";
}

} // namespace

int main(int argc, char** argv)
{
    const bool record = argc > 1 && std::strcmp(argv[1], "--record") == 0;

    const RunLog first = runBaseline();
    const RunLog second = runBaseline();

    std::cout << first.dump;
    printSceneSummary(first);

    // 同一基线独立重放两次：图像/采样/产品字段逐项一致。
    if (first.dump != second.dump)
        fail(std::string("两次独立重放 dump 不一致: ") + firstDifferingLine(first.dump, second.dump));

    if (record)
        printPinnedConstants(first);
    else
        compareAgainstPinned(first);

    if (gFailures != 0) {
        std::cerr << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "OK\n";
    return 0;
}
