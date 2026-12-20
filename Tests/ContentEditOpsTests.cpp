#include "Control/ContentHandles.h"
#include "Control/ControlJson.h"
#include "Control/Ops/OpsRegistry.h"
#include "Control/Ops/OpsSupport.h"
#include "Content/ContentState.h"
#include "Content/StandaloneClipContent.h"
#include "PluginProcessor.h"
#include "ProcessorFixture.h"
#include "TestAssert.h"
#include "Utils/Note.h"
#include "Utils/PitchCurve.h"
#include "Utils/PitchUtils.h"
#include "Utils/ScaleSnap.h"
#include "Utils/TuningConfig.h"

#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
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

} // namespace

int main()
{
    testRangeSelectionMapsProtocolPositionsToStorage();
    testSnapNotesDryRunRangeSelectsOnlyCoveredNote();
    if (failures == 0)
        std::printf("ContentEditOps tests passed.\n");
    return failures == 0 ? 0 : 1;
}
