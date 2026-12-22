#include "Control/ContentHandles.h"
#include "Control/ControlJson.h"
#include "Control/Ops/EditSupport.h"
#include "Control/Ops/OpsRegistry.h"
#include "Control/Ops/OpsSupport.h"
#include "Control/Ops/WriteEnvelope.h"
#include "Content/ContentEditCommands.h"
#include "Content/ContentState.h"
#include "Content/NoteIndex.h"
#include "Content/StandaloneClipContent.h"
#include "PluginProcessor.h"
#include "ProcessorFixture.h"
#include "TestAssert.h"
#include "Utils/F0Timeline.h"
#include "Utils/Note.h"
#include "Utils/NoteGeneratorTypes.h"
#include "Utils/PitchCurve.h"
#include "Utils/PitchUtils.h"
#include "Utils/ScaleSnap.h"
#include "Utils/ScaleUiMapping.h"
#include "Utils/TuningConfig.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

using namespace OpenTune;
using OpenTune::TestSupport::ProcessorFixture;

namespace {

ContentKey createClipWithOutOfOrderNotes(OpenTuneAudioProcessor& processor)
{
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return {};
    const auto key = repository->createClip();
    auto* content = repository->findClip(key);
    if (content == nullptr)
        return {};

    constexpr int hopSize = 256;
    constexpr int frameCount = 100;
    ContentState state;
    state.sampleRate = 1000.0;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, frameCount * hopSize);
    audio->clear();
    state.audioBuffer = std::move(audio);
    auto curve = std::make_shared<PitchCurve>();
    curve->setSampleRate(state.sampleRate);
    curve->setHopSize(hopSize);
    curve->setOriginalF0(std::vector<float>(frameCount, 220.0f));
    state.analysis.originalF0State = OriginalF0State::Ready;
    state.analysis.pitchCurve = std::move(curve);

    Note late;
    late.startTime = 2.0;
    late.endTime = 4.0;
    late.pitch = 300.0f;
    late.originalPitch = 300.0f;
    Note early;
    early.startTime = 0.0;
    early.endTime = 1.0;
    early.pitch = 100.0f;
    early.originalPitch = 100.0f;
    Note middle;
    middle.startTime = 0.5;
    middle.endTime = 1.5;
    middle.pitch = 200.0f;
    middle.originalPitch = 200.0f;
    // Storage order differs from the protocol's stable start-time order (early, middle, late).
    state.notes = {late, early, middle};
    state.noteTopologyInitialized = true;
    state.notesRevision = 1;
    content->initializeContent(std::move(state));
    return key;
}

void testRangeSelectionMapsProtocolPositionsToStorage()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto key = createClipWithOutOfOrderNotes(processor);
    if (!check(key.isValid(), "content fixture with out-of-order notes is created"))
        return;
    auto* content = processor.getStandaloneContentRepository()->findClip(key);
    if (!check(content != nullptr, "content fixture exists"))
        return;
    const auto before = content->snapshotContent();
    if (!check(before != nullptr && before->notes.size() == 3, "fixture snapshot has three notes"))
        return;

    ControlInstanceFacts facts;
    facts.instanceId = "0123456789abcdef0123456789abcdef";
    const auto contentId =
        controlFormatHandle(ControlHandleKind::Content, controlInstanceShort(facts.instanceId),
                            processor.getStandaloneContentRepository()->getContentEpoch(), key.objectId);
    const auto revision = controlContentVersions(contentId, *before).revision();

    JsonValue range = JsonValue::object();
    range.appendMember("startContentSec", JsonValue::number("0.2", 0.2));
    range.appendMember("endContentSec", JsonValue::number("1.2", 1.2));
    JsonValue select = JsonValue::object();
    select.appendMember("range", std::move(range));
    JsonValue op = JsonValue::object();
    op.appendMember("op", JsonValue::string("setTargetPitch"));
    op.appendMember("select", std::move(select));
    op.appendMember("targetMidi", JsonValue::number("60", 60.0));
    JsonValue ops = JsonValue::array();
    ops.append(std::move(op));
    JsonValue params = JsonValue::object();
    params.appendMember("contentId", JsonValue::string(contentId));
    params.appendMember("expectedRevision", JsonValue::string(revision));
    params.appendMember("ops", std::move(ops));

    ControlMethodTable table;
    registerControlMethods(table);
    const auto* method = table.find("content.editNotes");
    if (!check(method != nullptr, "content.editNotes is registered"))
        return;
    std::shared_ptr<const void> parsed;
    std::string why;
    if (!check(method->parse(params, parsed, why), why.c_str()))
        return;
    ControlOpContext context(processor, nullptr, facts);
    const auto result = method->run(context, parsed.get());
    if (!check(result.ok(), "range-selected editNotes succeeds")) {
        std::fprintf(stderr, "editNotes error: %s\n", result.error().fullMessage().c_str());
        return;
    }

    const auto after = content->snapshotContent();
    if (!check(after != nullptr && after->notes.size() == 3, "result snapshot has three notes"))
        return;
    const auto pitchAtStart = [&after](double startTime) {
        for (const auto& note : after->notes)
            if (note.startTime == startTime)
                return note.pitch;
        return -1.0f;
    };
    // The range [0.2, 1.2] overlaps the notes at 0.0 and 0.5, not the note at 2.0-4.0.
    check(pitchAtStart(2.0) == 300.0f, "range select leaves the note outside the range untouched");
    check(std::abs(pitchAtStart(0.0) - 261.6256f) < 0.01f,
          "range select retunes the note overlapping the range start");
    check(std::abs(pitchAtStart(0.5) - 261.6256f) < 0.01f,
          "range select retunes the note overlapping the range end");
}

