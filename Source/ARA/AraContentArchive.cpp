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

juce::String archiveSeconds(double seconds)
{
    return juce::String(seconds, std::numeric_limits<double>::max_digits10 - 1, true);
}

juce::String encodeArchiveFloats(const std::vector<float>& values)
{
    return juce::MemoryBlock(values.data(), values.size() * sizeof(float)).toBase64Encoding();
}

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

} // namespace

void serializeAudioModificationContent(const ContentState& content,
                                       bool analysisContinuationPending,
                                       const std::optional<ArchivedF0InputStamp>& originalF0InputStamp,
                                       juce::XmlElement& el)
{
    writeSourceWindowToArchive(content.sourceWindow, el);

    auto* editable = new juce::XmlElement("EditableContent");
    editable->setAttribute("notesRevision", juce::String(static_cast<juce::int64>(content.notesRevision)));
    editable->setAttribute("pitchRevision", juce::String(static_cast<juce::int64>(content.pitchRevision)));
    editable->setAttribute("timeGridRevision", juce::String(static_cast<juce::int64>(content.timeGridRevision)));
    editable->setAttribute("noteTopologyInitialized", content.noteTopologyInitialized ? 1 : 0);

    for (const auto& note : content.notes)
    {
        auto* n = new juce::XmlElement("Note");
        n->setAttribute("start", archiveSeconds(note.startTime));
        n->setAttribute("end", archiveSeconds(note.endTime));
        n->setAttribute("pitch", note.pitch);
        n->setAttribute("originalPitch", note.originalPitch);
        n->setAttribute("pitchOffset", note.pitchOffset);
        n->setAttribute("retuneSpeed", note.retuneSpeed);
        n->setAttribute("pitchDriftScale", note.pitchDriftScale);
        n->setAttribute("vibratoDepth", note.vibratoDepth);
        n->setAttribute("vibratoRate", note.vibratoRate);
        n->setAttribute("outputGainDb", note.outputGainDb);
        n->setAttribute("isVoiced", note.isVoiced ? 1 : 0);
        
        // v6: Per-note EQ settings — active + Filter 子节点列表
        if (note.eq.has_value()) {
            auto* eqEl = new juce::XmlElement("EqSettings");
            eqEl->setAttribute("active", note.eq->active ? 1 : 0);
            for (const auto& f : note.eq->filters) {
                auto* fEl = new juce::XmlElement("Filter");
                fEl->setAttribute("type", static_cast<int>(f.type));
                fEl->setAttribute("frequencyHz", f.frequencyHz);
                fEl->setAttribute("gainDb", f.gainDb);
                fEl->setAttribute("q", f.q);
                fEl->setAttribute("slot", f.paletteSlot);
                if (f.bypassed)
                    fEl->setAttribute("bypassed", 1);
                eqEl->addChildElement(fEl);
            }
            n->addChildElement(eqEl);
        }
        
        editable->addChildElement(n);
    }

    // Volume Envelope（AutomationLane，revision 不落盘）
    auto* env = new juce::XmlElement("VolumeEnvelope");
    env->setAttribute("pointCount", static_cast<int>(content.volumeEnvelope.points().size()));
    for (const auto& point : content.volumeEnvelope.points())
    {
        auto* p = new juce::XmlElement("Point");
        p->setAttribute("time", archiveSeconds(point.timeSeconds));
        p->setAttribute("gainDb", point.gainDb);
        env->addChildElement(p);
    }
    editable->addChildElement(env);

    if (content.analysis.pitchCurve != nullptr)
    {
        const auto pitchSnapshot = content.analysis.pitchCurve->getSnapshot();
        for (const auto& seg : pitchSnapshot->getCorrectionSegments())
        {
            auto* s = new juce::XmlElement("PitchCorrectionSegment");
            s->setAttribute("startFrame", seg.startFrame);
            s->setAttribute("endFrame", seg.endFrame);
            s->setAttribute("source", static_cast<int>(seg.source));
            s->setAttribute("retuneSpeed", seg.parameterSnapshot.retuneSpeed);
            s->setAttribute("pitchDriftScale", seg.parameterSnapshot.pitchDriftScale);
            s->setAttribute("vibratoDepth", seg.parameterSnapshot.vibratoDepth);
            s->setAttribute("vibratoRate", seg.parameterSnapshot.vibratoRate);
            s->setAttribute("f0Base64", encodeArchiveFloats(seg.f0Data));
            s->setAttribute("baseF0Base64", encodeArchiveFloats(seg.baseF0Data));
            editable->addChildElement(s);
        }
    }

    auto* ps = new juce::XmlElement("PitchShiftSettings");
    ps->setAttribute("semitone", content.pitchShiftSettings.semitone);
    ps->setAttribute("cents", content.pitchShiftSettings.cents);
    editable->addChildElement(ps);

    // TimeGrid: owner invariant 保证完整 content 的 timeGrid 非空，无条件写出
    {
        auto* tg = new juce::XmlElement("TimeGrid");
        for (const auto& h : content.timeGrid->handles())
        {
            auto* he = new juce::XmlElement("Handle");
            he->setAttribute("id", juce::String(static_cast<juce::int64>(h.id)));
            he->setAttribute("sourceSeconds", archiveSeconds(h.source_seconds));
            he->setAttribute("outputSeconds", archiveSeconds(h.output_seconds));
            he->setAttribute("kind", static_cast<int>(h.kind));
            // confidence：同步 Confidence 枚举（0=default, 1=high）
            he->setAttribute("confidence", static_cast<int>(h.confidence));
            tg->addChildElement(he);
        }
        editable->addChildElement(tg);
    }
    el.addChildElement(editable);

    auto* analysis = new juce::XmlElement("AnalysisState");
    analysis->setAttribute("analysisRevision", juce::String(static_cast<juce::int64>(content.analysis.analysisRevision)));
    const auto originalF0State = content.analysis.originalF0State;
    const bool pending = analysisContinuationPending || originalF0State == OriginalF0State::Extracting;
    analysis->setAttribute("originalF0State", static_cast<int>(pending
        ? OriginalF0State::NotRequested : originalF0State));
    analysis->setAttribute("analysisContinuationPending", pending ? 1 : 0);
    if (const auto& stamp = originalF0InputStamp;
        originalF0State == OriginalF0State::Ready && !pending && stamp)
    {
        analysis->setAttribute("sourcePersistentId", stamp->sourcePersistentId);
        analysis->setAttribute("sourceSampleGeneration", juce::String(static_cast<juce::int64>(stamp->sourceSampleGeneration)));
        analysis->setAttribute("sourceSampleRate", archiveSeconds(stamp->sourceSampleRate));
        analysis->setAttribute("numSamples", juce::String(static_cast<juce::int64>(stamp->numSamples)));
        analysis->setAttribute("numChannels", stamp->numChannels);
    }
    
    // DetectedKey
    auto* dk = new juce::XmlElement("DetectedKey");
    dk->setAttribute("root", static_cast<int>(content.analysis.detectedKey.root));
    dk->setAttribute("scale", static_cast<int>(content.analysis.detectedKey.scale));
    dk->setAttribute("confidence", content.analysis.detectedKey.confidence);
    dk->setAttribute("origin", static_cast<int>(content.analysis.detectedKey.origin));
    analysis->addChildElement(dk);
    
    // SilentGaps
    for (const auto& gap : content.analysis.silentGaps)
    {
        auto* sg = new juce::XmlElement("SilentGap");
        sg->setAttribute("startSample", juce::String(static_cast<juce::int64>(gap.startSample)));
        sg->setAttribute("endSampleExclusive", juce::String(static_cast<juce::int64>(gap.endSampleExclusive)));
        sg->setAttribute("minLevel_dB", gap.minLevel_dB);
        analysis->addChildElement(sg);
    }
    
    // ReferenceFeatures
    if (content.analysis.referenceFeatures.status != ReferenceFeatureStatus::NotRequested)
    {
        auto* rf = new juce::XmlElement("ReferenceFeatures");
        rf->setAttribute("analysisRevision", content.analysis.referenceFeatures.analysisRevision);
        rf->setAttribute("status", static_cast<int>(content.analysis.referenceFeatures.status));
        rf->setAttribute("producer", static_cast<int>(content.analysis.referenceFeatures.producer));
        rf->setAttribute("inputFingerprint", juce::String(static_cast<juce::int64>(content.analysis.referenceFeatures.inputFingerprint)));
        rf->setAttribute("sourceDurationSeconds", archiveSeconds(content.analysis.referenceFeatures.sourceDurationSeconds));
        if (content.analysis.referenceFeatures.errorMessage.isNotEmpty())
            rf->setAttribute("errorMessage", content.analysis.referenceFeatures.errorMessage);
        
        // Pitch notes
        for (const auto& note : content.analysis.referenceFeatures.pitch.notes)
        {
            auto* n = new juce::XmlElement("PitchNote");
            n->setAttribute("start", archiveSeconds(note.startTime));
            n->setAttribute("end", archiveSeconds(note.endTime));
            n->setAttribute("pitch", note.pitch);
            n->setAttribute("originalPitch", note.originalPitch);
            n->setAttribute("pitchOffset", note.pitchOffset);
            n->setAttribute("retuneSpeed", note.retuneSpeed);
            n->setAttribute("pitchDriftScale", note.pitchDriftScale);
            n->setAttribute("vibratoDepth", note.vibratoDepth);
            n->setAttribute("vibratoRate", note.vibratoRate);
            n->setAttribute("outputGainDb", note.outputGainDb);
            rf->addChildElement(n);
        }
        
        // Timing anchors
        for (const auto& anchor : content.analysis.referenceFeatures.timing.anchors)
        {
            auto* a = new juce::XmlElement("TimingAnchor");
            a->setAttribute("anchorId", juce::String(static_cast<juce::int64>(anchor.anchorId)));
            a->setAttribute("sourceSeconds", archiveSeconds(anchor.sourceSeconds));
            a->setAttribute("strength", anchor.strength);
            a->setAttribute("kind", static_cast<int>(anchor.kind));
            a->setAttribute("confidence", anchor.confidence);
            rf->addChildElement(a);
        }
        
        analysis->addChildElement(rf);
    }
    
    if (content.analysis.pitchCurve)
    {
        auto snap = content.analysis.pitchCurve->getSnapshot();
        if (snap)
        {
            auto* pc = new juce::XmlElement("PitchCurve");
            pc->setAttribute("hopSize", snap->getHopSize());
            pc->setAttribute("sampleRate", snap->getSampleRate());
            pc->setAttribute("f0Base64", encodeArchiveFloats(snap->getOriginalF0()));
            const auto& energy = snap->getOriginalEnergy();
            if (!energy.empty())
                pc->setAttribute("energyBase64", encodeArchiveFloats(energy));
            for (const auto& range : snap->getErasedRanges())
            {
                auto* erased = new juce::XmlElement("ErasedRange");
                erased->setAttribute("startFrame", range.startFrame);
                erased->setAttribute("endFrameExclusive", range.endFrameExclusive);
                pc->addChildElement(erased);
            }
            analysis->addChildElement(pc);
        }
    }
    el.addChildElement(analysis);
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
                                // v7: paletteSlot 属性；v6 旧数据按索引确定性补 slot
                                f.paletteSlot = fEl->hasAttribute("slot")
                                    ? fEl->getIntAttribute("slot", filterIndex)
                                    : filterIndex;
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

            seg.parameterSnapshot.retuneSpeed = static_cast<float>(s->getDoubleAttribute("retuneSpeed"));
            seg.parameterSnapshot.pitchDriftScale = static_cast<float>(s->getDoubleAttribute("pitchDriftScale", 1.0));
            seg.parameterSnapshot.vibratoDepth = static_cast<float>(s->getDoubleAttribute("vibratoDepth"));
            seg.parameterSnapshot.vibratoRate = static_cast<float>(s->getDoubleAttribute("vibratoRate"));

            // 再次验证浮点值的有效性
            if (!std::isfinite(seg.parameterSnapshot.retuneSpeed) || !std::isfinite(seg.parameterSnapshot.vibratoDepth) || !std::isfinite(seg.parameterSnapshot.vibratoRate) || !std::isfinite(seg.parameterSnapshot.pitchDriftScale))
                return std::nullopt;

            const auto frameCount = static_cast<size_t>(seg.endFrame - seg.startFrame);
            if (!decodeArchiveFloats(s->getStringAttribute("f0Base64"), seg.f0Data)
                || seg.f0Data.size() != frameCount)
                return std::nullopt;
            if (archiveVersion >= kVersionF0Continuation
                && !decodeArchiveFloats(s->getStringAttribute("baseF0Base64"), seg.baseF0Data))
                return std::nullopt;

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
            stamp.sourceSampleGeneration = static_cast<uint64_t>(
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

        // ReferenceFeatures: 可选，absence 保持默认
        if (auto* rf = analysis->getChildByName("ReferenceFeatures"))
        {
            // 字段读写
            content.analysis.referenceFeatures.analysisRevision = rf->getIntAttribute("analysisRevision");

            const int rfStatus = rf->getIntAttribute("status");
            const int rfProducer = rf->getIntAttribute("producer");
            if (rfStatus < static_cast<int>(ReferenceFeatureStatus::NotRequested) ||
                rfStatus > static_cast<int>(ReferenceFeatureStatus::Failed))
                return std::nullopt;
            if (rfProducer != static_cast<int>(ReferenceFeatureProducer::Unknown) &&
                rfProducer != static_cast<int>(ReferenceFeatureProducer::StandardAuto) &&
                rfProducer != 2 /* legacy GAME producer: tolerated on read */)
                return std::nullopt;
            content.analysis.referenceFeatures.status = static_cast<ReferenceFeatureStatus>(rfStatus);
            content.analysis.referenceFeatures.producer = static_cast<ReferenceFeatureProducer>(rfProducer);
            content.analysis.referenceFeatures.inputFingerprint = rf->getStringAttribute("inputFingerprint").getLargeIntValue();

            const double sourceDurationSeconds = rf->getDoubleAttribute("sourceDurationSeconds");

            // 有效性检查
            if (!std::isfinite(sourceDurationSeconds) || sourceDurationSeconds <= 0)
                return std::nullopt;

            content.analysis.referenceFeatures.sourceDurationSeconds = sourceDurationSeconds;
            content.analysis.referenceFeatures.errorMessage = rf->getStringAttribute("errorMessage");

            // Pitch notes
            for (auto* n : rf->getChildWithTagNameIterator("PitchNote"))
            {
                Note note;
                note.startTime = n->getDoubleAttribute("start");
                note.endTime = n->getDoubleAttribute("end");
                note.pitch = static_cast<float>(n->getDoubleAttribute("pitch"));
                note.originalPitch = static_cast<float>(n->getDoubleAttribute("originalPitch"));
                note.pitchOffset = static_cast<float>(n->getDoubleAttribute("pitchOffset"));
                note.retuneSpeed = static_cast<float>(n->getDoubleAttribute("retuneSpeed"));
                note.pitchDriftScale = static_cast<float>(n->getDoubleAttribute("pitchDriftScale", 1.0));
                note.vibratoDepth = static_cast<float>(n->getDoubleAttribute(
                    "vibratoDepth", PitchControlConfig::kDefaultVibratoDepth));
                note.vibratoRate = static_cast<float>(n->getDoubleAttribute(
                    "vibratoRate", PitchControlConfig::kDefaultVibratoRateHz));
                note.outputGainDb = static_cast<float>(n->getDoubleAttribute("outputGainDb"));

                if (!std::isfinite(note.startTime) || !std::isfinite(note.endTime) ||
                    !std::isfinite(note.pitch) || !std::isfinite(note.originalPitch) ||
                    !std::isfinite(note.pitchOffset) || !std::isfinite(note.retuneSpeed) ||
                    !std::isfinite(note.vibratoDepth) || !std::isfinite(note.vibratoRate) ||
                    !std::isfinite(note.pitchDriftScale) || !std::isfinite(note.outputGainDb) ||
                    note.endTime <= note.startTime)
                    return std::nullopt;

                content.analysis.referenceFeatures.pitch.notes.push_back(note);
            }

            // Timing anchors
            for (auto* a : rf->getChildWithTagNameIterator("TimingAnchor"))
            {
                const int anchorKind = a->getIntAttribute("kind");
                ReferenceTimingAnchor anchor;
                anchor.anchorId = static_cast<uint64_t>(a->getStringAttribute("anchorId").getLargeIntValue());
                anchor.sourceSeconds = a->getDoubleAttribute("sourceSeconds");
                anchor.strength = static_cast<float>(a->getDoubleAttribute("strength"));
                anchor.kind = static_cast<ReferenceTimingAnchorKind>(anchorKind);
                anchor.confidence = static_cast<float>(a->getDoubleAttribute("confidence"));

                // 有效性检查
                if (anchor.anchorId == 0)
                    return std::nullopt;
                if (anchorKind < static_cast<int>(ReferenceTimingAnchorKind::Onset) ||
                    anchorKind > static_cast<int>(ReferenceTimingAnchorKind::PitchTransition))
                    return std::nullopt;
                if (!std::isfinite(anchor.sourceSeconds) || !std::isfinite(anchor.strength) ||
                    !std::isfinite(anchor.confidence) || anchor.sourceSeconds < 0.0
                    || anchor.sourceSeconds > sourceDurationSeconds)
                    return std::nullopt;
                content.analysis.referenceFeatures.timing.anchors.push_back(anchor);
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
        // 文档拒绝），baseF0Data 对齐未校验：与其他加载边界一致做一次归一，
        // 错位 base 按前缀截断或置空。
        normalizeLoadedCorrectionSegmentLengths(restoredCorrectionSegments);
        auto next = content.analysis.pitchCurve->deriveCopy();
        next->replaceCorrectionSegments(restoredCorrectionSegments);
        content.analysis.pitchCurve = std::move(next);
    }

    return restored;
}

void writeSourceWindowToArchive(const SourceWindow& window,
                                juce::XmlElement& element)
{
    auto* sourceWindow = new juce::XmlElement("SourceWindow");
    sourceWindow->setAttribute("sourcePersistentId", window.sourcePersistentId);
    // Note: numeric sourceId is NOT serialized in ARA domain (it's for Capture/Standalone only)
    // ARA domain uses AudioSource persistentID only
    // Both authoritative endpoints retain all binary64 significant digits.
    sourceWindow->setAttribute("startSeconds", archiveSeconds(window.sourceStartSeconds));
    sourceWindow->setAttribute("endSeconds", archiveSeconds(window.sourceEndSeconds));
    element.addChildElement(sourceWindow);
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

} // namespace AraContentArchive
} // namespace OpenTune
