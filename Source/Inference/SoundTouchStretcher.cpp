#include "SoundTouchStretcher.h"

#include <TDStretch.h>

#include "../Utils/AppLogger.h"
#include "../Utils/TimeCoordinate.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace OpenTune {

namespace {

// TDStretch settings chosen per spec §"WSOLA 引擎配置".
// Vocal-friendly defaults: automatic sequence length, QUICKSEEK off (quality),
// SEEKWINDOW=25ms / OVERLAP=8ms.
constexpr int  kAutoSequenceMs  = 0;
constexpr int  kSeekWindowMs    = 25;
constexpr int  kOverlapMs       = 8;
constexpr bool kEnableQuickSeek = false;

// Sample-positional tolerance for "is at segment boundary" checks (1 render sample).
constexpr double kBoundaryEpsilonSeconds = TimeCoordinate::kSecondsPerRenderSample;

} // namespace

// ---------------------------------------------------------------------------
// TempoSchedule helpers
// ---------------------------------------------------------------------------

size_t SoundTouchStretcher::TempoSchedule::findSegmentIndex(double sourceSeconds) const noexcept
{
    if (anchors.size() < 2) return 0;
    // Last anchor's segment index = anchors.size() - 2 (segment between i and i+1).
    for (size_t i = 0; i + 1 < anchors.size(); ++i) {
        if (sourceSeconds < anchors[i + 1].sourceSeconds - kBoundaryEpsilonSeconds) {
            return i;
        }
    }
    return anchors.size() - 2;   // beyond last → last segment
}