void testSnapNotesDryRunRangeSelectsOnlyCoveredNote()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto key = createClipWithOutOfOrderNotes(processor);
    if (!check(key.isValid(), "snap fixture content is created"))
        return;
    auto* content = processor.getStandaloneContentRepository()->findClip(key);
    if (!check(content != nullptr, "snap fixture exists"))
        return;
    const auto before = content->snapshotContent();
    if (!check(before != nullptr && before->notes.size() == 3, "snap fixture has three notes"))
        return;

    ControlInstanceFacts facts;
    facts.instanceId = "0123456789abcdef0123456789abcdef";
    const auto contentId =
        controlFormatHandle(ControlHandleKind::Content, controlInstanceShort(facts.instanceId),
                            processor.getStandaloneContentRepository()->getContentEpoch(), key.objectId);
    const auto revision = controlContentVersions(contentId, *before).revision();

    const auto contentSecRange = [](double start, double end) {
        JsonValue range = JsonValue::object();
        range.appendMember("startContentSec", JsonValue::number(std::to_string(start), start));
        range.appendMember("endContentSec", JsonValue::number(std::to_string(end), end));
        return range;
    };
    // Both ranges overlap only the early note [0.0, 1.0]; the middle note starts at 0.5, the late at 2.0.
    JsonValue ranges = JsonValue::array();
    ranges.append(contentSecRange(0.1, 0.3));
    ranges.append(contentSecRange(0.2, 0.4));
    JsonValue keyJson = JsonValue::object();
    keyJson.appendMember("root", JsonValue::integer(0));
    keyJson.appendMember("scale", JsonValue::string("major"));
    JsonValue params = JsonValue::object();
    params.appendMember("contentId", JsonValue::string(contentId));
    params.appendMember("mode", JsonValue::string("snapNotes"));
    params.appendMember("expectedRevision", JsonValue::string(revision));
    params.appendMember("ranges", std::move(ranges));
    params.appendMember("key", std::move(keyJson));
    params.appendMember("dryRun", JsonValue::boolean(true));

    ControlMethodTable table;
    registerControlMethods(table);
    const auto* method = table.find("content.autoTune");
    if (!check(method != nullptr, "content.autoTune is registered"))
        return;
    std::shared_ptr<const void> parsed;
    std::string why;
    if (!check(method->parse(params, parsed, why), why.c_str()))
        return;
    ControlOpContext context(processor, nullptr, facts);
    const auto result = method->run(context, parsed.get());
    if (!check(result.ok(), "snapNotes dry-run succeeds")) {
        std::fprintf(stderr, "autoTune snapNotes error: %s\n", result.error().fullMessage().c_str());
        return;
    }

    const auto& envelope = result.value();
    const JsonValue* dryRun = envelope.find("dryRun");
    const JsonValue* changes = envelope.find("changes");
    check(dryRun != nullptr && dryRun->isBoolean() && dryRun->asBoolean(), "snapNotes response is a dry run");
    if (!check(changes != nullptr && changes->isArray() && changes->size() == 1,
               "snapNotes dry-run changes only the note covered by the ranges"))
        return;

    const auto& change = changes->at(0);
    const JsonValue* entity = change.find("entity");
    const JsonValue* ref = change.find("ref");
    const JsonValue* noteRef = ref != nullptr ? ref->find("note") : nullptr;
    const JsonValue* noteIndex = noteRef != nullptr ? noteRef->find("index") : nullptr;
    check(entity != nullptr && entity->text() == "note", "snapNotes change names a note");
    check(noteIndex != nullptr && noteIndex->asDouble() == 0.0,
          "snapNotes change names the covered note at protocol position 0 (storage index 1)");

    const float tuningHz = TuningConfig::currentTuningHz();
    const double baseMidi = PitchUtils::freqToMidi(100.0f, tuningHz);
    const ScaleSnapConfig scaleSnap{0, ScaleMode::Major};
    const double snappedMidi = scaleSnap.quantizeMidiToActiveScale(static_cast<float>(baseMidi));
    const JsonValue* fields = change.find("fields");
    const JsonValue* offsetCents = fields != nullptr ? fields->find("offsetCents") : nullptr;
    const JsonValue* targetMidi = fields != nullptr ? fields->find("targetMidi") : nullptr;
    if (check(offsetCents != nullptr && targetMidi != nullptr,
              "snapNotes change lists offsetCents and targetMidi")) {
        const JsonValue* offsetBefore = offsetCents->find("before");
        const JsonValue* offsetAfter = offsetCents->find("after");
        const JsonValue* midiAfter = targetMidi->find("after");
        check(offsetBefore != nullptr && offsetBefore->isNumber()
                  && TestSupport::nearlyEqual(offsetBefore->asDouble(), 0.0, 1.0e-4),
              "covered note starts with zero pitch offset");
        check(offsetAfter != nullptr && offsetAfter->isNumber()
                  && TestSupport::nearlyEqual(offsetAfter->asDouble(), (snappedMidi - baseMidi) * 100.0, 1.0e-3),
              "covered note gets the scale-snapped pitch offset");
        check(midiAfter != nullptr && midiAfter->isNumber()
                  && TestSupport::nearlyEqual(midiAfter->asDouble(), snappedMidi, 1.0e-3),
              "covered note targetMidi lands on the scale");
    }

    // The dry run changed nothing: content.getNotes still reports the original notes, and the uncovered notes
    // keep their original target pitches.
    JsonValue notesParams = JsonValue::object();
    notesParams.appendMember("contentId", JsonValue::string(contentId));
    const auto* getNotes = table.find("content.getNotes");
    if (!check(getNotes != nullptr, "content.getNotes is registered"))
        return;
    std::shared_ptr<const void> parsedNotes;
    if (!check(getNotes->parse(notesParams, parsedNotes, why), why.c_str()))
        return;
    const auto notesResult = getNotes->run(context, parsedNotes.get());
    if (!check(notesResult.ok(), "content.getNotes after the dry run succeeds")) {
        std::fprintf(stderr, "getNotes after dryRun error: %s\n", notesResult.error().fullMessage().c_str());
        return;
    }
    const JsonValue* notes = notesResult.value().find("notes");
    if (!check(notes != nullptr && notes->size() == 3, "dry run leaves all three notes"))
        return;
    const JsonValue* earlyTarget = notes->at(0).find("targetMidi");
    const JsonValue* middleTarget = notes->at(1).find("targetMidi");
    const JsonValue* lateTarget = notes->at(2).find("targetMidi");
    check(earlyTarget != nullptr && earlyTarget->isNumber()
              && TestSupport::nearlyEqual(earlyTarget->asDouble(), baseMidi, 1.0e-3),
          "dry run leaves the covered note unchanged in content.getNotes");
    check(middleTarget != nullptr && middleTarget->isNumber()
              && TestSupport::nearlyEqual(middleTarget->asDouble(), PitchUtils::freqToMidi(200.0f, tuningHz), 1.0e-3),
          "uncovered middle note keeps its original targetMidi");
    check(lateTarget != nullptr && lateTarget->isNumber()
              && TestSupport::nearlyEqual(lateTarget->asDouble(), PitchUtils::freqToMidi(300.0f, tuningHz), 1.0e-3),
          "uncovered late note keeps its original targetMidi");
}

