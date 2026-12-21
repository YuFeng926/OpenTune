#include "AraContentArchive.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace OpenTune {
namespace AraContentArchive {

namespace {

bool decodeArchiveFloats(const juce::String& encoded, std::vector<float>& values)
{
    const int dot = encoded.indexOfChar('.');
    if (dot <= 0)
        return false;

    const auto length = encoded.substring(0, dot);
    const auto bytes = length.getLargeIntValue();
    const auto data = encoded.substring(dot + 1);
    // JUCE's decoder trusts the byte count and zero-fills a short payload.
    if (bytes < 0 || bytes > std::numeric_limits<int>::max() / 8
        || bytes % sizeof(float) != 0 || length != juce::String(bytes)
        || data.length() != (bytes * 8 + 5) / 6
        || !data.containsOnly(".ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+"))
        return false;

    juce::MemoryBlock decoded;
    if (!decoded.fromBase64Encoding(encoded))
        return false;
    if (bytes != 0)
    {
        values.resize(static_cast<size_t>(bytes) / sizeof(float));
        std::memcpy(values.data(), decoded.getData(), decoded.getSize());
    }
    return std::all_of(values.begin(), values.end(), [](float value) { return std::isfinite(value); });
}

// V11 payload writer/reader: little-endian scalars, int32-length UTF8 strings and
// int32-count arrays. Reads validate counts against the remaining bytes before
// any allocation and require the cursor to land exactly on the payload end.
class BinaryWriter
{
public:
    bool ok() const noexcept { return ok_; }

    void flag(bool value) { int32(value ? 1 : 0); }

    void int32(int32_t value)
    {
        if (ok_)
            ok_ = stream_.writeInt(value);
    }

    void int64(int64_t value)
    {
        if (ok_)
            ok_ = stream_.writeInt64(value);
    }

    void uint64(uint64_t value) { int64(static_cast<int64_t>(value)); }

    void float32(float value)
    {
        if (ok_)
            ok_ = stream_.writeFloat(value);
    }

    void float64(double value)
    {
        if (ok_)
            ok_ = stream_.writeDouble(value);
    }

