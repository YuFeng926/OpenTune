// PianoKeyAudition::loadSamples 的起音定位契约：
// 1. 每个可点击键（C1–C8，MIDI 24–108）的播放起点落在真实击键起音（5 ms RMS 窗、1 ms 跳，
//    首次连续 3 窗超过 −30 dBFS）之前 0–20 ms：跳过前导的直流/淡入，又不切掉击键瞬态；
// 2. 按下任意可点击键后，第一个音频块（4096 样本 ≈ 93 ms）内就能听到击键声；
// 3. 全零样本（22/23）的起音保持 0；
// 4. 旧的固定阈值 |x| > 0.005 规则原样保留在本文件作为旧行为基线，逐键核对它确实让
//    46 个键的起点早于起音 ≥ 20 ms（起点落在前导段）。

#include "Utils/PianoKeyAudition.h"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace OpenTune;

#include "TestAssert.h"

namespace OpenTune {
struct PianoKeyAuditionTestAccess
{
    static const juce::AudioBuffer<float>& pcm(const PianoKeyAudition& audition, int midi)
    {
        return audition.samples_[static_cast<size_t>(midi - PianoKeyAudition::kMidiMin)].pcm;
    }

    static double sourceSampleRate(const PianoKeyAudition& audition, int midi)
    {
        return audition.samples_[static_cast<size_t>(midi - PianoKeyAudition::kMidiMin)].sourceSampleRate;
    }

    static int onsetSample(const PianoKeyAudition& audition, int midi)
    {
        return audition.samples_[static_cast<size_t>(midi - PianoKeyAudition::kMidiMin)].onsetSample;
    }
};
} // namespace OpenTune

namespace {
constexpr double kOutputSampleRate = 44100.0;
constexpr int kBlockSamples = 4096;
constexpr double kAttackToleranceSeconds = 0.020;
constexpr double kLegacyDelaySeconds = 0.020;
constexpr int kFirstClickableMidi = 24;  // 键盘 C1–C8（PianoRollComponent 的 minMidi_）

// 离线分析量出的 46 个延迟键（改动前起点落在前导段、按下后要等 ≥20 ms 才听到击键声）。
constexpr int kDocumentedDelayedKeys[] = {
    24, 25, 26, 27, 28, 29, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 42, 43, 45, 46, 47, 48, 49,
    50, 51, 53, 55, 56, 57, 58, 59, 60, 61, 63, 65, 67, 69, 70, 80, 81, 102, 104, 105, 106, 107, 108
};

bool isDocumentedDelayedKey(int midi)
{
    for (int key : kDocumentedDelayedKeys)
        if (key == midi)
            return true;
    return false;
}

// 与离线分析相同的起音定义：5 ms 窗、1 ms 跳的 RMS，首次连续 3 窗超过 −30 dBFS 的窗口起点。
int attackSample(const juce::AudioBuffer<float>& pcm, double sampleRate)
{
    const float* d = pcm.getReadPointer(0);
    const int len = pcm.getNumSamples();
    const int window = static_cast<int>(0.005 * sampleRate);
    const int hop = static_cast<int>(0.001 * sampleRate);
    const double threshold = std::pow(10.0, -30.0 / 20.0);

    std::vector<char> above;
    above.reserve(static_cast<size_t>(len / hop + 1));
    for (int start = 0; start + window <= len; start += hop)
    {
        double sum = 0.0;
        for (int i = 0; i < window; ++i)
            sum += static_cast<double>(d[start + i]) * d[start + i];
        above.push_back(std::sqrt(sum / window) > threshold ? 1 : 0);
    }

    for (size_t w = 0; w + 2 < above.size(); ++w)
        if (above[w] && above[w + 1] && above[w + 2])
            return static_cast<int>(w) * hop;

    return -1;
}

// 旧实现（loadSamples 改动前的 onset 判定），原样保留作旧行为基线。
int legacyOnsetSample(const juce::AudioBuffer<float>& pcm)
{
    const float* d = pcm.getReadPointer(0);
    const int len = pcm.getNumSamples();
    int onsetSample = 0;
    for (int s = 0; s < len; ++s)
    {
        if (std::fabs(d[s]) > 0.005f)
        {
            onsetSample = s;
            break;
        }
    }
    return onsetSample;
}
} // namespace