// ---- CT2 legacy reference implementations (old protocol semantics as written before 3b186e6d) ------

bool legacySameNote(const Note& a, const Note& b)
{
    return a.startTime == b.startTime && a.endTime == b.endTime && a.pitch == b.pitch
           && a.originalPitch == b.originalPitch && a.pitchOffset == b.pitchOffset && a.retuneSpeed == b.retuneSpeed
           && a.vibratoDepth == b.vibratoDepth && a.vibratoRate == b.vibratoRate
           && a.pitchDriftScale == b.pitchDriftScale && a.isVoiced == b.isVoiced;
}

void legacyDiffNotes(const std::vector<Note>& before, const std::vector<Note>& after,
                     const PitchCurveSnapshot& curve, const std::vector<F0FrameRange>& committed,
                     std::vector<std::size_t>& removed, std::vector<std::size_t>& created)
{
    // 与提交 owner 同一判定：音符与提交区间按秒严格相交才算被替换，不做帧投影。
    const F0Timeline timeline = F0Timeline::forCurve(curve);
    std::vector<NoteRangeSeconds> committedSeconds;
    committedSeconds.reserve(committed.size());
    for (const auto& range : committed)
        committedSeconds.push_back({timeline.timeAtFrame(range.startFrame),
                                    timeline.timeAtFrame(range.endFrameExclusive)});

    std::vector<const Note*> kept;
    for (std::size_t i = 0; i < before.size(); ++i) {
        const auto& note = before[i];
        const bool overlaps = std::any_of(committedSeconds.begin(), committedSeconds.end(),
                                          [&note](const NoteRangeSeconds& range) {
            return note.endTime > range.startSeconds && note.startTime < range.endSeconds;
        });
        if (overlaps)
            removed.push_back(i);
        else
            kept.push_back(&note);
    }
    for (std::size_t j = 0; j < after.size(); ++j) {
        const auto match = std::find_if(kept.begin(), kept.end(),
                                        [&](const Note* note) { return note != nullptr && legacySameNote(*note, after[j]); });
        if (match != kept.end())
            *match = nullptr;
        else
            created.push_back(j);
    }
}

std::vector<std::size_t> legacyControlNoteIndexOrder(const std::vector<Note>& notes)
{
    std::vector<std::size_t> order(notes.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(),
                     [&notes](std::size_t a, std::size_t b) { return notes[a].startTime < notes[b].startTime; });
    return order;
}

void legacyAddField(JsonValue& fields, const char* name, JsonValue before, JsonValue after, const char* unit)
{
    if (toJsonString(before) == toJsonString(after))
        return;
    fields.appendMember(name, controlFieldJson(std::move(before), std::move(after), unit));
}

std::pair<std::size_t, std::size_t> legacyListNotes(ControlWriteEnvelope& envelope, const std::string& contentId,
                                                    const std::vector<Note>& before, const std::string& revisionBefore,
                                                    const std::vector<Note>& after, const std::string& revisionAfter,
                                                    const std::vector<std::size_t>& removedStored,
                                                    const std::vector<std::size_t>& createdStored)
{
    const auto beforeIndex = legacyControlNoteIndexOrder(before);
    const auto afterIndex = legacyControlNoteIndexOrder(after);
    auto removed = removedStored;
    auto created = createdStored;
    std::sort(removed.begin(), removed.end(),
              [&beforeIndex](std::size_t a, std::size_t b) { return beforeIndex[a] < beforeIndex[b]; });
    std::sort(created.begin(), created.end(),
              [&afterIndex](std::size_t a, std::size_t b) { return afterIndex[a] < afterIndex[b]; });
    for (std::size_t i = 0; i < removed.size() && i < std::size_t{200}; ++i)
        envelope.addRemoved("note", controlNoteRefJson(contentId, beforeIndex[removed[i]], revisionBefore),
                            controlNoteLabelJson(beforeIndex[removed[i]], before[removed[i]]));
    for (std::size_t i = 0; i < created.size() && i < std::size_t{200}; ++i)
        envelope.addCreated("note", controlNoteRefJson(contentId, afterIndex[created[i]], revisionAfter),
                            controlNoteLabelJson(afterIndex[created[i]], after[created[i]]));
    return {removed.size() > std::size_t{200} ? removed.size() - std::size_t{200} : 0,
            created.size() > std::size_t{200} ? created.size() - std::size_t{200} : 0};
}