    void count(size_t value)
    {
        if (!ok_)
            return;
        if (value > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
        {
            ok_ = false;
            return;
        }
        int32(static_cast<int32_t>(value));
    }

    void string(const juce::String& value)
    {
        if (!ok_)
            return;
        const auto bytes = value.getNumBytesAsUTF8();
        if (bytes > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
        {
            ok_ = false;
            return;
        }
        int32(static_cast<int32_t>(bytes));
        if (ok_ && bytes > 0)
            ok_ = stream_.write(value.toRawUTF8(), bytes);
    }

    void floats(const std::vector<float>& values)
    {
        count(values.size());
        for (const auto value : values)
            float32(value);
    }

    void doubles(const std::vector<double>& values)
    {
        count(values.size());
        for (const auto value : values)
            float64(value);
    }

    juce::MemoryBlock take() const
    {
        return stream_.getMemoryBlock();
    }

private:
    juce::MemoryOutputStream stream_;
    bool ok_{true};
};

class BinaryReader
{
public:
    BinaryReader(const void* data, size_t size)
        : data_(static_cast<const uint8_t*>(data)), size_(size) {}

    size_t remaining() const noexcept { return size_ - pos_; }
    bool done() const noexcept { return pos_ == size_; }

    bool readBytes(void* destination, size_t count)
    {
        if (count > remaining())
            return false;
        if (count > 0)
            std::memcpy(destination, data_ + pos_, count);
        pos_ += count;
        return true;
    }

    bool skip(size_t count)
    {
        if (count > remaining())
            return false;
        pos_ += count;
        return true;
    }

    bool flag(bool& value)
    {
        int32_t raw = 0;
        if (!int32(raw) || (raw != 0 && raw != 1))
            return false;
        value = raw == 1;
        return true;
    }

    bool int32(int32_t& value)
    {
        uint8_t bytes[4];
        if (!readBytes(bytes, sizeof(bytes)))
            return false;
        value = static_cast<int32_t>(static_cast<uint32_t>(bytes[0])
            | (static_cast<uint32_t>(bytes[1]) << 8)
            | (static_cast<uint32_t>(bytes[2]) << 16)
            | (static_cast<uint32_t>(bytes[3]) << 24));
        return true;
    }

    bool uint32(uint32_t& value)
    {
        int32_t raw = 0;
        if (!int32(raw))
            return false;
        value = static_cast<uint32_t>(raw);
        return true;
    }

    bool int64(int64_t& value)
    {
        uint32_t low = 0;
        uint32_t high = 0;
        if (!uint32(low) || !uint32(high))
            return false;
        value = static_cast<int64_t>(static_cast<uint64_t>(low)
            | (static_cast<uint64_t>(high) << 32));
        return true;
    }

    bool uint64(uint64_t& value)
    {
        int64_t raw = 0;
        if (!int64(raw))
            return false;
        value = static_cast<uint64_t>(raw);
        return true;
    }

    bool float32(float& value)
    {
        uint32_t bits = 0;
        if (!uint32(bits))
            return false;
        std::memcpy(&value, &bits, sizeof(value));
        return true;
    }

    bool float64(double& value)
    {
        uint64_t bits = 0;
        if (!uint64(bits))
            return false;
        std::memcpy(&value, &bits, sizeof(value));
        return true;
    }

    bool count(int32_t& value, size_t minimumElementBytes)
    {
        if (!int32(value) || value < 0)
            return false;
        if (minimumElementBytes > 0
            && static_cast<size_t>(value) > remaining() / minimumElementBytes)
            return false;
        return true;
    }

    bool string(juce::String& value)
    {
        int32_t length = 0;
        if (!int32(length) || length < 0
            || static_cast<size_t>(length) > remaining())
            return false;
        value = length > 0
            ? juce::String::fromUTF8(reinterpret_cast<const char*>(data_ + pos_), length)
            : juce::String();
        pos_ += static_cast<size_t>(length);
        return true;
    }

    bool floats(std::vector<float>& values)
    {
        int32_t length = 0;
        if (!count(length, sizeof(float)))
            return false;
        values.resize(static_cast<size_t>(length));
        for (auto& value : values)
            if (!float32(value) || !std::isfinite(value))
                return false;
        return true;
    }

private:
    const uint8_t* data_{nullptr};
    size_t size_{0};
    size_t pos_{0};
};

} // namespace

bool serializeAudioModificationContentBinary(
    const ContentState& content,
    bool analysisContinuationPending,
    const std::optional<ArchivedF0InputStamp>& originalF0InputStamp,
    juce::MemoryBlock& payload)
{
    payload.reset();
    BinaryWriter out;

    out.string(content.sourceWindow.sourcePersistentId);
    out.float64(content.sourceWindow.sourceStartSeconds);
    out.float64(content.sourceWindow.sourceEndSeconds);

    out.uint64(content.notesRevision);
    out.uint64(content.pitchRevision);
    out.uint64(content.timeGridRevision);
    out.flag(content.noteTopologyInitialized);

    out.count(content.notes.size());
    for (const auto& note : content.notes)
    {
        out.float64(note.startTime);
        out.float64(note.endTime);
        out.float32(note.pitch);
        out.float32(note.originalPitch);
        out.float32(note.pitchOffset);
        out.float32(note.retuneSpeed);
        out.float32(note.pitchDriftScale);
        out.float32(note.vibratoDepth);
        out.float32(note.vibratoRate);
        out.flag(note.isVoiced);
        out.flag(note.eq.has_value());
        if (note.eq.has_value())
        {
            out.flag(note.eq->active);
            out.count(note.eq->filters.size());
            for (const auto& filter : note.eq->filters)
            {
                out.int32(static_cast<int32_t>(filter.type));
                out.float32(filter.frequencyHz);
                out.float32(filter.gainDb);
                out.float32(filter.q);
                out.int32(filter.paletteSlot);
                out.flag(filter.bypassed);
            }
        }
    }

    out.count(content.volumeEnvelope.points().size());
    for (const auto& point : content.volumeEnvelope.points())
    {
        out.float64(point.timeSeconds);
        out.float32(point.gainDb);
    }

    std::shared_ptr<const PitchCurveSnapshot> curveSnapshot;
    if (content.analysis.pitchCurve != nullptr)
        curveSnapshot = content.analysis.pitchCurve->getSnapshot();

    out.count(curveSnapshot != nullptr ? curveSnapshot->getCorrectionSegments().size() : 0);
    if (curveSnapshot != nullptr)
    {
        for (const auto& segment : curveSnapshot->getCorrectionSegments())
        {
            out.int32(segment.startFrame);
            out.int32(segment.endFrame);
            out.int32(static_cast<int32_t>(segment.source));
            out.floats(segment.f0Data);
            out.floats(segment.baseF0Data);
            out.float32(segment.parameterSnapshot.retuneSpeed);
            out.float32(segment.parameterSnapshot.vibratoDepth);
            out.float32(segment.parameterSnapshot.vibratoRate);
            out.float32(segment.parameterSnapshot.pitchDriftScale);
            out.flag(segment.parameterSnapshot.parametersAuthored);
        }
    }

    out.int32(content.pitchShiftSettings.semitone);
    out.int32(content.pitchShiftSettings.cents);

    const auto& handles = content.timeGrid->handles();
    out.count(handles.size());
    for (const auto& handle : handles)
    {
        out.uint64(handle.id);
        out.float64(handle.source_seconds);
        out.float64(handle.output_seconds);
        out.int32(static_cast<int32_t>(handle.kind));
        out.int32(static_cast<int32_t>(handle.confidence));
    }

    out.uint64(content.analysis.analysisRevision);
    const OriginalF0State originalF0State = content.analysis.originalF0State;
    const bool pending = analysisContinuationPending || originalF0State == OriginalF0State::Extracting;
    out.int32(static_cast<int32_t>(pending ? OriginalF0State::NotRequested : originalF0State));
    out.flag(pending);
    const auto& stamp = originalF0InputStamp;
    const bool writeStamp = originalF0State == OriginalF0State::Ready && !pending && stamp.has_value();
    out.flag(writeStamp);
    if (writeStamp)
    {
        out.string(stamp->sourcePersistentId);
        out.uint64(stamp->sourceContentVersion);
        out.float64(stamp->sourceSampleRate);
        out.int64(stamp->numSamples);
        out.int32(stamp->numChannels);
    }

    out.int32(static_cast<int32_t>(content.analysis.detectedKey.root));
    out.int32(static_cast<int32_t>(content.analysis.detectedKey.scale));
    out.float32(content.analysis.detectedKey.confidence);
    out.int32(static_cast<int32_t>(content.analysis.detectedKey.origin));

    out.count(content.analysis.silentGaps.size());
    for (const auto& gap : content.analysis.silentGaps)
    {
        out.int64(gap.startSample);
        out.int64(gap.endSampleExclusive);
        out.float32(gap.minLevel_dB);
    }

    const auto& referenceFeatures = content.analysis.referenceFeatures;
    const bool writeReferenceFeatures = referenceFeatures.status == ReferenceFeatureStatus::Ready
        || referenceFeatures.status == ReferenceFeatureStatus::Failed;
    out.flag(writeReferenceFeatures);
    if (writeReferenceFeatures)
    {
        out.int32(static_cast<int32_t>(ReferenceFeatureProducer::StandardAuto));
        out.int32(static_cast<int32_t>(referenceFeatures.status));
        out.int64(referenceFeatures.inputFingerprint);
        out.doubles(referenceFeatures.onsetSeconds);
    }

    out.flag(curveSnapshot != nullptr);
    if (curveSnapshot != nullptr)
    {
        out.int32(curveSnapshot->getHopSize());
        out.float64(curveSnapshot->getSampleRate());
        out.floats(curveSnapshot->getOriginalF0());
        out.floats(curveSnapshot->getOriginalEnergy());
        const auto& erasedRanges = curveSnapshot->getErasedRanges();
        out.count(erasedRanges.size());
        for (const auto& range : erasedRanges)
        {
            out.int32(range.startFrame);
            out.int32(range.endFrameExclusive);
        }
    }

    if (!out.ok())
        return false;
    payload = out.take();
    return true;
}

std::optional<RestoredModificationContent> restoreAudioModificationContent(
    const juce::XmlElement& el, SourceWindow sourceWindow, int archiveVersion)
{
    RestoredModificationContent restored;
    auto& analysisContinuationPending = restored.analysisContinuationPending;
    auto& content = restored.content;
    content.sourceWindow = std::move(sourceWindow);
    std::vector<PitchCorrectionSegment> restoredCorrectionSegments;

    // EditableContent: 必须存在，缺失立即 nullopt
    auto* editable = el.getChildByName("EditableContent");
    if (editable == nullptr)
        return std::nullopt;

    {
        content.notesRevision = static_cast<uint64_t>(editable->getStringAttribute("notesRevision").getLargeIntValue());
        content.pitchRevision = static_cast<uint64_t>(editable->getStringAttribute("pitchRevision").getLargeIntValue());
        content.timeGridRevision = static_cast<uint64_t>(editable->getStringAttribute("timeGridRevision").getLargeIntValue());

        // notes parsing with finite checks
        for (auto* n : editable->getChildWithTagNameIterator("Note"))
        {
            Note note;
            note.startTime = n->getDoubleAttribute("start");
            note.endTime = n->getDoubleAttribute("end");

            // 有效性检查：时间必须为有限值，且 endTime > startTime
            if (!std::isfinite(note.startTime) || !std::isfinite(note.endTime) || note.endTime <= note.startTime)
                return std::nullopt;

            // pitch 及后续浮点字段的有限性检查
            note.pitch = static_cast<float>(n->getDoubleAttribute("pitch"));
            note.originalPitch = static_cast<float>(n->getDoubleAttribute("originalPitch"));
            note.pitchOffset = static_cast<float>(n->getDoubleAttribute("pitchOffset"));
            note.retuneSpeed = static_cast<float>(n->getDoubleAttribute("retuneSpeed"));
            note.pitchDriftScale = static_cast<float>(n->getDoubleAttribute("pitchDriftScale", 1.0));
            note.vibratoDepth = static_cast<float>(n->getDoubleAttribute(
                "vibratoDepth", PitchControlConfig::kDefaultVibratoDepth));
            note.vibratoRate = static_cast<float>(n->getDoubleAttribute(
                "vibratoRate", PitchControlConfig::kDefaultVibratoRateHz));

            // 验证浮点值的有效性，时间长度与速度、振幅率都必须为有限值
            if (!std::isfinite(note.pitch) || !std::isfinite(note.originalPitch) ||
                !std::isfinite(note.pitchOffset) || !std::isfinite(note.retuneSpeed) ||
                !std::isfinite(note.vibratoDepth) || !std::isfinite(note.vibratoRate) ||
                !std::isfinite(note.pitchDriftScale))
                return std::nullopt;

            note.outputGainDb = static_cast<float>(n->getDoubleAttribute("outputGainDb"));
            if (!std::isfinite(note.outputGainDb))
                return std::nullopt;
            note.isVoiced = n->getIntAttribute("isVoiced") != 0;
            
            // v5 起 Note.eq 契约：EqSettings 子元素
            // v5: scalar 9 字段 → 迁移为 5 个固定过滤器
            // v6: Filter 子节点列表
            if (archiveVersion >= 5)
            {
                if (auto* eqEl = n->getChildByName("EqSettings"))
                {
                    if (archiveVersion >= 6 && !eqEl->hasAttribute("active"))
                        return std::nullopt;
                    if (eqEl->hasAttribute("active"))
                    {
                        EqSettings eq;
                        eq.active = eqEl->getIntAttribute("active") != 0;
                        bool parsedEq = false;

                        if (archiveVersion >= 6) {
                            // v6: 当前格式必须完整合法，不能静默截断或跳过损坏的 Filter。
                            eq.filters.clear();
                            int filterCount = 0;
                            for (auto* ignored : eqEl->getChildWithTagNameIterator("Filter")) {
                                juce::ignoreUnused(ignored);
                                ++filterCount;
                            }
                            parsedEq = filterCount > 0
                                    && filterCount <= EqSettings::kMaxFilters
                                    && filterCount == eqEl->getNumChildElements();
                            for (auto* fEl : eqEl->getChildWithTagNameIterator("Filter"))
                            {
                                if (!parsedEq)
                                    break;
                                if (!fEl->hasAttribute("type")
                                    || !fEl->hasAttribute("frequencyHz")
                                    || !fEl->hasAttribute("gainDb")
                                    || !fEl->hasAttribute("q")) {
                                    parsedEq = false;
                                    break;
                                }
                                const int typeInt = fEl->getIntAttribute("type", 0);
                                if (typeInt < 0 || typeInt > static_cast<int>(EqFilterType::HighCut)) {
                                    parsedEq = false;
                                    break;
                                }
                                const int filterIndex = static_cast<int>(eq.filters.size());
                                EqFilter f;
                                f.type = static_cast<EqFilterType>(typeInt);
                                f.frequencyHz = static_cast<float>(
                                    fEl->getDoubleAttribute("frequencyHz", 1000.0));
                                f.gainDb = static_cast<float>(
                                    fEl->getDoubleAttribute("gainDb", 0.0));
                                f.q = static_cast<float>(
                                    fEl->getDoubleAttribute("q", 2.0));
                                // v7 起 Filter 必须带 slot（缺失即损坏档）；v6 旧档无此属性，按索引确定性补
                                if (archiveVersion >= 7) {
                                    if (!fEl->hasAttribute("slot")) {
                                        parsedEq = false;
                                        break;
                                    }
                                    f.paletteSlot = fEl->getIntAttribute("slot");
                                } else {
                                    f.paletteSlot = filterIndex;
                                }
                                f.bypassed = fEl->getIntAttribute("bypassed", 0) != 0;
                                eq.filters.push_back(f);
                            }
                        } else if (eqEl->hasAttribute("lowCutFrequencyHz")
                                && eqEl->hasAttribute("lowShelfFrequencyHz")
                                && eqEl->hasAttribute("lowShelfGainDb")
                                && eqEl->hasAttribute("peakFrequencyHz")
                                && eqEl->hasAttribute("peakGainDb")
                                && eqEl->hasAttribute("highShelfFrequencyHz")
                                && eqEl->hasAttribute("highShelfGainDb")
                                && eqEl->hasAttribute("highCutFrequencyHz")) {
                            // v5 legacy: scalar 9 字段 → 5 个固定过滤器
                            const float lowCutFreq = static_cast<float>(
                                eqEl->getDoubleAttribute("lowCutFrequencyHz", 80.0));
                            const float lowShelfFreq = static_cast<float>(
                                eqEl->getDoubleAttribute("lowShelfFrequencyHz", 500.0));
                            const float lowShelfGain = static_cast<float>(
                                eqEl->getDoubleAttribute("lowShelfGainDb", 0.0));
                            const float peakFreq = static_cast<float>(
                                eqEl->getDoubleAttribute("peakFrequencyHz", 3000.0));
                            const float peakGain = static_cast<float>(
                                eqEl->getDoubleAttribute("peakGainDb", 0.0));
                            const float highShelfFreq = static_cast<float>(
                                eqEl->getDoubleAttribute("highShelfFrequencyHz", 8000.0));
                            const float highShelfGain = static_cast<float>(
                                eqEl->getDoubleAttribute("highShelfGainDb", 0.0));
                            const float highCutFreq = static_cast<float>(
                                eqEl->getDoubleAttribute("highCutFrequencyHz", 12000.0));

                            eq.filters = {
                                { EqFilterType::LowCut,   lowCutFreq,   0.0f,    0.707f, 0 },
                                { EqFilterType::LowShelf, lowShelfFreq, lowShelfGain, 2.0f, 1 },
                                { EqFilterType::Peak,     peakFreq,     peakGain, 2.0f, 2 },
                                { EqFilterType::HighShelf,highShelfFreq,highShelfGain, 2.0f, 3 },
                                { EqFilterType::HighCut,  highCutFreq,  0.0f,    0.707f, 4 }
                            };
                            parsedEq = true;
                        }

                        if (archiveVersion >= 6 && (!parsedEq || !eq.isValid()))
                            return std::nullopt;
                        if (parsedEq && eq.isValid())
                            note.eq = eq;
                    }
                }
            }
            
            content.notes.push_back(note);
        }

        // 旧归档无该字段时，以是否有音符为准，避免覆盖已有音符
        content.noteTopologyInitialized =
            editable->getIntAttribute("noteTopologyInitialized", content.notes.empty() ? 0 : 1) != 0;

        if (auto* env = editable->getChildByName("VolumeEnvelope")) {
            std::vector<AutomationPoint> points;
            for (auto* p : env->getChildWithTagNameIterator("Point"))
            {
                AutomationPoint point;
                point.timeSeconds = p->getDoubleAttribute("time");
                point.gainDb = static_cast<float>(p->getDoubleAttribute("gainDb"));
                if (!std::isfinite(point.timeSeconds) || !std::isfinite(point.gainDb))
                    return std::nullopt;
                points.push_back(point);
            }
            content.volumeEnvelope = AutomationLane::fromSnapshot(points);
        } else {
            const auto noteGainLane = AutomationLane::fromLegacyNoteGains(content.notes);
            if (auto* legacyEnvelope = editable->getChildByName("SibilantGainEnvelope")) {
                std::vector<AutomationPoint> points;
                for (auto* p : legacyEnvelope->getChildWithTagNameIterator("Point")) {
                    const AutomationPoint point {
                        p->getDoubleAttribute("time"),
                        static_cast<float>(p->getDoubleAttribute("gainDb"))
                    };
                    if (!std::isfinite(point.timeSeconds) || !std::isfinite(point.gainDb))
                        return std::nullopt;
                    points.push_back(point);
                }
                content.volumeEnvelope = AutomationLane::sum(
                    noteGainLane, AutomationLane::fromLegacyStepPoints(points));
            } else {
                content.volumeEnvelope = noteGainLane;
            }
        }
        for (auto& note : content.notes)
            note.outputGainDb = content.volumeEnvelope.evalAt(note.startTime);

        for (auto* s : editable->getChildWithTagNameIterator("PitchCorrectionSegment"))
        {
            PitchCorrectionSegment seg;
            seg.startFrame = s->getIntAttribute("startFrame");
            seg.endFrame = s->getIntAttribute("endFrame");

            // frame 索引有效性：start <= end，非负
            if (seg.startFrame < 0 || seg.endFrame <= seg.startFrame)
                return std::nullopt;

            seg.source = static_cast<PitchCorrectionSegment::Source>(s->getIntAttribute("source"));
            if (seg.source < PitchCorrectionSegment::Source::None || seg.source > PitchCorrectionSegment::Source::LineAnchor)
                return std::nullopt;

            const auto frameCount = static_cast<size_t>(seg.endFrame - seg.startFrame);
            if (!decodeArchiveFloats(s->getStringAttribute("f0Base64"), seg.f0Data)
                || seg.f0Data.size() != frameCount)
                return std::nullopt;

            const auto baseText = s->getStringAttribute("baseF0Base64");
            if (baseText.isNotEmpty()
                && (!decodeArchiveFloats(baseText, seg.baseF0Data)
                    || seg.baseF0Data.size() != frameCount))
                return std::nullopt;
            seg.parameterSnapshot.retuneSpeed = static_cast<float>(s->getDoubleAttribute("retuneSpeed", 0.5));
            seg.parameterSnapshot.vibratoDepth = static_cast<float>(s->getDoubleAttribute("vibratoDepth", 0.0));
            seg.parameterSnapshot.vibratoRate = static_cast<float>(s->getDoubleAttribute("vibratoRate", 5.5));
            seg.parameterSnapshot.pitchDriftScale = static_cast<float>(s->getDoubleAttribute("pitchDriftScale", 1.0));
            // 缺属性的旧档读回 false：段参数由音符派生，音频域读音符。
            seg.parameterSnapshot.parametersAuthored = s->getBoolAttribute("parametersAuthored", false);

            restoredCorrectionSegments.push_back(std::move(seg));
        }

        if (auto* ps = editable->getChildByName("PitchShiftSettings"))
        {
            const int semitone = ps->getIntAttribute("semitone");
            const int cents = ps->getIntAttribute("cents");

            // 有效性检查：半音及音分必须为有限值，且在合理范围
            if (semitone < -24 || semitone > 24 || cents < -99 || cents > 99)
                return std::nullopt;

            content.pitchShiftSettings.semitone = semitone;
            content.pitchShiftSettings.cents = cents;
        }
    }

    // TimeGrid: 必须存在且通过 TimeGridSnapshot 工厂验证
    if (auto* tg = editable->getChildByName("TimeGrid"))
    {
        std::vector<TimeHandle> handles;
        for (auto* h : tg->getChildWithTagNameIterator("Handle"))
        {
            TimeHandle handle;
            handle.id = static_cast<uint64_t>(h->getStringAttribute("id").getLargeIntValue());
            if (handle.id == 0)
                return std::nullopt;

            handle.source_seconds = h->getDoubleAttribute("sourceSeconds");
            handle.output_seconds = h->getDoubleAttribute("outputSeconds");
            if (!std::isfinite(handle.source_seconds) || !std::isfinite(handle.output_seconds))
                return std::nullopt;

            const int kind = h->getIntAttribute("kind");
            if (kind < static_cast<int>(HandleKind::ClipStart)
                || kind > static_cast<int>(HandleKind::UserAdded))
                return std::nullopt;
            handle.kind = static_cast<HandleKind>(kind);

            const int confidence = h->getIntAttribute("confidence");
            if (confidence < static_cast<int>(Confidence::Default)
                || confidence > static_cast<int>(Confidence::High))
                return std::nullopt;
            handle.confidence = static_cast<Confidence>(confidence);

            handles.push_back(std::move(handle));
        }

        auto timeGrid = TimeGridSnapshot::makeFromHandles(std::move(handles));
        if (timeGrid == nullptr)
            return std::nullopt;

        // Non-identity archive TimeGrid is rejected rather than silently replaced.
        if (!timeGrid->isIdentity())
            return std::nullopt;

        content.timeGrid = std::move(timeGrid);

        // 完整性校验：TimeGrid 总时长与 sourceWindow 时长误差 <= 1e-6
        const double timeGridTotal = content.timeGrid->totalDurationSeconds();
        const double sourceWindowDuration = content.sourceWindow.durationSeconds();
        if (std::abs(timeGridTotal - sourceWindowDuration) > 1e-6)
            return std::nullopt;
    }
    else
    {
        return std::nullopt;
    }

    // AnalysisState: 可选，absence 保持默认
    if (auto* analysis = el.getChildByName("AnalysisState"))
    {
        const int originalF0State = analysis->getIntAttribute("originalF0State");

        // 有效性范围检查
        if (originalF0State < static_cast<int>(OriginalF0State::NotRequested) || originalF0State > static_cast<int>(OriginalF0State::Failed))
            return std::nullopt;

        content.analysis.analysisRevision = static_cast<uint64_t>(analysis->getStringAttribute("analysisRevision").getLargeIntValue());
        content.analysis.originalF0State = static_cast<OriginalF0State>(originalF0State);
        if (archiveVersion < kVersionF0Continuation)
        {
            analysisContinuationPending = content.analysis.originalF0State == OriginalF0State::Extracting;
            if (analysisContinuationPending)
                content.analysis.originalF0State = OriginalF0State::NotRequested;
        }
        else
        {
            const auto continuation = analysis->getStringAttribute("analysisContinuationPending");
            if ((continuation != "0" && continuation != "1")
                || content.analysis.originalF0State == OriginalF0State::Extracting)
                return std::nullopt;
            analysisContinuationPending = continuation == "1";
            if (analysisContinuationPending && content.analysis.originalF0State != OriginalF0State::NotRequested)
                return std::nullopt;
        }

        // The stamp identifies the source state the archived analysis belongs to.
        // Archives without the stamp attributes (older format) restore without
        // one and count as mismatch in the restore apply loop.
        if (archiveVersion >= kVersionF0Continuation
            && content.analysis.originalF0State == OriginalF0State::Ready
            && !analysisContinuationPending
            && analysis->hasAttribute("sourcePersistentId"))
        {
            ArchivedF0InputStamp stamp;
            stamp.sourcePersistentId = analysis->getStringAttribute("sourcePersistentId");
            stamp.sourceContentVersion = static_cast<uint64_t>(
                analysis->getStringAttribute("sourceSampleGeneration").getLargeIntValue());
            stamp.sourceSampleRate = analysis->getDoubleAttribute("sourceSampleRate");
            stamp.numSamples = analysis->getStringAttribute("numSamples").getLargeIntValue();
            stamp.numChannels = analysis->getIntAttribute("numChannels");
            // The archived window endpoints are stored separately and belong to
            // the same content; the live stamp projects them identically.
            stamp.sourceStartSeconds = content.sourceWindow.sourceStartSeconds;
            stamp.sourceEndSeconds = content.sourceWindow.sourceEndSeconds;
            restored.originalF0InputStamp = std::move(stamp);
        }

        // DetectedKey: 可选，absence 保持默认（未检测）
        if (auto* dk = analysis->getChildByName("DetectedKey"))
        {
            const int root = dk->getIntAttribute("root");
            const int scale = dk->getIntAttribute("scale");
            const double confidence = dk->getDoubleAttribute("confidence");

            // 有效性范围检查
            if (root < 0 || root > 11) return std::nullopt;
            if (scale < 0 || scale > 7) return std::nullopt;
            if (!std::isfinite(confidence)) return std::nullopt;

            content.analysis.detectedKey.root = static_cast<Key>(root);
            content.analysis.detectedKey.scale = static_cast<Scale>(scale);
            content.analysis.detectedKey.confidence = static_cast<float>(confidence);
            const int origin = dk->getIntAttribute("origin", -1);
            // 旧数据无 origin 字段：按 confidence 迁移
            content.analysis.detectedKey.origin = origin < 0
                ? DetectedKey::originFromLegacyConfidence(static_cast<float>(confidence))
                : static_cast<Origin>(origin);
        }

        // SilentGaps: 可选元素，absence 保持空
        for (auto* sg : analysis->getChildWithTagNameIterator("SilentGap"))
        {
            int64_t startSample = sg->getStringAttribute("startSample").getLargeIntValue();
            int64_t endSampleExclusive = sg->getStringAttribute("endSampleExclusive").getLargeIntValue();
            float minLevel_dB = static_cast<float>(sg->getDoubleAttribute("minLevel_dB"));

            // 有效性范围（假设 startSample >= 0，endSampleExclusive > startSample，minLevel_dB <= 0）
            if (startSample < 0 || endSampleExclusive <= startSample) return std::nullopt;
            if (!std::isfinite(minLevel_dB)) return std::nullopt;

            SilentGap gap;
            gap.startSample = startSample;
            gap.endSampleExclusive = endSampleExclusive;
            gap.minLevel_dB = minLevel_dB;
            content.analysis.silentGaps.push_back(gap);
        }

        // ReferenceFeatures: 可选；未知/退役 producer 整块丢弃并保持默认
        if (auto* rf = analysis->getChildByName("ReferenceFeatures"))
        {
            const int rfProducer = rf->getIntAttribute("producer");
            if (isKnownReferenceFeatureProducer(rfProducer))
            {
                const int rfStatus = rf->getIntAttribute("status");
                if (rfStatus < static_cast<int>(ReferenceFeatureStatus::NotRequested) ||
                    rfStatus > static_cast<int>(ReferenceFeatureStatus::Failed))
                    return std::nullopt;

                // 旧归档可能落盘了在途态；恢复后没有作业会推进它，一律归一为 NotRequested。
                content.analysis.referenceFeatures.status =
                    rfStatus == static_cast<int>(ReferenceFeatureStatus::Extracting)
                        ? ReferenceFeatureStatus::NotRequested
                        : static_cast<ReferenceFeatureStatus>(rfStatus);
                content.analysis.referenceFeatures.inputFingerprint =
                    rf->getStringAttribute("inputFingerprint").getLargeIntValue();

                const double sourceDurationSeconds = content.sourceWindow.durationSeconds();
                if (auto* anchors = rf->getChildByName("TimingAnchors"))
                {
                    for (auto* a : anchors->getChildWithTagNameIterator("TimingAnchor"))
                    {
                        const double onsetSeconds = a->getDoubleAttribute("sourceSeconds");
                        if (!std::isfinite(onsetSeconds) || onsetSeconds < 0.0
                            || onsetSeconds > sourceDurationSeconds)
                            return std::nullopt;
                        content.analysis.referenceFeatures.onsetSeconds.push_back(onsetSeconds);
                    }
                }
            }
        }

        // PitchCurve: 可选，absence 保持 nullptr
        if (auto* pc = analysis->getChildByName("PitchCurve"))
        {
            const int hopSize = pc->getIntAttribute("hopSize");
            const double sampleRate = pc->getDoubleAttribute("sampleRate");

            // 有效性检查
            if (hopSize <= 0 || !std::isfinite(sampleRate) || sampleRate <= 0.0)
                return std::nullopt;

            std::vector<float> f0;
            std::vector<float> energy;
            const auto encodedF0 = pc->getStringAttribute("f0Base64");
            const auto encodedEnergy = pc->getStringAttribute("energyBase64");
            if ((encodedF0.isNotEmpty() && !decodeArchiveFloats(encodedF0, f0))
                || (encodedEnergy.isNotEmpty() && !decodeArchiveFloats(encodedEnergy, energy)))
                return std::nullopt;

            // In v10 a correction layer can outlive its raw analysis. Frame
            // addresses remain in the stored curve coordinates while it waits.
            const int frameCount = static_cast<int>(f0.size());
            const bool legacy = archiveVersion < kVersionF0Continuation;
            int erasedEnd = 0;
            std::vector<F0FrameRange> erasedRanges;
            for (auto* erased : pc->getChildWithTagNameIterator("ErasedRange"))
            {
                const int startFrame = erased->getIntAttribute("startFrame");
                const int endFrameExclusive = erased->getIntAttribute("endFrameExclusive");
                if (startFrame < 0 || endFrameExclusive <= startFrame
                    || (legacy && endFrameExclusive > frameCount))
                    return std::nullopt;
                erasedRanges.push_back({startFrame, endFrameExclusive});
                erasedEnd = std::max(erasedEnd, endFrameExclusive);
            }

            auto fresh = std::make_shared<PitchCurve>();
            fresh->replaceOriginalAnalysis(
                std::move(f0), std::move(energy), hopSize, sampleRate);
            if (!erasedRanges.empty())
                fresh->replaceErasedRangesInRange(0, erasedEnd, erasedRanges);
            content.analysis.pitchCurve = std::move(fresh);
        }
    }

    if (!restoredCorrectionSegments.empty())
    {
        if (content.analysis.pitchCurve == nullptr)
            return std::nullopt;

        if (archiveVersion < kVersionF0Continuation)
        {
            const int frameCount = static_cast<int>(content.analysis.pitchCurve->size());
            for (const auto& segment : restoredCorrectionSegments)
                if (segment.endFrame > frameCount)
                    return std::nullopt;
        }

        // ARA 严格校验已覆盖 startFrame >= 0、区间有序与 f0Data 长度（违规整
        // 文档拒绝），与其他加载边界一致做一次归一。
        normalizeLoadedCorrectionSegmentLengths(restoredCorrectionSegments);
        auto next = content.analysis.pitchCurve->deriveCopy();
        next->replaceCorrectionSegments(restoredCorrectionSegments);
        content.analysis.pitchCurve = std::move(next);
    }

    return restored;
}

std::optional<ArchivedSourceWindow> readArchivedSourceWindow(const juce::XmlElement& element,
                                                             int archiveVersion)
{
    const auto* sourceWindow = element.getChildByName("SourceWindow");
    if (sourceWindow == nullptr)
        return std::nullopt;

    const double startSeconds = sourceWindow->getDoubleAttribute("startSeconds");
    double endSeconds = 0.0;
    if (archiveVersion >= kVersionExplicitSourceEnd)
    {
        if (!sourceWindow->hasAttribute("endSeconds"))
            return std::nullopt;
        endSeconds = sourceWindow->getDoubleAttribute("endSeconds");
    }
    else
    {
        // Earlier archives stored duration; end reconstruction stays exclusive
        // to those versions.
        const double durationSeconds = sourceWindow->getDoubleAttribute("durationSeconds");
        if (!std::isfinite(durationSeconds) || durationSeconds <= 0.0)
            return std::nullopt;
        endSeconds = startSeconds + durationSeconds;
    }

    if (!std::isfinite(startSeconds)
        || !std::isfinite(endSeconds)
        || endSeconds <= startSeconds)
        return std::nullopt;

    const auto archivedSourceId = sourceWindow->getStringAttribute("sourcePersistentId");
    if (archivedSourceId.isEmpty())
        return std::nullopt;

    return ArchivedSourceWindow{archivedSourceId, startSeconds, endSeconds};
}

std::optional<RestoredPayload> restoreAudioModificationContentBinary(
    const juce::MemoryBlock& payload)
{
    constexpr size_t kNoteMinBytes = 52;
    constexpr size_t kEqFilterMinBytes = 24;
    constexpr size_t kAutomationPointMinBytes = 12;
    constexpr size_t kCorrectionSegmentMinBytes = 40;
    constexpr size_t kTimeHandleMinBytes = 32;
    constexpr size_t kSilentGapMinBytes = 20;

    BinaryReader in(payload.getData(), payload.getSize());
    RestoredPayload restored;
    auto& content = restored.content;

    if (!in.string(restored.window.sourcePersistentId)
        || restored.window.sourcePersistentId.isEmpty()
        || !in.float64(restored.window.startSeconds)
        || !in.float64(restored.window.endSeconds)
        || !std::isfinite(restored.window.startSeconds)
        || !std::isfinite(restored.window.endSeconds)
        || restored.window.endSeconds <= restored.window.startSeconds)
        return std::nullopt;
    const double windowDuration = restored.window.endSeconds - restored.window.startSeconds;

    if (!in.uint64(content.notesRevision)
        || !in.uint64(content.pitchRevision)
        || !in.uint64(content.timeGridRevision)
        || !in.flag(content.noteTopologyInitialized))
        return std::nullopt;

    int32_t noteCount = 0;
    if (!in.count(noteCount, kNoteMinBytes))
        return std::nullopt;
    content.notes.reserve(static_cast<size_t>(noteCount));
    for (int32_t index = 0; index < noteCount; ++index)
    {
        Note note;
        if (!in.float64(note.startTime) || !in.float64(note.endTime)
            || !std::isfinite(note.startTime) || !std::isfinite(note.endTime)
            || note.endTime <= note.startTime)
            return std::nullopt;
        if (!in.float32(note.pitch) || !in.float32(note.originalPitch)
            || !in.float32(note.pitchOffset) || !in.float32(note.retuneSpeed)
            || !in.float32(note.pitchDriftScale) || !in.float32(note.vibratoDepth)
            || !in.float32(note.vibratoRate) || !in.flag(note.isVoiced))
            return std::nullopt;
        if (!std::isfinite(note.pitch) || !std::isfinite(note.originalPitch)
            || !std::isfinite(note.pitchOffset) || !std::isfinite(note.retuneSpeed)
            || !std::isfinite(note.vibratoDepth) || !std::isfinite(note.vibratoRate)
            || !std::isfinite(note.pitchDriftScale))
            return std::nullopt;

        bool hasEq = false;
        if (!in.flag(hasEq))
            return std::nullopt;
        if (hasEq)
        {
            int32_t filterCount = 0;
            EqSettings eq;
            if (!in.flag(eq.active) || !in.count(filterCount, kEqFilterMinBytes))
                return std::nullopt;
            eq.filters.clear();
            eq.filters.reserve(static_cast<size_t>(filterCount));
            for (int32_t filterIndex = 0; filterIndex < filterCount; ++filterIndex)
            {
                int32_t typeInt = 0;
                EqFilter filter;
                if (!in.int32(typeInt)
                    || typeInt < 0
                    || typeInt > static_cast<int32_t>(EqFilterType::HighCut))
                    return std::nullopt;
                filter.type = static_cast<EqFilterType>(typeInt);
                if (!in.float32(filter.frequencyHz) || !in.float32(filter.gainDb)
                    || !in.float32(filter.q) || !in.int32(filter.paletteSlot)
                    || !in.flag(filter.bypassed))
                    return std::nullopt;
                eq.filters.push_back(filter);
            }
            if (filterCount <= 0 || filterCount > EqSettings::kMaxFilters || !eq.isValid())
                return std::nullopt;
            note.eq = eq;
        }
        content.notes.push_back(note);
    }

    int32_t pointCount = 0;
    if (!in.count(pointCount, kAutomationPointMinBytes))
        return std::nullopt;
    std::vector<AutomationPoint> envelopePoints;
    envelopePoints.reserve(static_cast<size_t>(pointCount));
    for (int32_t index = 0; index < pointCount; ++index)
    {
        AutomationPoint point;
        if (!in.float64(point.timeSeconds) || !in.float32(point.gainDb)
            || !std::isfinite(point.timeSeconds) || !std::isfinite(point.gainDb))
            return std::nullopt;
        envelopePoints.push_back(point);
    }
    content.volumeEnvelope = AutomationLane::fromSnapshot(envelopePoints);
    for (auto& note : content.notes)
        note.outputGainDb = content.volumeEnvelope.evalAt(note.startTime);

    int32_t segmentCount = 0;
    if (!in.count(segmentCount, kCorrectionSegmentMinBytes))
        return std::nullopt;
    std::vector<PitchCorrectionSegment> restoredCorrectionSegments;
    restoredCorrectionSegments.reserve(static_cast<size_t>(segmentCount));
    for (int32_t index = 0; index < segmentCount; ++index)
    {
        PitchCorrectionSegment segment;
        int32_t sourceInt = 0;
        if (!in.int32(segment.startFrame) || !in.int32(segment.endFrame)
            || !in.int32(sourceInt))
            return std::nullopt;
        if (segment.startFrame < 0 || segment.endFrame <= segment.startFrame)
            return std::nullopt;
        if (sourceInt < static_cast<int32_t>(PitchCorrectionSegment::Source::None)
            || sourceInt > static_cast<int32_t>(PitchCorrectionSegment::Source::LineAnchor))
            return std::nullopt;
        segment.source = static_cast<PitchCorrectionSegment::Source>(sourceInt);
        const auto frameCount = static_cast<size_t>(segment.endFrame - segment.startFrame);
        if (!in.floats(segment.f0Data) || segment.f0Data.size() != frameCount)
            return std::nullopt;
        if (!in.floats(segment.baseF0Data)
            || (!segment.baseF0Data.empty() && segment.baseF0Data.size() != frameCount))
            return std::nullopt;
        if (!in.float32(segment.parameterSnapshot.retuneSpeed)
            || !in.float32(segment.parameterSnapshot.vibratoDepth)
            || !in.float32(segment.parameterSnapshot.vibratoRate)
            || !in.float32(segment.parameterSnapshot.pitchDriftScale)
            || !in.flag(segment.parameterSnapshot.parametersAuthored))
            return std::nullopt;
        restoredCorrectionSegments.push_back(std::move(segment));
    }

    int32_t semitone = 0;
    int32_t cents = 0;
    if (!in.int32(semitone) || !in.int32(cents))
        return std::nullopt;
    if (semitone < -24 || semitone > 24 || cents < -99 || cents > 99)
        return std::nullopt;
    content.pitchShiftSettings.semitone = semitone;
    content.pitchShiftSettings.cents = cents;

    int32_t handleCount = 0;
    if (!in.count(handleCount, kTimeHandleMinBytes))
        return std::nullopt;
    std::vector<TimeHandle> handles;
    handles.reserve(static_cast<size_t>(handleCount));
    for (int32_t index = 0; index < handleCount; ++index)
    {
        TimeHandle handle;
        int32_t kind = 0;
        int32_t confidence = 0;
        if (!in.uint64(handle.id) || handle.id == 0
            || !in.float64(handle.source_seconds) || !in.float64(handle.output_seconds)
            || !std::isfinite(handle.source_seconds) || !std::isfinite(handle.output_seconds)
            || !in.int32(kind)
            || kind < static_cast<int32_t>(HandleKind::ClipStart)
            || kind > static_cast<int32_t>(HandleKind::UserAdded)
            || !in.int32(confidence)
            || confidence < static_cast<int32_t>(Confidence::Default)
            || confidence > static_cast<int32_t>(Confidence::High))
            return std::nullopt;
        handle.kind = static_cast<HandleKind>(kind);
        handle.confidence = static_cast<Confidence>(confidence);
        handles.push_back(handle);
    }
    auto timeGrid = TimeGridSnapshot::makeFromHandles(std::move(handles));
    if (timeGrid == nullptr || !timeGrid->isIdentity())
        return std::nullopt;
    if (std::abs(timeGrid->totalDurationSeconds() - windowDuration) > 1e-6)
        return std::nullopt;
    content.timeGrid = std::move(timeGrid);

    if (!in.uint64(content.analysis.analysisRevision))
        return std::nullopt;
    int32_t originalF0State = 0;
    bool continuation = false;
    if (!in.int32(originalF0State))
        return std::nullopt;
    if (originalF0State < static_cast<int32_t>(OriginalF0State::NotRequested)
        || originalF0State > static_cast<int32_t>(OriginalF0State::Failed)
        || originalF0State == static_cast<int32_t>(OriginalF0State::Extracting))
        return std::nullopt;
    if (!in.flag(continuation))
        return std::nullopt;
    if (continuation
        && originalF0State != static_cast<int32_t>(OriginalF0State::NotRequested))
        return std::nullopt;
    content.analysis.originalF0State = static_cast<OriginalF0State>(originalF0State);
    restored.analysisContinuationPending = continuation;

    bool hasStamp = false;
    if (!in.flag(hasStamp))
        return std::nullopt;
    if (hasStamp)
    {
        if (content.analysis.originalF0State != OriginalF0State::Ready || continuation)
            return std::nullopt;
        ArchivedF0InputStamp stamp;
        if (!in.string(stamp.sourcePersistentId)
            || !in.uint64(stamp.sourceContentVersion)
            || !in.float64(stamp.sourceSampleRate)
            || !in.int64(stamp.numSamples)
            || !in.int32(stamp.numChannels))
            return std::nullopt;
        stamp.sourceStartSeconds = restored.window.startSeconds;
        stamp.sourceEndSeconds = restored.window.endSeconds;
        restored.originalF0InputStamp = std::move(stamp);
    }

    int32_t detectedRoot = 0;
    int32_t detectedScale = 0;
    int32_t detectedOrigin = 0;
    float detectedConfidence = 0.0f;
    if (!in.int32(detectedRoot) || !in.int32(detectedScale)
        || !in.float32(detectedConfidence) || !in.int32(detectedOrigin))
        return std::nullopt;
    if (detectedRoot < 0 || detectedRoot > 11 || detectedScale < 0 || detectedScale > 7
        || !std::isfinite(detectedConfidence)
        || detectedOrigin < static_cast<int32_t>(Origin::Unset)
        || detectedOrigin > static_cast<int32_t>(Origin::Manual))
        return std::nullopt;
    content.analysis.detectedKey.root = static_cast<Key>(detectedRoot);
    content.analysis.detectedKey.scale = static_cast<Scale>(detectedScale);
    content.analysis.detectedKey.confidence = detectedConfidence;
    content.analysis.detectedKey.origin = static_cast<Origin>(detectedOrigin);

    int32_t gapCount = 0;
    if (!in.count(gapCount, kSilentGapMinBytes))
        return std::nullopt;
    content.analysis.silentGaps.reserve(static_cast<size_t>(gapCount));
    for (int32_t index = 0; index < gapCount; ++index)
    {
        SilentGap gap;
        if (!in.int64(gap.startSample) || !in.int64(gap.endSampleExclusive)
            || !in.float32(gap.minLevel_dB))
            return std::nullopt;
        if (gap.startSample < 0 || gap.endSampleExclusive <= gap.startSample
            || !std::isfinite(gap.minLevel_dB))
            return std::nullopt;
        content.analysis.silentGaps.push_back(gap);
    }

    bool hasReferenceFeatures = false;
    if (!in.flag(hasReferenceFeatures))
        return std::nullopt;
    if (hasReferenceFeatures)
    {
        int32_t producer = 0;
        if (!in.int32(producer))
            return std::nullopt;
        if (producer != static_cast<int32_t>(ReferenceFeatureProducer::StandardAuto))
            return std::nullopt;
        int32_t rfStatus = 0;
        int64_t inputFingerprint = 0;
        if (!in.int32(rfStatus))
            return std::nullopt;
        if (rfStatus < static_cast<int32_t>(ReferenceFeatureStatus::NotRequested)
            || rfStatus > static_cast<int32_t>(ReferenceFeatureStatus::Failed))
            return std::nullopt;
        if (!in.int64(inputFingerprint))
            return std::nullopt;
        content.analysis.referenceFeatures.status =
            rfStatus == static_cast<int32_t>(ReferenceFeatureStatus::Extracting)
                ? ReferenceFeatureStatus::NotRequested
                : static_cast<ReferenceFeatureStatus>(rfStatus);
        content.analysis.referenceFeatures.inputFingerprint = inputFingerprint;

        int32_t anchorCount = 0;
        if (!in.count(anchorCount, sizeof(double)))
            return std::nullopt;
        content.analysis.referenceFeatures.onsetSeconds.reserve(
            static_cast<size_t>(anchorCount));
        for (int32_t index = 0; index < anchorCount; ++index)
        {
            double onset = 0.0;
            if (!in.float64(onset) || !std::isfinite(onset)
                || onset < 0.0 || onset > windowDuration)
                return std::nullopt;
            content.analysis.referenceFeatures.onsetSeconds.push_back(onset);
        }
    }

    bool hasPitchCurve = false;
    if (!in.flag(hasPitchCurve))
        return std::nullopt;
    if (hasPitchCurve)
    {
        int32_t hopSize = 0;
        double sampleRate = 0.0;
        if (!in.int32(hopSize) || !in.float64(sampleRate))
            return std::nullopt;
        if (hopSize <= 0 || !std::isfinite(sampleRate) || sampleRate <= 0.0)
            return std::nullopt;

        std::vector<float> f0;
        std::vector<float> energy;
        if (!in.floats(f0) || !in.floats(energy))
            return std::nullopt;

        int32_t erasedCount = 0;
        if (!in.count(erasedCount, 2 * sizeof(int32_t)))
            return std::nullopt;
        std::vector<F0FrameRange> erasedRanges;
        erasedRanges.reserve(static_cast<size_t>(erasedCount));
        int erasedEnd = 0;
        for (int32_t index = 0; index < erasedCount; ++index)
        {
            int32_t startFrame = 0;
            int32_t endFrameExclusive = 0;
            if (!in.int32(startFrame) || !in.int32(endFrameExclusive))
                return std::nullopt;
            if (startFrame < 0 || endFrameExclusive <= startFrame)
                return std::nullopt;
            erasedRanges.push_back({startFrame, endFrameExclusive});
            erasedEnd = std::max(erasedEnd, endFrameExclusive);
        }

        auto fresh = std::make_shared<PitchCurve>();
        fresh->replaceOriginalAnalysis(std::move(f0), std::move(energy), hopSize, sampleRate);
        if (!erasedRanges.empty())
            fresh->replaceErasedRangesInRange(0, erasedEnd, erasedRanges);
        content.analysis.pitchCurve = std::move(fresh);
    }

    if (!restoredCorrectionSegments.empty())
    {
        if (content.analysis.pitchCurve == nullptr)
            return std::nullopt;
        normalizeLoadedCorrectionSegmentLengths(restoredCorrectionSegments);
        auto next = content.analysis.pitchCurve->deriveCopy();
        next->replaceCorrectionSegments(restoredCorrectionSegments);
        content.analysis.pitchCurve = std::move(next);
    }

    if (!in.done())
        return std::nullopt;
    return restored;
}

} // namespace AraContentArchive
} // namespace OpenTune
