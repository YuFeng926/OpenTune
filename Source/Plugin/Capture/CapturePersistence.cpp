
#include "CapturePersistence.h"

#include "CaptureSession.h"
#include "../../Content/EditableContentSnapshot.h"
#include "../../Utils/AppLogger.h"
#include "../../Utils/ChannelLayoutLogger.h"
#include "../../Utils/TimeCoordinate.h"
#include "../../Utils/PitchCurve.h"
#include "../../Utils/NoteEqSettings.h"

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_data_structures/juce_data_structures.h>

#include <cstring>
#include <vector>

namespace OpenTune::Capture {

namespace {
    // CAPz archive. The writer always emits the current v19 layout; the reader
    // accepts v12–v19 and reads each version's payload per fileVersion:
    //   v12: no erased ranges, no baseF0Data.
    //   v13: adds erased F0 ranges.
    //   v14: adds correction-segment baseF0Data (written before `source`).
    //   v15: adds per-segment i64 takeOriginHostSample after hostSampleCount.
    //   v16: adds f64 originSeconds after sampleRate.
    //   v17: transient layout with neither baseF0Data nor the four segment parameters.
    //   v18: baseF0Data after `source`; parameters ordered retuneSpeed, vibratoDepth,
    //        vibratoRate, pitchDriftScale.
    //   v19: adds per-segment i32 retuneSpeedAuthored after the four parameters.
    // Per-segment fixed bytes + embedded PCM audio + unified VolumeEnvelope
    // + erased F0 ranges + correction base/parameter snapshot.
    // Audio travels with CaptureSegmentContent.
    constexpr uint32_t kCaptureMagic    = 0x4341507A;  // 'CAPz' little-endian
    constexpr uint32_t kCaptureEndMagic = 0x78434150;  // 'xCAP' little-endian

    void writeFloatVector(juce::MemoryOutputStream& stream, const std::vector<float>& values)
    {
        stream.writeInt(static_cast<int>(values.size()));
        if (!values.empty())
            stream.write(values.data(), sizeof(float) * values.size());
    }

    std::vector<float> readFloatVector(juce::MemoryInputStream& stream)
    {
        const int count = stream.readInt();
        std::vector<float> values(static_cast<size_t>(juce::jmax(0, count)));
        if (!values.empty()) {
            const int byteCount = static_cast<int>(sizeof(float) * values.size());
            stream.read(values.data(), byteCount);
        }
        return values;
    }

    void writePitchCurve(juce::MemoryOutputStream& stream, const std::shared_ptr<const PitchCurveSnapshot>& snapshot)
    {
        stream.writeInt(snapshot ? 1 : 0);
        if (!snapshot)
            return;

        stream.writeInt(snapshot->getHopSize());
        stream.writeDouble(snapshot->getSampleRate());
        // F0 帧 0 的来源时间：切片保留的子帧相位，回档必须还原。
        stream.writeDouble(snapshot->getOriginSeconds());
        writeFloatVector(stream, snapshot->getOriginalF0());
        writeFloatVector(stream, snapshot->getOriginalEnergy());

        const auto& segments = snapshot->getCorrectionSegments();
        stream.writeInt(static_cast<int>(segments.size()));
        for (const auto& segment : segments) {
            stream.writeInt(segment.startFrame);
            stream.writeInt(segment.endFrame);
            writeFloatVector(stream, segment.f0Data);
            stream.writeInt(static_cast<int>(segment.source));
            writeFloatVector(stream, segment.baseF0Data);
            stream.writeFloat(segment.parameterSnapshot.retuneSpeed);
            stream.writeFloat(segment.parameterSnapshot.vibratoDepth);
            stream.writeFloat(segment.parameterSnapshot.vibratoRate);
            stream.writeFloat(segment.parameterSnapshot.pitchDriftScale);
            stream.writeInt(segment.parameterSnapshot.retuneSpeedAuthored ? 1 : 0);
        }
        const auto& erasedRanges = snapshot->getErasedRanges();
        stream.writeInt(static_cast<int>(erasedRanges.size()));
        for (const auto& range : erasedRanges) {
            stream.writeInt(range.startFrame);
            stream.writeInt(range.endFrameExclusive);
        }
    }