std::size_t legacyControlListNoteChanges(ControlWriteEnvelope& envelope, const std::string& contentId,
                                         const std::vector<Note>& before, const std::vector<Note>& after,
                                         const std::string& revision, std::size_t maxListed)
{
    jassert(before.size() == after.size());
    const auto count = std::min(before.size(), after.size());
    // Note indexes count in start-time order, as content.getNotes counts them, each list in its own: the commit
    // stores the notes sorted, also when they were stored in another order before.
    const auto beforeOrder = legacyControlNoteIndexOrder(before);
    const auto afterOrder = legacyControlNoteIndexOrder(after);
    const float tuningHz = TuningConfig::currentTuningHz();
    std::size_t listed = 0;
    std::size_t omitted = 0;
    for (std::size_t index = 0; index < count; ++index) {
        const auto& was = before[beforeOrder[index]];
        const auto& now = after[afterOrder[index]];
        auto fields = JsonValue::object();
        legacyAddField(fields, "startContentSec", controlJsonSeconds(std::max(0.0, was.startTime)),
                       controlJsonSeconds(std::max(0.0, now.startTime)), "sec");
        legacyAddField(fields, "endContentSec", controlJsonSeconds(std::max(0.0, was.endTime)),
                       controlJsonSeconds(std::max(0.0, now.endTime)), "sec");
        legacyAddField(fields, "targetMidi", controlNoteTargetMidiJson(was, tuningHz),
                       controlNoteTargetMidiJson(now, tuningHz), "midi");
        legacyAddField(fields, "offsetCents", controlNoteOffsetCentsJson(was), controlNoteOffsetCentsJson(now),
                       "cents");
        legacyAddField(fields, "retuneSpeed", controlJsonNumber(was.retuneSpeed, 4),
                       controlJsonNumber(now.retuneSpeed, 4), nullptr);
        legacyAddField(fields, "vibratoDepth", controlJsonNumber(was.vibratoDepth, 4),
                       controlJsonNumber(now.vibratoDepth, 4), nullptr);
        legacyAddField(fields, "vibratoRateHz", controlJsonNumber(was.vibratoRate, 4),
                       controlJsonNumber(now.vibratoRate, 4), "hz");
        legacyAddField(fields, "pitchDriftScale", controlJsonNumber(was.pitchDriftScale, 4),
                       controlJsonNumber(now.pitchDriftScale, 4), nullptr);
        if (fields.size() == 0)
            continue;
        if (listed >= maxListed) {
            ++omitted;
            continue;
        }
        ++listed;
        envelope.addChange("note", controlNoteRefJson(contentId, index, revision), controlNoteLabelJson(index, now),
                           std::move(fields));
    }
    return omitted;
}

std::vector<F0FrameRange> legacyFrameRanges(const PitchCurveSnapshot& curve,
                                            const std::vector<std::pair<double, double>>& ranges)
{
    std::vector<F0FrameRange> out;
    if (ranges.empty()) {
        if (curve.size() > 0)
            out.push_back({0, static_cast<int>(curve.size())});
    } else {
        for (const auto& [start, end] : ranges)
            if (const auto range = f0FrameRangeForSeconds(curve, start, end))
                out.push_back(*range);
    }
    return mergeFrameRanges(std::move(out));
}

// ---- CT2 oracle fixtures and comparisons -------------------------------------------------------------

ControlInstanceFacts tuneTestFacts()
{
    ControlInstanceFacts facts;
    facts.instanceId = "0123456789abcdef0123456789abcdef";
    return facts;
}

std::string contentHandleOf(OpenTuneAudioProcessor& processor, const ControlInstanceFacts& facts, const ContentKey& key)
{
    return controlFormatHandle(ControlHandleKind::Content, controlInstanceShort(facts.instanceId),
                               processor.getStandaloneContentRepository()->getContentEpoch(), key.objectId);
}

struct TuneCallOutcome
{
    bool ok = false;
    std::string error;
    JsonValue result;
};

TuneCallOutcome callTuneControl(OpenTuneAudioProcessor& processor, const ControlInstanceFacts& facts,
                                const std::string& methodName, const JsonValue& params)
{
    TuneCallOutcome outcome;
    ControlMethodTable table;
    registerControlMethods(table);
    const auto* method = table.find(methodName);
    if (method == nullptr) {
        outcome.error = "method not registered: " + methodName;
        return outcome;
    }
    std::shared_ptr<const void> parsed;
    if (!method->parse(params, parsed, outcome.error))
        return outcome;
    ControlOpContext context(processor, nullptr, facts);
    auto result = method->run(context, parsed.get());
    if (!result.ok()) {
        outcome.error = result.error().fullMessage();
        return outcome;
    }
    outcome.ok = true;
    outcome.result = result.value();
    return outcome;
}

DetectedKey majorKey()
{
    DetectedKey key;
    key.root = static_cast<Key>(0);
    key.scale = Scale::Major;
    key.confidence = 1.0f;
    key.origin = Origin::Manual;
    return key;
}

JsonValue keyInputJsonForTest(int root, const char* scale)
{
    JsonValue key = JsonValue::object();
    key.appendMember("root", JsonValue::integer(root));
    key.appendMember("scale", JsonValue::string(scale));
    return key;
}

Note makeTuneNote(double startTime, double endTime, float pitch = 220.0f)
{
    Note note;
    note.startTime = startTime;
    note.endTime = endTime;
    note.pitch = pitch;
    note.originalPitch = pitch;
    return note;
}