double SoundTouchStretcher::TempoSchedule::soundTouchTempoAt(double sourceSeconds) const noexcept
{
    if (anchors.size() < 2) return 1.0;
    const size_t i = findSegmentIndex(sourceSeconds);
    const double dSrc = anchors[i + 1].sourceSeconds - anchors[i].sourceSeconds;
    const double dOut = anchors[i + 1].outputSeconds - anchors[i].outputSeconds;
    if (dSrc <= 0.0 || dOut <= 0.0) return 1.0;
    const double ratio = dOut / dSrc;
    return 1.0 / ratio;          // TDStretch tempo semantics: tempo > 1 = faster
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

SoundTouchStretcher::SoundTouchStretcher(double sampleRate, int channels)
    : sampleRate_(sampleRate), channels_(channels)
{
    impl_.reset(soundtouch::TDStretch::newInstance());
    impl_->setChannels(channels);
    impl_->setParameters(static_cast<int>(sampleRate), kAutoSequenceMs,
                         kSeekWindowMs, kOverlapMs);
    impl_->enableQuickSeek(kEnableQuickSeek);

    // At tempo >= 2 the auto sequence settings are clamped, so tempo 2
    // exposes the fixed batch length and sampleReq overhead. The engine keeps
    // its 32-bit skip and sampleReq in range only when the rounded skip plus
    // that overhead fits. Reachable input per tempo segment is bounded in
    // beginRebuild(); the input FIFO capacity follows from that bound.
    impl_->setTempo(2.0);
    outputBatchSize_ = impl_->getOutputBatchSize();
    const int skipAtTwo = impl_->getInputSampleReq();
    const int overheadAtTwo = impl_->getLatency() - skipAtTwo;
    const size_t bytesPerFrame = static_cast<size_t>(channels_) * sizeof(float);
    if (outputBatchSize_ > 0 && overheadAtTwo >= 0 && bytesPerFrame > 0) {
        fifoFrames_ =
            (static_cast<uint64_t>(std::numeric_limits<unsigned int>::max()) - 4095u)
            / static_cast<uint64_t>(bytesPerFrame);
        maxInputSkip_ =
            static_cast<int64_t>(std::numeric_limits<int>::max()) - overheadAtTwo - 1;
        if (maxInputSkip_ < 1)
            maxInputSkip_ = 0;
    }
    impl_->setTempo(1.0);    // initial tempo; updated per-segment in push()

    AppLogger::log(juce::String("[SoundTouchStretcher] Created (sr=")
                   + juce::String(sampleRate) + " ch=" + juce::String(channels)
                   + " engine=TDStretch settings=AUTO_SEQ+QUICKSEEK[0]+SEEKWIN["
                   + juce::String(kSeekWindowMs) + "ms]+OVERLAP["
                   + juce::String(kOverlapMs) + "ms])");
}

SoundTouchStretcher::~SoundTouchStretcher() = default;

// ---------------------------------------------------------------------------
// TempoSchedule build
// ---------------------------------------------------------------------------

SoundTouchStretcher::TempoSchedule
SoundTouchStretcher::buildTempoScheduleFromTimeGrid(const TimeGridSnapshot& grid) const
{
    TempoSchedule schedule;
    schedule.anchors.reserve(grid.handles().size());
    for (const auto& h : grid.handles()) {
        schedule.anchors.push_back({h.source_seconds, h.output_seconds});
    }
    if (!schedule.anchors.empty()) {
        schedule.totalOutputSeconds = schedule.anchors.back().outputSeconds;
    }
    schedule.identity = grid.isIdentity();
    return schedule;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool SoundTouchStretcher::beginRebuild(const TempoSchedule& schedule)
{
    if (impl_ == nullptr) return false;
    if (!(sampleRate_ > 0.0) || !std::isfinite(sampleRate_)
        || sampleRate_ > static_cast<double>(std::numeric_limits<int>::max())
        || channels_ <= 0
        || !(schedule.totalOutputSeconds >= 0.0)
        || !std::isfinite(schedule.totalOutputSeconds))
        return false;

    const double expectedExact = schedule.totalOutputSeconds * sampleRate_;
    if (!std::isfinite(expectedExact) || expectedExact >= 9223372036854775808.0)
        return false;
    const int64_t expectedOutput =
        TimeCoordinate::secondsToSamplesNearest(schedule.totalOutputSeconds, sampleRate_);
    if (expectedOutput < 0)
        return false;

    if (!schedule.identity && schedule.anchors.size() >= 2) {
        std::unique_ptr<soundtouch::TDStretch> probe(
            soundtouch::TDStretch::newInstance());
        probe->setChannels(channels_);
        probe->setParameters(static_cast<int>(sampleRate_), kAutoSequenceMs,
                             kSeekWindowMs, kOverlapMs);
        probe->enableQuickSeek(kEnableQuickSeek);

        int64_t segmentStartSample = 0;
        int64_t maxCarry = 0;
        const auto saturatingAdd = [](int64_t lhs, int64_t rhs) noexcept {
            const int64_t limit = (std::numeric_limits<int64_t>::max)();
            return rhs > limit - lhs ? limit : lhs + rhs;
        };
        for (size_t i = 0; i + 1 < schedule.anchors.size(); ++i) {
            const double sourceSpan =
                schedule.anchors[i + 1].sourceSeconds - schedule.anchors[i].sourceSeconds;
            const double outputSpan =
                schedule.anchors[i + 1].outputSeconds - schedule.anchors[i].outputSeconds;
            if (!(sourceSpan > 0.0) || !(outputSpan > 0.0)) {
                AppLogger::warn("[SoundTouchStretcher] invalid tempo segment");
                return false;
            }

            // The push path ends each non-final tempo segment at the next
            // anchor, capping the frames it can receive for any input prefix.
            // The final segment also serves the zero-frame flush, whose feed is
            // unbounded until the expected output length is reached.
            const bool finalSegment = (i + 2 == schedule.anchors.size());
            int64_t segmentFrames = 0;
            int64_t nextSegmentStart = 0;
            if (!finalSegment) {
                const double remainingSourceSeconds =
                    schedule.anchors[i + 1].sourceSeconds
                    - TimeCoordinate::samplesToSeconds(segmentStartSample, sampleRate_);
                segmentFrames = TimeCoordinate::secondsToSamplesCeil(
                    remainingSourceSeconds, sampleRate_);
                if (segmentFrames < 1)
                    segmentFrames = 1;
                if (segmentFrames > (std::numeric_limits<int64_t>::max)() - segmentStartSample) {
                    AppLogger::warn("[SoundTouchStretcher] tempo segment source range overflow");
                    return false;
                }
                nextSegmentStart = segmentStartSample + segmentFrames;
            }

            const float engineTempo =
                static_cast<float>(1.0 / (outputSpan / sourceSpan));
            if (!std::isfinite(engineTempo) || !(engineTempo > 0.0f)) {
                AppLogger::warn("[SoundTouchStretcher] invalid engine tempo");
                return false;
            }

            // At tempo >= 2 the auto sequence is clamped, so this guard is
            // exact and keeps the engine's int skip conversion in range
            // before TDStretch::setTempo() evaluates it.
            if (static_cast<double>(engineTempo) >= 2.0) {
                const double roundedSkip =
                    std::floor(static_cast<double>(engineTempo) * outputBatchSize_ + 0.5);
                if (!std::isfinite(roundedSkip) || roundedSkip > static_cast<double>(maxInputSkip_)) {
                    AppLogger::warn("[SoundTouchStretcher] tempo segment outside TDStretch integer range");
                    return false;
                }
            }

            probe->setTempo(static_cast<double>(engineTempo));
            const int inputSampleReq = probe->getLatency();
            const int outputBatch = probe->getOutputBatchSize();
            const double nominalSkip =
                static_cast<double>(engineTempo) * static_cast<double>(outputBatch);
            if (inputSampleReq <= 0 || outputBatch <= 0
                || !(nominalSkip > 0.0) || !std::isfinite(nominalSkip)) {
                AppLogger::warn("[SoundTouchStretcher] tempo segment has invalid TDStretch geometry");
                return false;
            }

            // Residual lookahead after this segment is below its sampleReq;
            // the entering carry can be larger when tempo dropped. A bounded
            // put adds at most one block to either reachable state. TDStretch
            // only starts a batch while the input holds at least sampleReq, so
            // a put must consume maxPutInput - sampleReq + 1 frames before the
            // loop can stop. Each batch consumes at most ceil(nominalSkip),
            // with the fractional skip latch and the initial skip compensation
            // adding at most one more batch to the bound.
            const int64_t residualLimit = static_cast<int64_t>(inputSampleReq) - 1;
            const int64_t afterSegmentCarry = finalSegment
                ? residualLimit
                : std::min(residualLimit, saturatingAdd(maxCarry, segmentFrames));
            const int64_t maxResidual = std::max(maxCarry, afterSegmentCarry);
            const int64_t maxPutInput = saturatingAdd(maxResidual, kPushBlockFrames);
            if (fifoFrames_ == 0
                || static_cast<uint64_t>(maxPutInput) > fifoFrames_) {
                AppLogger::warn("[SoundTouchStretcher] tempo segment cannot fit TDStretch FIFO");
                return false;
            }
            double maxBatches = 0.0;
            if (maxPutInput >= inputSampleReq) {
                const int64_t mustConsume =
                    maxPutInput - static_cast<int64_t>(inputSampleReq) + 1;
                maxBatches =
                    std::ceil(static_cast<double>(mustConsume) / nominalSkip) + 1.0;
            }
            const double outputBound = maxBatches * static_cast<double>(outputBatch);
            if (!std::isfinite(outputBound)
                || outputBound > static_cast<double>(fifoFrames_)) {
                AppLogger::warn("[SoundTouchStretcher] tempo segment output exceeds TDStretch FIFO");
                return false;
            }
            maxCarry = afterSegmentCarry;
            segmentStartSample = nextSegmentStart;
        }
    }

    impl_->clear();
    impl_->setTempo(1.0);
    currentTempo_ = 1.0;
    std::vector<float>().swap(pendingOutput_);
    pendingOffsetFrames_ = 0;

    activeSchedule_ = schedule;
    totalPushedSamples_ = 0;
    totalPulledSamples_ = 0;
    expectedOutputSamples_ = static_cast<size_t>(expectedOutput);

    phase_ = Phase::Pushing;
    return true;
}

void SoundTouchStretcher::setTempoIfChanged(double newTempo)
{
    if (std::abs(newTempo - currentTempo_) < 1e-9) return;
    impl_->setTempo(static_cast<float>(newTempo));
    currentTempo_ = newTempo;
}

void SoundTouchStretcher::captureEngineOutput()
{
    if (impl_ == nullptr || channels_ <= 0)
        return;
    if (impl_->numSamples() == 0)
        return;

    const size_t frames = static_cast<size_t>(impl_->numSamples());
    const size_t oldFrames = pendingOutput_.size() / static_cast<size_t>(channels_);
    const size_t retainedFrames = oldFrames - pendingOffsetFrames_;
    const size_t accounted = totalPulledSamples_ + retainedFrames;
    const size_t needed = accounted < expectedOutputSamples_
        ? expectedOutputSamples_ - accounted : 0;
    const size_t keep = std::min(frames, needed);

    if (keep > 0) {
        pendingOutput_.resize(
            (oldFrames + keep) * static_cast<size_t>(channels_));
        float* destination = pendingOutput_.data()
            + oldFrames * static_cast<size_t>(channels_);
        impl_->receiveSamples(destination, static_cast<unsigned int>(keep));
    }

    const size_t discard = frames - keep;
    if (discard > 0)
        impl_->receiveSamples(static_cast<unsigned int>(discard));
}

void SoundTouchStretcher::push(const float* input, size_t numSamples, bool isLast)
{
    if (impl_ == nullptr || phase_ != Phase::Pushing) {
        AppLogger::warn(juce::String("[SoundTouchStretcher] push() called outside Pushing phase (phase=")
                        + juce::String(static_cast<int>(phase_)) + ")");
        return;
    }
    if (numSamples == 0 && !isLast) return;
    if (channels_ <= 0) return;

    const auto putBounded = [&](const float* samples, size_t frames) {
        while (frames > 0) {
            const size_t block = std::min(
                frames, static_cast<size_t>(kPushBlockFrames));
            impl_->putSamples(samples, static_cast<unsigned int>(block));
            captureEngineOutput();
            samples += block * static_cast<size_t>(channels_);
            frames -= block;
        }
    };

    // Identity schedule fast path: single tempo=1.0, no segment splitting.
    if (activeSchedule_.identity || activeSchedule_.anchors.size() < 2) {
        setTempoIfChanged(1.0);
        if (numSamples > 0) {
            putBounded(input, numSamples);
            totalPushedSamples_ += numSamples;
        }
    } else {
        // Walk through segments; if a single push spans a boundary, sub-split.
        // 输入位置在本次 push 内只由一个累计量给出：循环体里 totalPushedSamples_ 同步推进，
        // 再叠加 consumed 会把第二个子块的起点算成本块已消费长度。
        const int64_t pushStartSample = totalPushedSamples_;
        size_t consumed = 0;
        while (consumed < numSamples) {
            const double tSrcSec = TimeCoordinate::samplesToSeconds(
                pushStartSample + static_cast<int64_t>(consumed), sampleRate_);
            const size_t segIdx = activeSchedule_.findSegmentIndex(tSrcSec);
            const double segEndSrcSec = activeSchedule_.anchors[segIdx + 1].sourceSeconds;
            const size_t framesUntilSegEnd =
                static_cast<size_t>(std::max<double>(0.0,
                    static_cast<double>(TimeCoordinate::secondsToSamplesCeil(segEndSrcSec - tSrcSec, sampleRate_))));
            size_t pushCount = std::min(numSamples - consumed,
                                         std::max<size_t>(framesUntilSegEnd, 1));

            const double newTempo = activeSchedule_.soundTouchTempoAt(tSrcSec);
            setTempoIfChanged(newTempo);

            putBounded(input + consumed * static_cast<size_t>(channels_), pushCount);
            consumed += pushCount;
            totalPushedSamples_ += pushCount;
        }
    }

    if (isLast) {
        // TDStretch has no flush(): feed zero frames until the production queue
        // holds enough output for the schedule's expected length. Zero frames
        // are not part of totalPushedSamples_ and keep the last segment's tempo.
        // Each bounded feed drains the vendor output FIFO into pendingOutput_.
        std::vector<float> zeros(
            static_cast<size_t>(kPushBlockFrames) * static_cast<size_t>(channels_), 0.0f);
        while (totalPulledSamples_ + available() < expectedOutputSamples_) {
            impl_->putSamples(zeros.data(), static_cast<unsigned int>(kPushBlockFrames));
            captureEngineOutput();
        }
        phase_ = Phase::Drained;
    }
}

size_t SoundTouchStretcher::pull(float* output, size_t maxSamples)
{
    if (impl_ == nullptr || maxSamples == 0) return 0;
    if (channels_ <= 0) return 0;

    const size_t pendingFrames =
        pendingOutput_.size() / static_cast<size_t>(channels_);
    if (pendingOffsetFrames_ >= pendingFrames) return 0;

    const size_t got = std::min(
        maxSamples, pendingFrames - pendingOffsetFrames_);
    std::memcpy(output,
                pendingOutput_.data()
                    + pendingOffsetFrames_ * static_cast<size_t>(channels_),
                got * static_cast<size_t>(channels_) * sizeof(float));
    pendingOffsetFrames_ += got;
    totalPulledSamples_ += got;
    if (pendingOffsetFrames_ == pendingFrames) {
        pendingOutput_.clear();
        pendingOffsetFrames_ = 0;
    }
    return got;
}

size_t SoundTouchStretcher::available() const
{
    if (impl_ == nullptr || channels_ <= 0) return 0;
    const size_t pendingFrames =
        pendingOutput_.size() / static_cast<size_t>(channels_);
    return pendingFrames - pendingOffsetFrames_;
}

} // namespace OpenTune
