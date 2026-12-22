#include "ContentSnapshotProjection.h"

namespace OpenTune {

EditableContentSnapshot makeContentSnapshot(const ContentState& state)
{
    EditableContentSnapshot snap;
    snap.sourceWindow = state.sourceWindow;
    snap.audioBuffer = state.audioBuffer;
    // audioSampleRate 与 audioBuffer 绑定：无 PCM 的内容（ARA/Capture 未落音频）不报告采样率。
    snap.audioSampleRate = state.audioBuffer != nullptr ? state.sampleRate : 0.0;
    snap.audioRevision = state.audioRevision;
    snap.nativeSource = state.nativeSource;
    snap.firstCanonicalSample = state.firstCanonicalSample;
    snap.notes = state.notes;
    snap.pitchCurve = state.analysis.pitchCurve != nullptr
        ? state.analysis.pitchCurve->getSnapshot()
        : nullptr;
    snap.timeGrid = state.timeGrid;
    snap.pitchShiftSettings = state.pitchShiftSettings;
    snap.originalF0State = state.analysis.originalF0State;
    snap.originalF0FailureReason = state.analysis.originalF0FailureReason;
    snap.detectedKey = state.analysis.detectedKey;
    snap.silentGaps = state.analysis.silentGaps;
    snap.silentGapsAnalyzed = state.analysis.silentGapsAnalyzed;
    snap.referenceFeatures = state.analysis.referenceFeatures;
    snap.volumeEnvelope = state.volumeEnvelope;
    snap.notesRevision = state.notesRevision;
    snap.noteTopologyInitialized = state.noteTopologyInitialized;
    snap.pitchRevision = state.pitchRevision;
    snap.timeGridRevision = state.timeGridRevision;
    snap.analysisRevision = state.analysis.analysisRevision;
    snap.keyRevision = state.keyRevision;
    snap.pitchShiftRevision = state.pitchShiftRevision;
    snap.contentRevision = state.contentRevision;
    return snap;
}

ContentState contentStateFromSnapshot(const EditableContentSnapshot& snapshot)
{
    ContentState state;
    state.sourceWindow = snapshot.sourceWindow;
    state.audioBuffer = snapshot.audioBuffer;
    state.sampleRate = snapshot.audioSampleRate;
    state.nativeSource = snapshot.nativeSource;
    state.firstCanonicalSample = snapshot.firstCanonicalSample;
    state.notes = snapshot.notes;
    state.timeGrid = snapshot.timeGrid;
    state.pitchShiftSettings = snapshot.pitchShiftSettings;
    state.volumeEnvelope = snapshot.volumeEnvelope;
    state.notesRevision = snapshot.notesRevision;
    state.noteTopologyInitialized = snapshot.noteTopologyInitialized;
    state.pitchRevision = snapshot.pitchRevision;
    state.timeGridRevision = snapshot.timeGridRevision;
    state.keyRevision = snapshot.keyRevision;
    state.pitchShiftRevision = snapshot.pitchShiftRevision;
    // contentRevision 不随投影复制：反向投影构造的是新 ContentState（新内容身份），
    // 运行时 revision 从默认 1 开始，这不是运行时 revision restore。
    state.audioRevision = snapshot.audioRevision;
    state.analysis.pitchCurve = PitchCurve::fromSnapshot(snapshot.pitchCurve);
    state.analysis.setOriginalF0State(snapshot.originalF0State);
    state.analysis.analysisRevision = snapshot.analysisRevision;
    state.analysis.originalF0FailureReason = snapshot.originalF0FailureReason;
    state.analysis.detectedKey = snapshot.detectedKey;
    state.analysis.silentGaps = snapshot.silentGaps;
    state.analysis.silentGapsAnalyzed = snapshot.silentGapsAnalyzed;
    state.analysis.referenceFeatures = snapshot.referenceFeatures;
    return state;
}

} // namespace OpenTune