ContentKey createTuneClip(OpenTuneAudioProcessor& processor, const std::vector<Note>& notes)
{
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return {};
    const auto key = repository->createClip();
    auto* content = repository->findClip(key);
    if (content == nullptr)
        return {};
    constexpr int hopSize = 10;
    constexpr int frameCount = 100;
    ContentState state;
    state.sampleRate = 1000.0;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, frameCount * hopSize);
    audio->clear();
    state.audioBuffer = std::move(audio);
    auto curve = std::make_shared<PitchCurve>();
    curve->setSampleRate(state.sampleRate);
    curve->setHopSize(hopSize);
    curve->setOriginalF0(std::vector<float>(frameCount, 220.0f));
    state.analysis.originalF0State = OriginalF0State::Ready;
    state.analysis.pitchCurve = std::move(curve);
    state.notes = notes;
    state.noteTopologyInitialized = true;
    state.notesRevision = 1;
    content->initializeContent(std::move(state));
    return key;
}

JsonValue contentRefForTest(const std::string& contentId)
{
    auto ref = JsonValue::object();
    ref.appendMember("contentId", JsonValue::string(contentId));
    return ref;
}

bool compareEnvelopeLists(const char* label, const JsonValue& actual, const JsonValue& legacy)
{
    bool all = true;
    for (const char* name : {"changes", "removed", "created", "warnings"}) {
        const JsonValue* a = actual.find(name);
        const JsonValue* e = legacy.find(name);
        const bool same = a != nullptr && e != nullptr && toJsonString(*a) == toJsonString(*e);
        if (!same)
            std::fprintf(stderr, "FAIL: %s: %s differs\n  actual: %s\n  legacy: %s\n", label, name,
                         a != nullptr ? toJsonString(*a).c_str() : "(missing)",
                         e != nullptr ? toJsonString(*e).c_str() : "(missing)");
        if (!check(same, "write result list matches the legacy reference"))
            all = false;
    }
    return all;
}

bool checkJsonNumber(const char* label, const JsonValue* value, double expected)
{
    const bool ok = value != nullptr && value->isNumber() && value->asDouble() == expected;
    if (!ok)
        std::fprintf(stderr, "FAIL: %s: expected %.0f, got %s\n", label, expected,
                     value != nullptr && value->isNumber() ? std::to_string(value->asDouble()).c_str() : "(missing)");
    return check(ok, "count matches the legacy reference");
}

JsonValue legacyRegenerateResult(ControlOpContext& context, const std::string& contentId,
                                 const EditableContentSnapshot& before, const std::vector<Note>& afterNotes,
                                 const std::vector<F0FrameRange>& committed, const std::string& revisionBefore,
                                 const std::string& revisionAfter, std::pair<std::size_t, std::size_t>& omitted)
{
    ControlWriteEnvelope envelope(context);
    const auto& beforeNotes = before.notes;
    const auto& curve = *before.pitchCurve;
    std::vector<std::size_t> removed;
    std::vector<std::size_t> created;
    legacyDiffNotes(beforeNotes, afterNotes, curve, committed, removed, created);
    auto dropped = JsonValue::array();
    const auto beforeOrder = legacyControlNoteIndexOrder(beforeNotes);
    std::vector<std::size_t> beforeIndex(beforeNotes.size());
    for (std::size_t position = 0; position < beforeOrder.size(); ++position)
        beforeIndex[beforeOrder[position]] = position;
    std::sort(removed.begin(), removed.end(),
              [&beforeIndex](std::size_t a, std::size_t b) { return beforeIndex[a] < beforeIndex[b]; });
    for (const auto stored : removed) {
        const auto index = beforeIndex[stored];
        const auto& note = beforeNotes[stored];
        const auto noteRange = f0FrameRangeForSeconds(curve, note.startTime, note.endTime);
        const bool inside = noteRange && std::any_of(committed.begin(), committed.end(), [&noteRange](const auto& range) {
            return noteRange->startFrame >= range.startFrame
                   && noteRange->endFrameExclusive <= range.endFrameExclusive;
        });
        if (inside || dropped.size() >= std::size_t{200})
            continue;
        auto entry = JsonValue::object();
        auto noteRef = JsonValue::object();
        noteRef.appendMember("index", JsonValue::integer(static_cast<std::int64_t>(index)));
        noteRef.appendMember("atRevision", JsonValue::string(revisionBefore));
        entry.appendMember("note", std::move(noteRef));
        entry.appendMember("startContentSec", controlJsonSeconds(note.startTime));
        entry.appendMember("endContentSec", controlJsonSeconds(note.endTime));
        dropped.append(std::move(entry));
    }
    omitted = legacyListNotes(envelope, contentId, beforeNotes, revisionBefore, afterNotes, revisionAfter, removed,
                              created);
    if (dropped.size() != 0) {
        auto data = JsonValue::object();
        data.appendMember("notes", std::move(dropped));
        envelope.addWarning("DROPPED_BOUNDARY_NOTES", contentRefForTest(contentId), std::move(data));
    }
    return envelope.predicted(context);
}