    std::shared_ptr<PitchCurve> readPitchCurve(juce::MemoryInputStream& stream, int fileVersion)
    {
        if (stream.readInt() == 0)
            return nullptr;

        auto curve = std::make_shared<PitchCurve>();
        curve->setHopSize(stream.readInt());
        curve->setSampleRate(stream.readDouble());
        // v16+ carries the F0 frame-0 origin; earlier versions read as 0.
        const double originSeconds = fileVersion >= 16 ? stream.readDouble() : 0.0;
        curve->setOriginalF0(readFloatVector(stream));
        curve->setOriginalEnergy(readFloatVector(stream));

        const int segmentCount = stream.readInt();
        std::vector<PitchCorrectionSegment> segments;
        segments.reserve(static_cast<size_t>(juce::jmax(0, segmentCount)));
        for (int i = 0; i < segmentCount; ++i) {
            PitchCorrectionSegment segment;
            segment.startFrame = stream.readInt();
            segment.endFrame = stream.readInt();
            segment.f0Data = readFloatVector(stream);
            // v14–v16 write baseF0Data before `source`; v17 has none; v18 writes it after.
            if (fileVersion >= 14 && fileVersion <= 16)
                segment.baseF0Data = readFloatVector(stream);
            segment.source = static_cast<PitchCorrectionSegment::Source>(stream.readInt());
            if (fileVersion >= 18)
                segment.baseF0Data = readFloatVector(stream);
            // Four segment parameters: absent in v17; old order through v16, new in v18.
            if (fileVersion != 17) {
                segment.parameterSnapshot.retuneSpeed = stream.readFloat();
                if (fileVersion >= 18) {
                    segment.parameterSnapshot.vibratoDepth = stream.readFloat();
                    segment.parameterSnapshot.vibratoRate = stream.readFloat();
                    segment.parameterSnapshot.pitchDriftScale = stream.readFloat();
                } else {
                    segment.parameterSnapshot.pitchDriftScale = stream.readFloat();
                    segment.parameterSnapshot.vibratoDepth = stream.readFloat();
                    segment.parameterSnapshot.vibratoRate = stream.readFloat();
                }
            }
            // v19+ 记录段 retuneSpeed 的授权源；旧档读回 false（音符是权威）。
            if (fileVersion >= 19)
                segment.parameterSnapshot.retuneSpeedAuthored = stream.readInt() != 0;
            segments.push_back(std::move(segment));
        }
        std::vector<F0FrameRange> erasedRanges;
        if (fileVersion >= 13) {
            const int erasedRangeCount = stream.readInt();
            erasedRanges.reserve(static_cast<size_t>(juce::jmax(0, erasedRangeCount)));
            for (int i = 0; i < erasedRangeCount; ++i)
                erasedRanges.push_back({stream.readInt(), stream.readInt()});
        }
        // 加载边界的一次性归一：恢复 f0Data 与帧跨度的不变量。原轨无声但修正
        // 有声的段数据原样保留，由声码器掩码的来源前置判断路由到声码器。
        normalizeLoadedCorrectionSegmentLengths(segments);
        curve->replaceCorrectionSegments(segments);
        if (!erasedRanges.empty())
            curve->replaceErasedRangesInRange(0, static_cast<int>(curve->size()), erasedRanges);
        // The origin is written once, after every field is in place.
        curve->setOriginSeconds(originSeconds);
        return curve;
    }
}  // namespace

juce::MemoryBlock CapturePersistence::serialize(const CaptureSession& session)
{
    juce::MemoryBlock out;
    juce::MemoryOutputStream stream(out, false);

    // ── 1. Build ValueTree metadata for each persistable segment ─────────
    juce::ValueTree root("CaptureSession");
    int persistedCount = 0;
    {
        std::lock_guard<std::mutex> lock(session.mutableMutex_);
        for (const auto& seg : session.mutableSegments_) {
            const auto s = seg->getState();
            if (s == SegmentState::Capturing)
                continue;
            juce::ValueTree segNode("Segment");
            segNode.setProperty("id", juce::String(seg->contentKey.objectId), nullptr);
            segNode.setProperty("creationOrder", juce::String(seg->creationOrder), nullptr);
            segNode.setProperty("T_start", seg->T_start.load(std::memory_order_acquire), nullptr);
            segNode.setProperty("durationSeconds", seg->durationSeconds, nullptr);
            segNode.setProperty("captureSampleRate", seg->captureSampleRate, nullptr);
            segNode.setProperty("captureChannels", seg->captureChannels, nullptr);
            segNode.setProperty("noteTopologyInitialized",
                                seg->content->content().noteTopologyInitialized ? 1 : 0, nullptr);
            root.appendChild(segNode, nullptr);
            ++persistedCount;
        }
    }

    // ── 2. Magic + metadata XML + per-segment records ────────────────────
    stream.writeInt(static_cast<int>(kCaptureMagic));
    stream.writeInt(CapturePersistence::kArchiveVersion);

    const juce::String xml = root.toXmlString();
    const auto xmlUtf8 = xml.toRawUTF8();
    const auto xmlLen = static_cast<int>(std::strlen(xmlUtf8));
    stream.writeInt(xmlLen);
    stream.write(xmlUtf8, static_cast<size_t>(xmlLen));

    {
        std::lock_guard<std::mutex> lock(session.mutableMutex_);
        for (const auto& seg : session.mutableSegments_) {
            const auto s = seg->getState();
            if (s == SegmentState::Capturing)
                continue;
            const auto snap = seg->content->snapshotContent();

            stream.writeInt64(static_cast<juce::int64>(seg->contentKey.objectId));
            stream.writeInt64(static_cast<juce::int64>(seg->creationOrder));
            stream.writeDouble(seg->T_start.load(std::memory_order_acquire));
            stream.writeDouble(seg->durationSeconds);
            stream.writeDouble(seg->captureSampleRate);
            stream.writeInt(seg->captureChannels);
            stream.writeInt(static_cast<int>(s));
            // Authoritative absolute sample range (sole recovery truth for playback position).
            stream.writeInt64(seg->hostStartSample.load(std::memory_order_acquire));
            stream.writeInt64(seg->hostSampleCount.load(std::memory_order_acquire));
            // Take 原点：来源窗口按 (hostStartSample - takeOrigin) 还原。
            stream.writeInt64(static_cast<juce::int64>(seg->takeOriginHostSample));

            int numSamples = 0;
            int numChannels = 0;
            if (snap->audioBuffer) {
                numSamples = snap->audioBuffer->getNumSamples();
                numChannels = snap->audioBuffer->getNumChannels();
            }
            stream.writeInt(numSamples);
            stream.writeInt(numChannels);
            if (numSamples > 0 && numChannels > 0) {
                for (int ch = 0; ch < numChannels; ++ch) {
                    stream.write(snap->audioBuffer->getReadPointer(ch),
                                 sizeof(float) * static_cast<size_t>(numSamples));
                }
            }

            stream.writeInt(static_cast<int>(snap->originalF0State));
            stream.writeInt(static_cast<int>(snap->detectedKey.root));
            stream.writeInt(static_cast<int>(snap->detectedKey.scale));
            stream.writeFloat(snap->detectedKey.confidence);
            stream.writeInt(static_cast<int>(snap->detectedKey.origin));
            writePitchCurve(stream, snap->pitchCurve);

            stream.writeInt(static_cast<int>(snap->notes.size()));
            for (const auto& note : snap->notes) {
                stream.writeDouble(note.startTime);
                stream.writeDouble(note.endTime);
                stream.writeFloat(note.pitch);
                stream.writeFloat(note.originalPitch);
                stream.writeFloat(note.pitchOffset);
                stream.writeFloat(note.retuneSpeed);
                stream.writeFloat(note.pitchDriftScale);
                stream.writeFloat(note.vibratoDepth);
                stream.writeFloat(note.vibratoRate);
                stream.writeFloat(note.outputGainDb);
                stream.writeInt(note.isVoiced ? 1 : 0);

                // v10: Per-note EQ settings — filter count + per-filter type/frequency/gain/q/slot
                stream.writeInt(note.eq.has_value() ? 1 : 0);
                if (note.eq.has_value()) {
                    const auto& eq = *note.eq;
                    stream.writeInt(eq.active ? 1 : 0);
                    const int filterCount = static_cast<int>(eq.filters.size());
                    stream.writeInt(filterCount);
                    for (int fi = 0; fi < filterCount; ++fi) {
                        const auto& f = eq.filters[static_cast<size_t>(fi)];
                        stream.writeInt(static_cast<int>(f.type));
                        stream.writeFloat(f.frequencyHz);
                        stream.writeFloat(f.gainDb);
                        stream.writeFloat(f.q);
                        stream.writeInt(f.paletteSlot);
                        stream.writeInt(f.bypassed ? 1 : 0);
                    }
                }
            }
            const auto& envelopePoints = snap->volumeEnvelope.points();
            stream.writeInt(static_cast<int>(envelopePoints.size()));
            for (const auto& point : envelopePoints) {
                stream.writeDouble(point.timeSeconds);
                stream.writeFloat(point.gainDb);
            }
            stream.writeInt(snap->pitchShiftSettings.semitone);
            stream.writeInt(snap->pitchShiftSettings.cents);
        }
    }

    stream.writeInt(static_cast<int>(kCaptureEndMagic));
    stream.flush();

    ChannelLayoutLog::logPersistenceSerialize(persistedCount);
    return out;
}

bool CapturePersistence::deserialize(CaptureSession& session, const juce::MemoryBlock& block)
{
    if (block.getSize() < sizeof(uint32_t) * 2)
        return false;

    juce::MemoryInputStream stream(block.getData(), block.getSize(), false);
    const uint32_t magic = static_cast<uint32_t>(stream.readInt());
    if (magic != kCaptureMagic) {
        ChannelLayoutLog::logPersistenceDeserializeReject(magic);
        return false;
    }
    const int fileVersion = stream.readInt();
    if (fileVersion < 12 || fileVersion > CapturePersistence::kArchiveVersion)
        return false;

    // ── 1. Read metadata XML and parse ValueTree ────────────────────────
    const int xmlLen = stream.readInt();
    if (xmlLen <= 0 || xmlLen > 1024 * 1024)  // 1 MB sanity limit
        return false;
    juce::HeapBlock<char> xmlBuf(static_cast<size_t>(xmlLen) + 1);
    if (stream.read(xmlBuf.getData(), xmlLen) != xmlLen)
        return false;
    xmlBuf[xmlLen] = '\0';

    auto xmlElement = juce::XmlDocument::parse(juce::String::fromUTF8(xmlBuf.getData(), xmlLen));
    if (xmlElement == nullptr)
        return false;
    const auto root = juce::ValueTree::fromXml(*xmlElement);
    if (!root.isValid() || root.getType() != juce::Identifier("CaptureSession"))
        return false;

    // ── 2. Read each segment's fixed-bytes record + embedded audio ───────
    struct PersistedSegment {
        uint64_t id;
        uint64_t creationOrder;
        double   T_start;
        double   durationSeconds;
        double   captureSampleRate;
        int      captureChannels;
        SegmentState segmentState{SegmentState::Processing};
        int64_t  hostStartSample{0};
        int64_t  hostSampleCount{0};
        int64_t  takeOriginHostSample{0};
        std::shared_ptr<juce::AudioBuffer<float>> audio;
        OriginalF0State originalF0State{OriginalF0State::NotRequested};
        DetectedKey detectedKey;
        std::shared_ptr<PitchCurve> pitchCurve;
        std::vector<Note> notes;
        AutomationLane volumeEnvelope;
        PitchShiftSettings pitchShiftSettings;
        bool noteTopologyInitialized{false};
    };
    std::vector<PersistedSegment> persisted;
    persisted.reserve(static_cast<size_t>(root.getNumChildren()));

    for (int i = 0; i < root.getNumChildren(); ++i) {
        const auto segNode = root.getChild(i);
        if (segNode.getType() != juce::Identifier("Segment"))
            continue;

        PersistedSegment p {};
        p.id                = static_cast<uint64_t>(segNode.getProperty("id").toString().getLargeIntValue());
        p.creationOrder     = static_cast<uint64_t>(segNode.getProperty("creationOrder").toString().getLargeIntValue());

        const uint64_t fileId = static_cast<uint64_t>(stream.readInt64());
        if (fileId != p.id) return false;
        const uint64_t fileCreationOrder = static_cast<uint64_t>(stream.readInt64());
        if (fileCreationOrder != p.creationOrder) return false;
        p.T_start           = stream.readDouble();
        p.durationSeconds   = stream.readDouble();
        p.captureSampleRate = stream.readDouble();
        p.captureChannels   = stream.readInt();
        p.segmentState      = static_cast<SegmentState>(stream.readInt());
        p.hostStartSample   = stream.readInt64();
        p.hostSampleCount   = stream.readInt64();
        // v15+ writes the take origin explicitly; v12–v14 read as the root segment origin.
        p.takeOriginHostSample = fileVersion >= 15 ? stream.readInt64() : p.hostStartSample;

        const int numAudioSamples  = stream.readInt();
        const int numAudioChannels = stream.readInt();
        if (numAudioSamples > 0 && numAudioChannels > 0) {
            p.audio = std::make_shared<juce::AudioBuffer<float>>(numAudioChannels, numAudioSamples);
            for (int ch = 0; ch < numAudioChannels; ++ch) {
                stream.read(p.audio->getWritePointer(ch),
                            sizeof(float) * static_cast<size_t>(numAudioSamples));
            }
        }
        p.originalF0State = static_cast<OriginalF0State>(stream.readInt());
        p.detectedKey.root = static_cast<Key>(stream.readInt());
        p.detectedKey.scale = static_cast<Scale>(stream.readInt());
        p.detectedKey.confidence = stream.readFloat();
        p.detectedKey.origin = static_cast<Origin>(stream.readInt());
        p.pitchCurve = readPitchCurve(stream, fileVersion);

        const int noteCount = stream.readInt();
        if (noteCount < 0)
            return false;
        p.notes.reserve(static_cast<size_t>(noteCount));
        for (int noteIndex = 0; noteIndex < noteCount; ++noteIndex) {
            Note note;
            note.startTime = stream.readDouble();
            note.endTime = stream.readDouble();
            note.pitch = stream.readFloat();
            note.originalPitch = stream.readFloat();
            note.pitchOffset = stream.readFloat();
            note.retuneSpeed = stream.readFloat();
            note.pitchDriftScale = stream.readFloat();
            note.vibratoDepth = stream.readFloat();
            note.vibratoRate = stream.readFloat();
            note.outputGainDb = stream.readFloat();
            note.isVoiced = stream.readInt() != 0;

            // Per-note EQ settings
            if (stream.readInt() == 1) {
                EqSettings eq;
                eq.active = stream.readInt() != 0;

                // v9+: filter count + per-filter type/frequency/gain/q [+ v10 slot]
                // 数量上限是格式契约（写端最多 kMaxFilters 个），不是 isValid() 的重复：
                // 损坏档声明 1e9 个滤波器时，这里挡住 reserve 的巨量申请与空转读流。
                const int filterCount = stream.readInt();
                if (filterCount <= 0 || filterCount > EqSettings::kMaxFilters)
                    return false;
                eq.filters.clear();
                eq.filters.reserve(static_cast<size_t>(filterCount));
                for (int fi = 0; fi < filterCount; ++fi) {
                    const int typeInt = stream.readInt();
                    const float freq = stream.readFloat();
                    const float gain = stream.readFloat();
                    const float q = stream.readFloat();
                    if (typeInt < 0 || typeInt > static_cast<int>(EqFilterType::HighCut))
                        return false;
                    EqFilter f;
                    f.type = static_cast<EqFilterType>(typeInt);
                    f.frequencyHz = freq;
                    f.gainDb = gain;
                    f.q = q;
                    f.paletteSlot = stream.readInt();
                    f.bypassed = stream.readInt() != 0;
                    eq.filters.push_back(f);
                }

                if (!eq.isValid())
                    return false;
                note.eq = eq;
            }

            p.notes.push_back(note);
        }
        p.noteTopologyInitialized = segNode.hasProperty("noteTopologyInitialized")
            ? static_cast<int>(segNode.getProperty("noteTopologyInitialized", 0)) != 0
            : !p.notes.empty();
        const int envelopeCount = stream.readInt();
        if (envelopeCount < 0)
            return false;
        std::vector<AutomationPoint> envelopePoints;
        envelopePoints.reserve(static_cast<size_t>(envelopeCount));
        for (int envIndex = 0; envIndex < envelopeCount; ++envIndex) {
            AutomationPoint point;
            point.timeSeconds = stream.readDouble();
            point.gainDb = stream.readFloat();
            envelopePoints.push_back(point);
        }
        p.volumeEnvelope = AutomationLane::fromSnapshot(envelopePoints);
        p.pitchShiftSettings.semitone = stream.readInt();
        p.pitchShiftSettings.cents = stream.readInt();
        if (p.pitchCurve == nullptr
            && (!p.notes.empty() || !p.pitchShiftSettings.isIdentity()))
            return false;

        persisted.push_back(std::move(p));
    }

    // End-magic check.
    const uint32_t endMagic = static_cast<uint32_t>(stream.readInt());
    if (endMagic != kCaptureEndMagic) {
        AppLogger::log("CapturePersistence: invalid end magic");
        return false;
    }

    // Replace semantics: old segments are removed from mutableSegments_ and remain
    // owned by the previous published view until all audio readers leave. A key
    // reused by the archive appears in the new view's key set, so it is never
    // queued for retire — the restored segment republishes the same CRS cache.
    {
        std::lock_guard<std::mutex> lock(session.mutableMutex_);
        session.mutableSegments_.clear();
        session.activeDisplaySegmentId_ = 0;
    }

    // ── 3. Rebuild segments ──────────────────────────────────────────────
    uint64_t maxIdSeen = 0;
    std::vector<ContentKey> keysToPublish;
    for (auto& p : persisted) {
        // 载入边界不变量：权威整数跨度必须与 PCM 样本数一致，不一致的记录不参与恢复。
        if (p.hostSampleCount > 0 && p.audio != nullptr
            && static_cast<int64_t>(p.audio->getNumSamples()) != p.hostSampleCount) {
            AppLogger::warn("CapturePersistence: dropping segment id="
                            + juce::String(static_cast<juce::int64>(p.id))
                            + " hostSampleCount=" + juce::String(static_cast<juce::int64>(p.hostSampleCount))
                            + " pcmSamples=" + juce::String(p.audio->getNumSamples()));
            continue;
        }
        auto seg = std::make_shared<CaptureSegment>();
        seg->contentKey = ContentKey{DomainKind::RegularVST3Capture, p.id, 0};
        seg->creationOrder = p.creationOrder;
        seg->captureSampleRate = p.captureSampleRate;
        seg->captureChannels = p.captureChannels;
        // Restore authoritative absolute sample range directly from persisted values.
        seg->hostStartSample.store(p.hostStartSample, std::memory_order_release);
        seg->hostSampleCount.store(p.hostSampleCount, std::memory_order_release);
        // 来源窗口的 take 原点必须随段一起恢复。
        seg->takeOriginHostSample = p.takeOriginHostSample;
        // T_start/durationSeconds: UI/presentation only; also restored from persisted values.
        seg->T_start.store(p.T_start, std::memory_order_release);
        seg->durationSeconds = p.durationSeconds;

        seg->content = std::make_unique<CaptureSegmentContent>(p.id);

        if (p.audio && p.audio->getNumSamples() > 0) {
            seg->content->applyAudioBuffer(*p.audio, p.captureSampleRate);
            // 来源窗口按 take 本地整数位置还原：两端各投影一次，不经秒值累加。
            const int64_t localStartSample =
                juce::jmax<int64_t>(0, p.hostStartSample - p.takeOriginHostSample);
            auto& restored = seg->content->content();
            restored.sourceWindow.sourceStartSeconds = TimeCoordinate::samplesToSeconds(
                localStartSample, p.captureSampleRate);
            restored.sourceWindow.sourceEndSeconds = TimeCoordinate::samplesToSeconds(
                localStartSample + p.hostSampleCount, p.captureSampleRate);
            // 持久化的 PCM 就是该段自身：它的本地 sample 0 落在 take 本地
            // localStartSample 上，PCM 原点必须与来源窗口同一个数，否则
            // 44.1k 发布路径会把 take 偏移在已裁 PCM 上再扣一次。
            restored.nativeSource.firstSourceSample = localStartSample;
            restored.firstCanonicalSample = TimeCoordinate::secondsToSamplesNearest(
                TimeCoordinate::samplesToSeconds(localStartSample, p.captureSampleRate),
                TimeCoordinate::kRenderSampleRate);
        }
        seg->content->applyDetectedKey(p.detectedKey);
        const bool hasPitchCurve = p.pitchCurve != nullptr;
        if (p.pitchCurve) {
            auto pitchCurve = std::move(p.pitchCurve);
            const auto pitchSnapshot = pitchCurve->getSnapshot();
            PitchShiftEditState pitchShiftState;
            pitchShiftState.settings = p.pitchShiftSettings;
            pitchShiftState.notes = std::move(p.notes);
            pitchShiftState.segments = pitchSnapshot->getCorrectionSegments();
            if (p.originalF0State == OriginalF0State::Ready)
                seg->content->applyOriginalF0(std::move(pitchCurve));
            else
                seg->content->applyPitchCurve(std::move(pitchCurve));
            seg->content->applyPitchShiftState(pitchShiftState);
        }
        if (p.originalF0State != OriginalF0State::Ready || !hasPitchCurve)
            seg->content->applyOriginalF0State(p.originalF0State);

        // Envelope revision 不落盘，恢复端由 owner 推进新 revision。
        seg->content->applyVolumeEnvelope(std::move(p.volumeEnvelope));

        // 持久化的拓扑初始化标志最终覆盖恢复路径中写 notes 但未置位该标志的中间步骤（applyPitchShiftState）。
        seg->content->content().noteTopologyInitialized = p.noteTopologyInitialized;

        const bool ready = p.originalF0State == OriginalF0State::Ready;
        // Preserve Failed state: do not promote to Edited even if F0 is Ready.
        const auto restoredState = (ready && p.segmentState != SegmentState::Failed)
            ? SegmentState::Edited : p.segmentState;
        seg->setState(restoredState);
        const auto restoredKey = seg->contentKey;

        if (p.creationOrder > maxIdSeen)
            maxIdSeen = p.creationOrder;

        {
            std::lock_guard<std::mutex> lock(session.mutableMutex_);
            if (restoredState == SegmentState::Edited)
                session.activeDisplaySegmentId_ = p.id;
            session.mutableSegments_.push_back(std::move(seg));
        }
        keysToPublish.push_back(restoredKey);
    }

    {
        std::lock_guard<std::mutex> lock(session.mutableMutex_);
        if (maxIdSeen > session.idCounter_)
            session.idCounter_ = maxIdSeen;
    }
    // Publish restored audio to CRS first: the published view freezes each
    // replacement source together with its fixed geometry in one entry.
    if (session.bindings_.publishPlaybackSource) {
        for (const ContentKey& key : keysToPublish) {
            auto* seg = session.findSegmentByContentKey(key);
            if (!seg) continue;
            const auto snap = seg->content->snapshotContent();
            if (snap->audioBuffer) {
                session.bindings_.publishPlaybackSource(seg->contentKey, snap);
            }
        }
    }
    session.publishSegmentsView();

    // Restore: owner truth (audio + pitch curve + detected key) already persisted.
    // CRS republished above; now immediately rebuild render cache from restored owner truth.
    if (session.bindings_.requestFullRender) {
        for (const ContentKey& key : keysToPublish) {
            auto* seg = session.findSegmentByContentKey(key);
            if (!seg || seg->durationSeconds <= 0.0)
                continue;
            session.bindings_.requestFullRender(key);
        }
    }

    // A structurally complete archive is valid even when it holds no segments.
    return true;
}

}  // namespace OpenTune::Capture
