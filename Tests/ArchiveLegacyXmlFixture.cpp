#include "ArchiveLegacyXmlFixture.h"

#include <cmath>
#include <limits>
#include <vector>

namespace OpenTune {
namespace AraContentArchiveLegacyFixture {
namespace {

juce::String archiveSeconds(double seconds)
{
    return juce::String(seconds, std::numeric_limits<double>::max_digits10 - 1, true);
}

juce::String encodeArchiveFloats(const std::vector<float>& values)
{
    return juce::MemoryBlock(values.data(), values.size() * sizeof(float)).toBase64Encoding();
}

void writeSourceWindowToArchive(const SourceWindow& window, juce::XmlElement& element)
{
    auto* sourceWindow = new juce::XmlElement("SourceWindow");
    sourceWindow->setAttribute("sourcePersistentId", window.sourcePersistentId);
    sourceWindow->setAttribute("startSeconds", archiveSeconds(window.sourceStartSeconds));
    sourceWindow->setAttribute("endSeconds", archiveSeconds(window.sourceEndSeconds));
    element.addChildElement(sourceWindow);
}

} // namespace

void serializeAudioModificationContentXml(
    const ContentState& content,
    bool analysisContinuationPending,
    const std::optional<AraContentArchive::ArchivedF0InputStamp>& originalF0InputStamp,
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
        n->setAttribute("isVoiced", note.isVoiced ? 1 : 0);

        if (note.eq.has_value())
        {
            auto* eqEl = new juce::XmlElement("EqSettings");
            eqEl->setAttribute("active", note.eq->active ? 1 : 0);
            for (const auto& f : note.eq->filters)
            {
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

    auto* env = new juce::XmlElement("VolumeEnvelope");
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
            s->setAttribute("f0Base64", encodeArchiveFloats(seg.f0Data));
            if (!seg.baseF0Data.empty())
                s->setAttribute("baseF0Base64", encodeArchiveFloats(seg.baseF0Data));
            s->setAttribute("retuneSpeed", seg.parameterSnapshot.retuneSpeed);
            s->setAttribute("vibratoDepth", seg.parameterSnapshot.vibratoDepth);
            s->setAttribute("vibratoRate", seg.parameterSnapshot.vibratoRate);
            s->setAttribute("pitchDriftScale", seg.parameterSnapshot.pitchDriftScale);
            s->setAttribute("parametersAuthored", seg.parameterSnapshot.parametersAuthored);
            editable->addChildElement(s);
        }
    }

    auto* ps = new juce::XmlElement("PitchShiftSettings");
    ps->setAttribute("semitone", content.pitchShiftSettings.semitone);
    ps->setAttribute("cents", content.pitchShiftSettings.cents);
    editable->addChildElement(ps);

    {
        auto* tg = new juce::XmlElement("TimeGrid");
        for (const auto& h : content.timeGrid->handles())
        {
            auto* he = new juce::XmlElement("Handle");
            he->setAttribute("id", juce::String(static_cast<juce::int64>(h.id)));
            he->setAttribute("sourceSeconds", archiveSeconds(h.source_seconds));
            he->setAttribute("outputSeconds", archiveSeconds(h.output_seconds));
            he->setAttribute("kind", static_cast<int>(h.kind));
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
        analysis->setAttribute("sourceSampleGeneration", juce::String(static_cast<juce::int64>(stamp->sourceContentVersion)));
        analysis->setAttribute("sourceSampleRate", archiveSeconds(stamp->sourceSampleRate));
        analysis->setAttribute("numSamples", juce::String(static_cast<juce::int64>(stamp->numSamples)));
        analysis->setAttribute("numChannels", stamp->numChannels);
    }

    auto* dk = new juce::XmlElement("DetectedKey");
    dk->setAttribute("root", static_cast<int>(content.analysis.detectedKey.root));
    dk->setAttribute("scale", static_cast<int>(content.analysis.detectedKey.scale));
    dk->setAttribute("confidence", content.analysis.detectedKey.confidence);
    dk->setAttribute("origin", static_cast<int>(content.analysis.detectedKey.origin));
    analysis->addChildElement(dk);

    for (const auto& gap : content.analysis.silentGaps)
    {
        auto* sg = new juce::XmlElement("SilentGap");
        sg->setAttribute("startSample", juce::String(static_cast<juce::int64>(gap.startSample)));
        sg->setAttribute("endSampleExclusive", juce::String(static_cast<juce::int64>(gap.endSampleExclusive)));
        sg->setAttribute("minLevel_dB", gap.minLevel_dB);
        analysis->addChildElement(sg);
    }

    const auto rfStatus = content.analysis.referenceFeatures.status;
    if (rfStatus == ReferenceFeatureStatus::Ready || rfStatus == ReferenceFeatureStatus::Failed)
    {
        auto* rf = new juce::XmlElement("ReferenceFeatures");
        rf->setAttribute("status", static_cast<int>(rfStatus));
        rf->setAttribute("producer", static_cast<int>(ReferenceFeatureProducer::StandardAuto));
        rf->setAttribute("inputFingerprint", juce::String(static_cast<juce::int64>(content.analysis.referenceFeatures.inputFingerprint)));

        if (!content.analysis.referenceFeatures.onsetSeconds.empty())
        {
            auto* anchors = new juce::XmlElement("TimingAnchors");
            for (const double onsetSeconds : content.analysis.referenceFeatures.onsetSeconds)
            {
                auto* a = new juce::XmlElement("TimingAnchor");
                a->setAttribute("sourceSeconds", archiveSeconds(onsetSeconds));
                anchors->addChildElement(a);
            }
            rf->addChildElement(anchors);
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

} // namespace AraContentArchiveLegacyFixture
} // namespace OpenTune