bool compareRegenerateScenario(const char* label, const std::vector<Note>& notes,
                               const std::vector<std::pair<double, double>>& requests, bool dryRun)
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto key = createTuneClip(processor, notes);
    if (!check(key.isValid(), "regenerate fixture content is created"))
        return false;
    auto* content = processor.getStandaloneContentRepository()->findClip(key);
    if (!check(content != nullptr, "regenerate fixture exists"))
        return false;
    const auto facts = tuneTestFacts();
    const auto contentId = contentHandleOf(processor, facts, key);
    const auto before = content->snapshotContent();
    if (!check(before != nullptr && before->pitchCurve != nullptr, "regenerate fixture has a snapshot"))
        return false;
    const auto revisionBefore = controlContentVersions(contentId, *before).revision();
    const auto keyUsed = majorKey();
    const NoteGeneratorParams generator;
    const auto scaleSnap = makeScaleSnapConfig(keyUsed);
    const auto legacyRanges = legacyFrameRanges(*before->pitchCurve, requests);
    const auto plan = ContentEditCommands::planAutoTuneRanges(*before, legacyRanges, generator, scaleSnap);

    JsonValue params = JsonValue::object();
    params.appendMember("contentId", JsonValue::string(contentId));
    params.appendMember("mode", JsonValue::string("regenerate"));
    params.appendMember("expectedRevision", JsonValue::string(revisionBefore));
    if (!requests.empty()) {
        JsonValue ranges = JsonValue::array();
        for (const auto& [start, end] : requests) {
            JsonValue range = JsonValue::object();
            range.appendMember("startContentSec", JsonValue::number(std::to_string(start), start));
            range.appendMember("endContentSec", JsonValue::number(std::to_string(end), end));
            ranges.append(std::move(range));
        }
        params.appendMember("ranges", std::move(ranges));
    }
    params.appendMember("key", keyInputJsonForTest(0, "major"));
    if (dryRun)
        params.appendMember("dryRun", JsonValue::boolean(true));

    const auto outcome = callTuneControl(processor, facts, "content.autoTune", params);
    if (!check(outcome.ok, "content.autoTune regenerate succeeds")) {
        std::fprintf(stderr, "autoTune regenerate error: %s\n", outcome.error.c_str());
        return false;
    }
    std::shared_ptr<const EditableContentSnapshot> afterSnapshot;
    if (!dryRun)
        afterSnapshot = content->snapshotContent();
    if (!dryRun && !check(afterSnapshot != nullptr, "regenerate commit leaves a snapshot"))
        return false;
    const std::vector<Note>& afterNotes =
        dryRun ? (plan ? plan->notes : before->notes) : afterSnapshot->notes;
    const auto revisionAfter = dryRun ? revisionBefore : controlContentVersions(contentId, *afterSnapshot).revision();
    const std::vector<F0FrameRange> committed = plan ? plan->writes : std::vector<F0FrameRange>{};

    ControlOpContext context(processor, nullptr, facts);
    std::pair<std::size_t, std::size_t> omitted{0, 0};
    const auto legacyResult =
        legacyRegenerateResult(context, contentId, *before, afterNotes, committed, revisionBefore, revisionAfter,
                               omitted);
    bool ok = compareEnvelopeLists(label, outcome.result, legacyResult);
    const JsonValue* omittedCount = outcome.result.find("omittedCount");
    ok = checkJsonNumber("omittedCount.removed", omittedCount != nullptr ? omittedCount->find("removed") : nullptr,
                         static_cast<double>(omitted.first))
         && ok;
    ok = checkJsonNumber("omittedCount.created", omittedCount != nullptr ? omittedCount->find("created") : nullptr,
                         static_cast<double>(omitted.second))
         && ok;
    return ok;
}

void testRegenerateLegacyDiffNotesScenarios()
{
    // Partial overlap (dropped), fully inside and a frame-empty short note that the commit keeps but the old
    // diff notes list as removed + created because it overlaps W by seconds.
    const std::vector<Note> notes{
        makeTuneNote(0.05, 0.2, 300.0f),
        makeTuneNote(0.15, 0.25, 400.0f),
        makeTuneNote(0.201, 0.204, 330.0f),
        makeTuneNote(0.6, 0.8, 500.0f),
    };
    check(compareRegenerateScenario("regenerate partial/inside/short commit", notes, {{0.1, 0.5}}, false),
          "regenerate commit matches legacy diffNotes/listNotes");
    check(compareRegenerateScenario("regenerate partial/inside/short dry-run", notes, {{0.1, 0.5}}, true),
          "regenerate dry-run matches legacy diffNotes/listNotes");

    // Generated note equals the note it replaces: still removed and created.
    const std::vector<Note> equalNote{makeTuneNote(0.1, 0.5, 220.0f)};
    check(compareRegenerateScenario("regenerate equal generated note commit", equalNote, {{0.1, 0.5}}, false),
          "identical regenerated note is listed as removed and created");
    check(compareRegenerateScenario("regenerate equal generated note dry-run", equalNote, {{0.1, 0.5}}, true),
          "identical regenerated dry-run note is listed as removed and created");

    // Generated note differs from the old note.
    const std::vector<Note> differentNote{makeTuneNote(0.1, 0.5, 500.0f)};
    check(compareRegenerateScenario("regenerate different generated note", differentNote, {{0.1, 0.5}}, false),
          "different regenerated note is listed as removed and created");

    // Empty request segment: no generated notes, no commit, empty lists.
    const std::vector<Note> emptySegmentNotes{makeTuneNote(0.3, 0.6, 330.0f)};
    check(compareRegenerateScenario("regenerate empty request range", emptySegmentNotes, {{0.4, 0.4}}, false),
          "empty request segment matches legacy empty result");
    check(compareRegenerateScenario("regenerate out-of-timeline request range", emptySegmentNotes, {{1.0, 2.0}}, true),
          "out-of-timeline request segment matches legacy empty result");

    // Adjacent and overlapping request ranges are merged before planning, as the legacy frameRanges did.
    check(compareRegenerateScenario("regenerate adjacent request merge", emptySegmentNotes, {{0.1, 0.3}, {0.3, 0.5}},
                                    false),
          "adjacent request ranges merge into one legacy write range");
    check(compareRegenerateScenario("regenerate overlapping request merge", emptySegmentNotes,
                                    {{0.1, 0.4}, {0.2, 0.5}}, false),
          "overlapping request ranges merge into one legacy write range");
    check(compareRegenerateScenario("regenerate adjacent request merge dry-run", emptySegmentNotes,
                                    {{0.1, 0.3}, {0.3, 0.5}}, true),
          "adjacent request ranges merge in dry-run too");
}

