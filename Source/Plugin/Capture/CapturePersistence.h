#pragma once

#include <juce_core/juce_core.h>

namespace OpenTune::Capture {

class CaptureSession;

/**
 * Capture session ↔ binary state codec (CAPz format).
 *
 * Layout:
 *   [u32 CAPTURE_MAGIC = 'CAPz' (0x4341507A)]
 *   [i32 version]
 *   [i32 metadata_xml_length]
 *   [UTF-8 metadata XML (ValueTree::toXmlString)]
 *   [for each non-Capturing segment:
 *       [i64 id]
 *       [i64 creationOrder]
 *       [f64 T_start]
 *       [f64 durationSeconds]
 *       [f64 captureSampleRate]
 *       [i32 captureChannels]
 *       [i32 segmentState]
 *       [i64 hostStartSample]    (authoritative absolute sample position)
 *       [i64 hostSampleCount]    (authoritative sample count)
 *       [i64 takeOriginHostSample]
 *       [i32 numAudioSamples]
 *       [i32 numAudioChannels]
 *       [PCM audio: numAudioChannels * numAudioSamples floats]
 *       [i32 originalF0State]
 *       [i32 detectedKeyRoot]
 *       [i32 detectedKeyScale]
 *       [f32 detectedKeyConfidence]
 *       [i32 detectedKeyOrigin]
 *       [pitch curve payload:
 *           [i32 hasCurve]
 *           if hasCurve:
 *               [i32 hopSize][f64 sampleRate][f64 originSeconds]
 *               [f32[] originalF0][f32[] originalEnergy]
 *               [i32 segmentCount][per segment:
 *                   [i32 startFrame][i32 endFrame][f32[] f0Data]
 *                   [i32 source][f32[] baseF0Data]
 *                   [f32 retuneSpeed][f32 vibratoDepth][f32 vibratoRate][f32 pitchDriftScale]
 *                   [i32 retuneSpeedAuthored]
 *               ]
 *               [i32 erasedRangeCount][per range: [i32 startFrame][i32 endFrameExclusive]]
 *       ]
 *       [i32 noteCount][per note:
 *           [f64 startTime][f64 endTime][f32 pitch][f32 originalPitch][f32 pitchOffset]
 *           [f32 retuneSpeed][f32 pitchDriftScale][f32 vibratoDepth][f32 vibratoRate]
 *           [f32 outputGainDb][i32 isVoiced]
 *           [i32 hasEq] if hasEq: [i32 active][i32 filterCount][per filter:
 *               [i32 type][f32 frequencyHz][f32 gainDb][f32 q][i32 paletteSlot][i32 bypassed]]
 *       ]
 *       [i32 volumeEnvelopePointCount][per point: [f64 timeSeconds][f32 gainDb]]
 *       [i32 pitchShiftSemitone][i32 pitchShiftCents]
 *   ]
 *   [u32 CAPTURE_END_MAGIC = 'xCAP' (0x78434150)]
 *
 * The metadata XML is a redundant header mirror (id/creationOrder plus the
 * presentation fields); the per-segment binary records below are authoritative.
 *
 * CaptureSegmentContent is the persisted content owner. ContentRenderService is
 * republished from the restored owner snapshot; it is not persistence state.
 *
 * The writer always emits the current (v19) payload layout. The reader accepts
 * CAPz versions 12 through 19. Per-segment payload differences by version:
 *   v12: no erased ranges, no baseF0Data.
 *   v13: adds erased F0 ranges.
 *   v14: adds correction baseF0Data, written before `source`.
 *   v15: adds i64 takeOriginHostSample after hostSampleCount.
 *   v16: adds f64 originSeconds after sampleRate.
 *   v17: transient layout without baseF0Data or the four segment parameters.
 *   v18: baseF0Data after `source`; parameters ordered retuneSpeed,
 *        vibratoDepth, vibratoRate, pitchDriftScale.
 *   v19: adds i32 retuneSpeedAuthored after the four segment parameters; older
 *        archives read it as false, i.e. the Note's retuneSpeed drives audio.
 */
class CapturePersistence
{
public:
    static constexpr int kArchiveVersion = 19;

    static juce::MemoryBlock serialize(const CaptureSession& session);
    static bool deserialize(CaptureSession& session, const juce::MemoryBlock& block);
};

}  // namespace OpenTune::Capture