int main()
{
    PianoKeyAudition audition;
    audition.loadSamples();

    // 1. 新规则：85 个可点击键的起点都在起音之前 0–20 ms。
    for (int midi = kFirstClickableMidi; midi <= 108; ++midi)
    {
        const auto& pcm = PianoKeyAuditionTestAccess::pcm(audition, midi);
        const double sourceRate = PianoKeyAuditionTestAccess::sourceSampleRate(audition, midi);
        const int onset = PianoKeyAuditionTestAccess::onsetSample(audition, midi);
        const int attack = attackSample(pcm, sourceRate);
        const int tolerance = juce::roundToInt(kAttackToleranceSeconds * sourceRate);

        char message[192];
        std::snprintf(message, sizeof(message),
                      "key %d: onset %d must land 0-%d samples before attack %d (delta %d)",
                      midi, onset, tolerance, attack, attack - onset);
        check(attack >= 0 && onset >= 0 && onset <= attack && (attack - onset) <= tolerance, message);
    }

    // 2. 用户可见行为：按下任意可点击键，第一个音频块内就有击键声。
    juce::AudioBuffer<float> output(1, kBlockSamples);
    for (int midi = kFirstClickableMidi; midi <= 108; ++midi)
    {
        output.clear();
        audition.noteOn(midi);
        audition.mixIntoBuffer(output, kBlockSamples, kOutputSampleRate);
        const float blockPeak = output.getMagnitude(0, 0, kBlockSamples);

        char message[160];
        std::snprintf(message, sizeof(message),
                      "key %d: first block after noteOn must contain the attack (peak %.4f)",
                      midi, blockPeak);
        check(blockPeak > 0.1f, message);

        // 走完 50 ms 释放，让 Voice 回到空闲，避免上一键的尾音进入下一键的判定。
        audition.noteOff(midi);
        output.clear();
        audition.mixIntoBuffer(output, kBlockSamples, kOutputSampleRate);
    }

    // 3. 全零样本：峰值为 0，起点保持 0。
    for (int midi : { 22, 23 })
    {
        const auto& pcm = PianoKeyAuditionTestAccess::pcm(audition, midi);
        const int onset = PianoKeyAuditionTestAccess::onsetSample(audition, midi);

        char message[128];
        std::snprintf(message, sizeof(message), "key %d: zero PCM must keep onset 0 (onset %d)", midi, onset);
        check(pcm.getMagnitude(0, 0, pcm.getNumSamples()) == 0.0f && onset == 0, message);
    }

    // 4. 旧规则基线：它把这 46 个键的起点放在起音前 ≥20 ms，其余 39 个可点击键不到 20 ms。
    for (int midi = kFirstClickableMidi; midi <= 108; ++midi)
    {
        const auto& pcm = PianoKeyAuditionTestAccess::pcm(audition, midi);
        const double sourceRate = PianoKeyAuditionTestAccess::sourceSampleRate(audition, midi);
        const int attack = attackSample(pcm, sourceRate);
        const int legacyOnset = legacyOnsetSample(pcm);
        const int legacyLead = attack - legacyOnset;
        const int legacyDelayThreshold = juce::roundToInt(kLegacyDelaySeconds * sourceRate);
        const bool documentedDelayed = isDocumentedDelayedKey(midi);

        char message[192];
        std::snprintf(message, sizeof(message),
                      "key %d: legacy onset %d leads attack %d by %d samples (documented delayed: %s)",
                      midi, legacyOnset, attack, legacyLead, documentedDelayed ? "yes" : "no");
        check(documentedDelayed == (legacyLead >= legacyDelayThreshold), message);
    }

    if (failures != 0)
    {
        std::fprintf(stderr, "PianoKeyAuditionTests: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("PianoKeyAuditionTests passed.");
    return 0;
}