bool compareEditNotesLegacy(const char* label, const std::vector<Note>& notes, bool dryRun)
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto key = createTuneClip(processor, notes);
    if (!check(key.isValid(), "editNotes fixture content is created"))
        return false;
    auto* content = processor.getStandaloneContentRepository()->findClip(key);
    if (!check(content != nullptr, "editNotes fixture exists"))
        return false;
    const auto facts = tuneTestFacts();
    const auto contentId = contentHandleOf(processor, facts, key);
    const auto before = content->snapshotContent();
    if (!check(before != nullptr && before->pitchCurve != nullptr, "editNotes fixture has a snapshot"))
        return false;
    const auto revisionBefore = controlContentVersions(contentId, *before).revision();

    JsonValue select = JsonValue::object();
    select.appendMember("all", JsonValue::boolean(true));
    JsonValue op = JsonValue::object();
    op.appendMember("op", JsonValue::string("setTargetPitch"));
    op.appendMember("select", std::move(select));
    op.appendMember("targetMidi", JsonValue::number("60", 60.0));
    JsonValue ops = JsonValue::array();
    ops.append(std::move(op));
    JsonValue params = JsonValue::object();
    params.appendMember("contentId", JsonValue::string(contentId));
    params.appendMember("expectedRevision", JsonValue::string(revisionBefore));
    params.appendMember("ops", std::move(ops));
    if (dryRun)
        params.appendMember("dryRun", JsonValue::boolean(true));

    const auto outcome = callTuneControl(processor, facts, "content.editNotes", params);
    if (!check(outcome.ok, "content.editNotes succeeds")) {
        std::fprintf(stderr, "editNotes error: %s\n", outcome.error.c_str());
        return false;
    }

    std::vector<Note> afterNotes;
    std::string revisionAfter = revisionBefore;
    if (dryRun) {
        ContentNoteValueEditRequest request;
        for (std::size_t position = 0; position < before->notes.size(); ++position) {
            ContentNoteValueEdit edit;
            edit.kind = ContentNoteValueEdit::Kind::TargetPitch;
            edit.position = position;
            edit.targetMidi = 60.0;
            request.edits.push_back(std::move(edit));
        }
        afterNotes = processor.getContentCommands()->planNoteValueEdit(before->notes, request).notes;
    } else {
        const auto after = content->snapshotContent();
        if (!check(after != nullptr, "editNotes commit leaves a snapshot"))
            return false;
        afterNotes = after->notes;
        revisionAfter = controlContentVersions(contentId, *after).revision();
    }

    ControlOpContext context(processor, nullptr, facts);
    ControlWriteEnvelope legacyEnvelope(context);
    const auto legacyOmitted = legacyControlListNoteChanges(legacyEnvelope, contentId, before->notes, afterNotes,
                                                             revisionAfter, 200);
    const auto legacyResult = legacyEnvelope.predicted(context);
    const bool ok = compareEnvelopeLists(label, outcome.result, legacyResult);
    const JsonValue* omitted = outcome.result.find("omittedChangeCount");
    return ok
           && checkJsonNumber("omittedChangeCount", omitted, static_cast<double>(legacyOmitted));
}

void testEditNotesLegacyPairingScenarios()
{
    // Storage order differs from protocol order; two notes share startTime 0.3 (longMid stored before shortMid).
    // The commit sorts after notes by (start, end), so the legacy same-position pairing crosses the two notes.
    const std::vector<Note> notes{
        makeTuneNote(0.8, 0.95, 400.0f),
        makeTuneNote(0.3, 0.6, 200.0f),
        makeTuneNote(0.0, 0.5, 100.0f),
        makeTuneNote(0.3, 0.4, 300.0f),
    };
    check(compareEditNotesLegacy("editNotes out-of-order same-start dry-run", notes, true),
          "editNotes dry-run pairs like legacyControlListNoteChanges");
    check(compareEditNotesLegacy("editNotes out-of-order same-start commit", notes, false),
          "editNotes commit pairs like legacyControlListNoteChanges");
}

bool compareSnapNotesLegacy(const char* label, const std::vector<Note>& notes, bool dryRun)
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto key = createTuneClip(processor, notes);
    if (!check(key.isValid(), "snapNotes fixture content is created"))
        return false;
    auto* content = processor.getStandaloneContentRepository()->findClip(key);
    if (!check(content != nullptr, "snapNotes fixture exists"))
        return false;
    const auto facts = tuneTestFacts();
    const auto contentId = contentHandleOf(processor, facts, key);
    const auto before = content->snapshotContent();
    if (!check(before != nullptr && before->pitchCurve != nullptr, "snapNotes fixture has a snapshot"))
        return false;
    const auto revisionBefore = controlContentVersions(contentId, *before).revision();

    JsonValue params = JsonValue::object();
    params.appendMember("contentId", JsonValue::string(contentId));
    params.appendMember("mode", JsonValue::string("snapNotes"));
    params.appendMember("expectedRevision", JsonValue::string(revisionBefore));
    params.appendMember("key", keyInputJsonForTest(0, "major"));
    if (dryRun)
        params.appendMember("dryRun", JsonValue::boolean(true));

    const auto outcome = callTuneControl(processor, facts, "content.autoTune", params);
    if (!check(outcome.ok, "content.autoTune snapNotes succeeds")) {
        std::fprintf(stderr, "autoTune snapNotes error: %s\n", outcome.error.c_str());
        return false;
    }

    std::vector<Note> afterNotes;
    std::string revisionAfter = revisionBefore;
    if (dryRun) {
        const auto scaleSnap = makeScaleSnapConfig(majorKey()).value_or(ScaleSnapConfig{});
        const NoteGeneratorParams generator;
        const auto plan = processor.getContentCommands()->planAutoSnap(*before, std::nullopt, scaleSnap, generator);
        afterNotes = plan.notes;
    } else {
        const auto after = content->snapshotContent();
        if (!check(after != nullptr, "snapNotes commit leaves a snapshot"))
            return false;
        afterNotes = after->notes;
        revisionAfter = controlContentVersions(contentId, *after).revision();
    }

    ControlOpContext context(processor, nullptr, facts);
    ControlWriteEnvelope legacyEnvelope(context);
    const auto legacyOmitted = legacyControlListNoteChanges(legacyEnvelope, contentId, before->notes, afterNotes,
                                                             revisionAfter, 200);
    const auto legacyResult = legacyEnvelope.predicted(context);
    bool ok = compareEnvelopeLists(label, outcome.result, legacyResult);
    const JsonValue* omittedCount = outcome.result.find("omittedCount");
    ok = checkJsonNumber("snap omittedCount.changes", omittedCount != nullptr ? omittedCount->find("changes") : nullptr,
                         static_cast<double>(legacyOmitted))
         && ok;
    return ok;
}

void testSnapNotesLegacyPairingScenarios()
{
    const std::vector<Note> notes{
        makeTuneNote(0.8, 0.95, 260.0f),
        makeTuneNote(0.3, 0.6, 230.0f),
        makeTuneNote(0.0, 0.5, 250.0f),
        makeTuneNote(0.3, 0.4, 240.0f),
    };
    check(compareSnapNotesLegacy("snapNotes out-of-order same-start dry-run", notes, true),
          "snapNotes dry-run pairs like legacyControlListNoteChanges");
    check(compareSnapNotesLegacy("snapNotes out-of-order same-start commit", notes, false),
          "snapNotes commit pairs like legacyControlListNoteChanges");
}

void testControlListNoteChangesLegacyCountsAndCap()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto facts = tuneTestFacts();
    ControlOpContext context(processor, nullptr, facts);

    // Different note counts: the legacy function compares the common positions (min count).
    std::vector<Note> beforeDifferent;
    for (int i = 0; i < 4; ++i)
        beforeDifferent.push_back(makeTuneNote(0.1 * i, 0.1 * i + 0.05, 200.0f + static_cast<float>(i) * 20.0f));
    std::vector<Note> afterDifferent{
        makeTuneNote(0.1, 0.15, 260.0f),
        makeTuneNote(0.2, 0.25, 280.0f),
    };
    const auto beforeDifferentIndex = NoteIndex::build(beforeDifferent);
    const auto afterDifferentIndex = NoteIndex::build(afterDifferent);
    ControlWriteEnvelope productionDifferent(context);
    ControlWriteEnvelope legacyDifferent(context);
    const auto productionOmittedDifferent =
        controlListNoteChanges(productionDifferent, "content-diff", beforeDifferent, beforeDifferentIndex,
                               afterDifferent, afterDifferentIndex, "rev-diff", 200);
    const auto legacyOmittedDifferent =
        legacyControlListNoteChanges(legacyDifferent, "content-diff", beforeDifferent, afterDifferent, "rev-diff", 200);
    check(compareEnvelopeLists("controlListNoteChanges different counts",
                               productionDifferent.predicted(context), legacyDifferent.predicted(context)),
          "different note counts use the legacy min pairing");
    check(productionOmittedDifferent == legacyOmittedDifferent,
          "different note counts omit the same entries as the legacy reference");

    // 205 changed notes: both cap at 200 and count the last 5 as omitted.
    std::vector<Note> beforeCap;
    std::vector<Note> afterCap;
    for (int i = 0; i < 205; ++i) {
        beforeCap.push_back(makeTuneNote(0.001 * i, 0.001 * i + 0.0005, 100.0f));
        afterCap.push_back(makeTuneNote(0.001 * i, 0.001 * i + 0.0005, 200.0f));
    }
    const auto beforeCapIndex = NoteIndex::build(beforeCap);
    const auto afterCapIndex = NoteIndex::build(afterCap);
    ControlWriteEnvelope productionCap(context);
    ControlWriteEnvelope legacyCap(context);
    const auto productionOmittedCap =
        controlListNoteChanges(productionCap, "content-cap", beforeCap, beforeCapIndex, afterCap, afterCapIndex,
                               "rev-cap", 200);
    const auto legacyOmittedCap =
        legacyControlListNoteChanges(legacyCap, "content-cap", beforeCap, afterCap, "rev-cap", 200);
    const auto productionCapResult = productionCap.predicted(context);
    const auto legacyCapResult = legacyCap.predicted(context);
    check(compareEnvelopeLists("controlListNoteChanges 200 cap", productionCapResult, legacyCapResult),
          "200-entry cap and field order match the legacy reference");
    check(productionOmittedCap == 5 && legacyOmittedCap == 5,
          "both implementations omit five entries past the 200 cap");
    const JsonValue* changes = productionCapResult.find("changes");
    check(changes != nullptr && changes->size() == 200, "the capped result lists exactly 200 note changes");
}

} // namespace

int main()
{
    testRangeSelectionMapsProtocolPositionsToStorage();
    testSnapNotesDryRunRangeSelectsOnlyCoveredNote();
    testRegenerateLegacyDiffNotesScenarios();
    testEditNotesLegacyPairingScenarios();
    testSnapNotesLegacyPairingScenarios();
    testControlListNoteChangesLegacyCountsAndCap();
    if (failures == 0)
        std::printf("ContentEditOps tests passed.\n");
    return failures == 0 ? 0 : 1;
}
