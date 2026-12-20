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
#include "Utils/TimeGrid.h"
#include "Utils/TuningConfig.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace OpenTune;
using OpenTune::TestSupport::ProcessorFixture;

namespace {

constexpr int kNoteFixtureHopSize = 256;
constexpr int kNoteFixtureFrameCount = 100;
constexpr double kNoteFixtureSampleRate = 1000.0;

ContentKey createClip(OpenTuneAudioProcessor& processor, ContentState state)
{
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return {};
    const auto key = repository->createClip();
    auto* content = repository->findClip(key);
    if (content == nullptr)
        return {};
    content->initializeContent(std::move(state));
    return key;
}

ControlInstanceFacts makeFacts()
{
    ControlInstanceFacts facts;
    facts.instanceId = "0123456789abcdef0123456789abcdef";
    return facts;
}

std::string contentHandle(OpenTuneAudioProcessor& processor, const ControlInstanceFacts& facts, const ContentKey& key)
{
    return controlFormatHandle(ControlHandleKind::Content, controlInstanceShort(facts.instanceId),
                               processor.getStandaloneContentRepository()->getContentEpoch(), key.objectId);
}

std::string placementHandle(OpenTuneAudioProcessor& processor, const ControlInstanceFacts& facts,
                            std::uint64_t placementId)
{
    return controlFormatHandle(ControlHandleKind::Placement, controlInstanceShort(facts.instanceId),
                               processor.getStandaloneContentRepository()->getContentEpoch(), placementId);
}

struct CallOutcome
{
    bool ok = false;
    std::string error;
    JsonValue result;
};

CallOutcome callControl(OpenTuneAudioProcessor& processor, const ControlInstanceFacts& facts,
                        const std::string& methodName, const JsonValue& params)
{
    CallOutcome outcome;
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

ContentState makeOutOfOrderNotesState()
{
    ContentState state;
    state.sampleRate = kNoteFixtureSampleRate;
    // Identity time grid covering the notes and the placement (timeline 1.0s-6.0s).
    state.timeGrid = TimeGridSnapshot::makeIdentity(5.0);
    auto curve = std::make_shared<PitchCurve>();
    curve->setSampleRate(kNoteFixtureSampleRate);
    curve->setHopSize(kNoteFixtureHopSize);
    curve->setOriginalF0(std::vector<float>(kNoteFixtureFrameCount, 220.0f));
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
    return state;
}

JsonValue contentParams(const std::string& contentId)
{
    JsonValue params = JsonValue::object();
    params.appendMember("contentId", JsonValue::string(contentId));
    return params;
}

void testGetNotesOrderPaginationRangeAndPlacement()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto key = createClip(processor, makeOutOfOrderNotesState());
    if (!check(key.isValid(), "getNotes fixture content is created"))
        return;
    const auto facts = makeFacts();
    const auto contentId = contentHandle(processor, facts, key);

    // Page 1: no range, limit 2. Notes are listed in protocol order (start time), not storage order.
    std::string cursor;
    {
        JsonValue params = contentParams(contentId);
        params.appendMember("limit", JsonValue::integer(2));
        const auto outcome = callControl(processor, facts, "content.getNotes", params);
        if (!check(outcome.ok, "content.getNotes page 1 succeeds")) {
            std::fprintf(stderr, "getNotes page 1 error: %s\n", outcome.error.c_str());
            return;
        }
        const auto& result = outcome.result;
        const JsonValue* total = result.find("totalCount");
        const JsonValue* notes = result.find("notes");
        const JsonValue* next = result.find("nextCursor");
        if (!check(total != nullptr && total->asDouble() == 3.0 && notes != nullptr && notes->size() == 2,
                   "getNotes page 1 reports totalCount 3 and returns two notes"))
            return;
        check(notes->at(0).find("index") != nullptr && notes->at(0).find("index")->asDouble() == 0.0,
              "page 1 first note has protocol index 0");
        check(notes->at(1).find("index") != nullptr && notes->at(1).find("index")->asDouble() == 1.0,
              "page 1 second note has protocol index 1");
        check(notes->at(0).find("startContentSec") != nullptr
                  && TestSupport::nearlyEqual(notes->at(0).find("startContentSec")->asDouble(), 0.0, 1.0e-6),
              "page 1 first note starts at 0.0s");
        check(notes->at(1).find("startContentSec") != nullptr
                  && TestSupport::nearlyEqual(notes->at(1).find("startContentSec")->asDouble(), 0.5, 1.0e-6),
              "page 1 second note starts at 0.5s");
        if (!check(next != nullptr && next->isString() && !next->text().empty(),
                   "getNotes page 1 returns a non-empty nextCursor"))
            return;
        cursor = next->text();
    }
    // Page 2: continue with the cursor; only the third note is left and there is no further cursor.
    {
        JsonValue params = contentParams(contentId);
        params.appendMember("limit", JsonValue::integer(2));
        params.appendMember("cursor", JsonValue::string(cursor));
        const auto outcome = callControl(processor, facts, "content.getNotes", params);
        if (!check(outcome.ok, "content.getNotes page 2 succeeds")) {
            std::fprintf(stderr, "getNotes page 2 error: %s\n", outcome.error.c_str());
            return;
        }
        const auto& result = outcome.result;
        const JsonValue* total = result.find("totalCount");
        const JsonValue* notes = result.find("notes");
        const JsonValue* next = result.find("nextCursor");
        if (!check(total != nullptr && total->asDouble() == 3.0 && notes != nullptr && notes->size() == 1,
                   "getNotes page 2 keeps totalCount 3 and returns the last note"))
            return;
        check(notes->at(0).find("index") != nullptr && notes->at(0).find("index")->asDouble() == 2.0,
              "page 2 note has protocol index 2");
        check(notes->at(0).find("startContentSec") != nullptr
                  && TestSupport::nearlyEqual(notes->at(0).find("startContentSec")->asDouble(), 2.0, 1.0e-6),
              "page 2 note starts at 2.0s");
        check(next != nullptr && next->isNull(), "final getNotes page has a null nextCursor");
    }
    // Content range [0.2, 1.2]: overlaps the notes at 0.0-1.0 and 0.5-1.5 only. Their protocol positions are
    // 0 and 1; their storage indexes are 1 and 2.
    {
        JsonValue range = JsonValue::object();
        range.appendMember("startContentSec", JsonValue::number("0.2", 0.2));
        range.appendMember("endContentSec", JsonValue::number("1.2", 1.2));
        JsonValue params = contentParams(contentId);
        params.appendMember("range", std::move(range));
        const auto outcome = callControl(processor, facts, "content.getNotes", params);
        if (!check(outcome.ok, "content.getNotes content range succeeds")) {
            std::fprintf(stderr, "getNotes content range error: %s\n", outcome.error.c_str());
            return;
        }
        const auto& result = outcome.result;
        const JsonValue* total = result.find("totalCount");
        const JsonValue* notes = result.find("notes");
        if (!check(total != nullptr && total->asDouble() == 2.0 && notes != nullptr && notes->size() == 2,
                   "content range returns the two overlapping notes"))
            return;
        check(notes->at(0).find("index") != nullptr && notes->at(0).find("index")->asDouble() == 0.0,
              "content range first hit carries protocol index 0");
        check(notes->at(1).find("index") != nullptr && notes->at(1).find("index")->asDouble() == 1.0,
              "content range second hit carries protocol index 1");
        check(notes->at(0).find("startContentSec") != nullptr
                  && TestSupport::nearlyEqual(notes->at(0).find("startContentSec")->asDouble(), 0.0, 1.0e-6),
              "content range first hit starts at 0.0s");
        check(notes->at(1).find("startContentSec") != nullptr
                  && TestSupport::nearlyEqual(notes->at(1).find("startContentSec")->asDouble(), 0.5, 1.0e-6),
              "content range second hit starts at 0.5s");
    }
    // Placement timeline range [1.2, 2.2] with timelineStart=1.0 and an empty grid maps to content [0.2, 1.2].
    auto* arrangement = processor.getStandaloneArrangement();
    if (!check(arrangement != nullptr, "standalone arrangement exists"))
        return;
    StandaloneArrangement::Placement placement;
    placement.contentKey = key;
    placement.timelineStartSeconds = 1.0;
    placement.durationSeconds = 5.0;
    placement.name = "notes range";
    if (!check(arrangement->insertPlacement(0, placement), "placement of the notes fixture is inserted"))
        return;
    const auto placementId = placementHandle(processor, facts, placement.placementId);
    {
        JsonValue range = JsonValue::object();
        range.appendMember("startTimelineSec", JsonValue::number("1.2", 1.2));
        range.appendMember("endTimelineSec", JsonValue::number("2.2", 2.2));
        JsonValue params = JsonValue::object();
        params.appendMember("placementId", JsonValue::string(placementId));
        params.appendMember("range", std::move(range));
        const auto outcome = callControl(processor, facts, "content.getNotes", params);
        if (!check(outcome.ok, "content.getNotes timeline range succeeds")) {
            std::fprintf(stderr, "getNotes timeline range error: %s\n", outcome.error.c_str());
            return;
        }
        const auto& result = outcome.result;
        const JsonValue* total = result.find("totalCount");
        const JsonValue* notes = result.find("notes");
        if (!check(total != nullptr && total->asDouble() == 2.0 && notes != nullptr && notes->size() == 2,
                   "timeline range returns the two overlapping notes"))
            return;
        check(notes->at(0).find("index") != nullptr && notes->at(0).find("index")->asDouble() == 0.0,
              "timeline range first hit carries protocol index 0");
        check(notes->at(1).find("index") != nullptr && notes->at(1).find("index")->asDouble() == 1.0,
              "timeline range second hit carries protocol index 1");
        const JsonValue* start0 = notes->at(0).find("startTimelineSec");
        const JsonValue* end0 = notes->at(0).find("endTimelineSec");
        const JsonValue* start1 = notes->at(1).find("startTimelineSec");
        const JsonValue* end1 = notes->at(1).find("endTimelineSec");
        check(start0 != nullptr && start0->isNumber()
                  && TestSupport::nearlyEqual(start0->asDouble(), 1.0, 1.0e-6),
              "timeline range first hit starts at timeline 1.0s");
        check(end0 != nullptr && end0->isNumber()
                  && TestSupport::nearlyEqual(end0->asDouble(), 2.0, 1.0e-6),
              "timeline range first hit ends at timeline 2.0s");
        check(start1 != nullptr && start1->isNumber()
                  && TestSupport::nearlyEqual(start1->asDouble(), 1.5, 1.0e-6),
              "timeline range second hit starts at timeline 1.5s");
        check(end1 != nullptr && end1->isNumber()
                  && TestSupport::nearlyEqual(end1->asDouble(), 2.5, 1.0e-6),
              "timeline range second hit ends at timeline 2.5s");
    }
}

ContentState makeShiftedPitchCurveState()
{
    ContentState state;
    state.sampleRate = 16000.0;
    auto curve = std::make_shared<PitchCurve>();
    curve->setSampleRate(16000.0);
    curve->setHopSize(160);
    curve->setOriginalF0({0.0f, 220.0f, 233.0f, 246.94f, 0.0f, 277.18f, 329.63f, 440.0f});
    state.analysis.originalF0State = OriginalF0State::Ready;
    state.analysis.pitchCurve = std::move(curve);
    state.pitchShiftSettings.semitone = 12;
    return state;
}

void testGetPitchCurvePitchShiftAndPagination()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto key = createClip(processor, makeShiftedPitchCurveState());
    if (!check(key.isValid(), "getPitchCurve fixture content is created"))
        return;
    const auto facts = makeFacts();
    const auto contentId = contentHandle(processor, facts, key);
    const float tuningHz = TuningConfig::currentTuningHz();
    static constexpr float kOriginalF0[] = {0.0f, 220.0f, 233.0f, 246.94f, 0.0f, 277.18f, 329.63f, 440.0f};
    constexpr std::size_t kFrames = sizeof(kOriginalF0) / sizeof(kOriginalF0[0]);

    std::size_t nextFrame = 0;
    std::string cursor;
    int pages = 0;
    while (nextFrame < kFrames) {
        JsonValue params = contentParams(contentId);
        params.appendMember("limit", JsonValue::integer(3));
        if (!cursor.empty())
            params.appendMember("cursor", JsonValue::string(cursor));
        const auto outcome = callControl(processor, facts, "content.getPitchCurve", params);
        if (!check(outcome.ok, "content.getPitchCurve page succeeds")) {
            std::fprintf(stderr, "getPitchCurve error: %s\n", outcome.error.c_str());
            return;
        }
        const auto& result = outcome.result;
        const JsonValue* f0State = result.find("f0State");
        check(f0State != nullptr && f0State->text() == "ready", "getPitchCurve reports f0State ready");
        const JsonValue* tuning = result.find("tuningHz");
        check(tuning != nullptr && TestSupport::nearlyEqual(tuning->asDouble(), tuningHz, 1.0e-3),
              "getPitchCurve reports the current tuning");
        const std::size_t expectedCount = std::min<std::size_t>(3, kFrames - nextFrame);
        const JsonValue* pointCount = result.find("pointCount");
        if (!check(pointCount != nullptr && pointCount->asDouble() == static_cast<double>(expectedCount),
                   "getPitchCurve page pointCount matches remaining frames"))
            return;
        const JsonValue* original = result.find("originalMidi");
        const JsonValue* corrected = result.find("correctedMidi");
        if (!check(original != nullptr && corrected != nullptr && original->size() == expectedCount
                       && corrected->size() == expectedCount,
                   "getPitchCurve page arrays match pointCount"))
            return;
        for (std::size_t i = 0; i < expectedCount; ++i) {
            const float f0 = kOriginalF0[nextFrame + i];
            const auto& originalPoint = original->at(i);
            const auto& correctedPoint = corrected->at(i);
            if (f0 <= 0.0f) {
                check(originalPoint.isNull() && correctedPoint.isNull(),
                      "unvoiced frame has null original and corrected MIDI");
                continue;
            }
            const double expectedOriginal = PitchUtils::freqToMidi(f0, tuningHz);
            const double expectedCorrected = PitchUtils::freqToMidi(f0 * 2.0f, tuningHz);
            check(originalPoint.isNumber() && correctedPoint.isNumber()
                      && TestSupport::nearlyEqual(originalPoint.asDouble(), expectedOriginal, 1.0e-3)
                      && TestSupport::nearlyEqual(correctedPoint.asDouble(), expectedCorrected, 1.0e-3)
                      && TestSupport::nearlyEqual(correctedPoint.asDouble() - originalPoint.asDouble(), 12.0,
                                                  1.0e-3),
                  "voiced frame has expected original and +12 semitone corrected MIDI");
        }
        nextFrame += expectedCount;
        ++pages;
        const JsonValue* nextCursor = result.find("nextCursor");
        if (!check(nextCursor != nullptr, "getPitchCurve nextCursor member exists"))
            return;
        if (nextFrame < kFrames) {
            if (!check(nextCursor->isString() && !nextCursor->text().empty(),
                       "non-final getPitchCurve page returns nextCursor"))
                return;
            cursor = nextCursor->text();
        } else {
            check(nextCursor->isNull(), "final getPitchCurve page has null nextCursor");
        }
    }
    check(nextFrame == kFrames && pages == 3, "getPitchCurve pagination covers 8 frames in 3 pages");
}

ContentState makeStaircaseF0State()
{
    ContentState state;
    state.sampleRate = 16000.0;
    auto curve = std::make_shared<PitchCurve>();
    curve->setSampleRate(16000.0);
    curve->setHopSize(160);
    std::vector<float> f0;
    f0.insert(f0.end(), 20, 220.0f);
    f0.insert(f0.end(), 20, 233.0f);
    f0.insert(f0.end(), 20, 277.0f);
    curve->setOriginalF0(f0);
    state.analysis.originalF0State = OriginalF0State::Ready;
    state.analysis.pitchCurve = std::move(curve);
    return state;
}

CallOutcome callSegmentNotes(OpenTuneAudioProcessor& processor, const ControlInstanceFacts& facts,
                             const std::string& contentId, std::optional<double> splitCents,
                             std::optional<std::pair<double, double>> range = std::nullopt)
{
    JsonValue params = contentParams(contentId);
    if (splitCents)
        params.appendMember("noteSplitCents", JsonValue::number(std::to_string(*splitCents), *splitCents));
    if (range) {
        JsonValue rangeJson = JsonValue::object();
        rangeJson.appendMember("startContentSec", JsonValue::number(std::to_string(range->first), range->first));
        rangeJson.appendMember("endContentSec", JsonValue::number(std::to_string(range->second), range->second));
        params.appendMember("range", std::move(rangeJson));
    }
    return callControl(processor, facts, "content.segmentNotes", params);
}

void testSegmentNotesThresholdsRangeAndEmptyF0()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto facts = makeFacts();
    const auto key = createClip(processor, makeStaircaseF0State());
    if (!check(key.isValid(), "segmentNotes fixture content is created"))
        return;
    const auto contentId = contentHandle(processor, facts, key);

    const auto split50 = callSegmentNotes(processor, facts, contentId, 50.0);
    const auto split150 = callSegmentNotes(processor, facts, contentId, 150.0);
    if (!check(split50.ok, "content.segmentNotes at 50 cents succeeds")) {
        std::fprintf(stderr, "segmentNotes 50 error: %s\n", split50.error.c_str());
        return;
    }
    if (!check(split150.ok, "content.segmentNotes at 150 cents succeeds")) {
        std::fprintf(stderr, "segmentNotes 150 error: %s\n", split150.error.c_str());
        return;
    }
    const JsonValue* splitEcho = split50.result.find("noteSplitCents");
    check(splitEcho != nullptr && TestSupport::nearlyEqual(splitEcho->asDouble(), 50.0, 1.0e-6),
          "segmentNotes echoes noteSplitCents");
    const JsonValue* segments50 = split50.result.find("segments");
    const JsonValue* segments150 = split150.result.find("segments");
    if (!check(segments50 != nullptr && segments150 != nullptr && segments50->size() == 3
                   && segments150->size() == 2,
               "staircase F0 gives 3 segments at 50 cents and 2 segments at 150 cents"))
        return;
    check(segments150->at(1).find("startContentSec") != nullptr
              && TestSupport::nearlyEqual(segments150->at(1).find("startContentSec")->asDouble(), 0.4, 1.0e-5),
          "150-cent segmentation splits at the 300-cent step (0.4s)");

    const auto ranged = callSegmentNotes(processor, facts, contentId, 50.0, std::pair<double, double>{0.45, 0.55});
    if (!check(ranged.ok, "content.segmentNotes with range succeeds")) {
        std::fprintf(stderr, "segmentNotes ranged error: %s\n", ranged.error.c_str());
        return;
    }
    const JsonValue* rangedSegments = ranged.result.find("segments");
    if (!check(rangedSegments != nullptr && rangedSegments->size() == 1,
               "range filter keeps only the overlapping segment"))
        return;
    check(rangedSegments->at(0).find("startContentSec") != nullptr
              && TestSupport::nearlyEqual(rangedSegments->at(0).find("startContentSec")->asDouble(), 0.4, 1.0e-5),
          "range-filtered segment starts at 0.4s");
    check(rangedSegments->at(0).find("endContentSec") != nullptr
              && TestSupport::nearlyEqual(rangedSegments->at(0).find("endContentSec")->asDouble(), 0.615, 1.0e-5),
          "range-filtered segment ends at 0.615s");

    const auto emptyKey = createClip(processor, ContentState{});
    if (!check(emptyKey.isValid(), "empty F0 fixture content is created"))
        return;
    const auto emptyId = contentHandle(processor, facts, emptyKey);
    const auto empty = callSegmentNotes(processor, facts, emptyId, std::nullopt);
    if (!check(empty.ok, "content.segmentNotes without usable F0 succeeds")) {
        std::fprintf(stderr, "segmentNotes empty error: %s\n", empty.error.c_str());
        return;
    }
    const JsonValue* emptySegments = empty.result.find("segments");
    const JsonValue* f0State = empty.result.find("f0State");
    check(emptySegments != nullptr && emptySegments->isArray() && emptySegments->size() == 0,
          "content without usable F0 returns an empty segments array");
    check(f0State != nullptr && f0State->text() == "notRequested",
          "content without usable F0 reports f0State notRequested");
}

} // namespace

int main()
{
    testGetNotesOrderPaginationRangeAndPlacement();
    testGetPitchCurvePitchShiftAndPagination();
    testSegmentNotesThresholdsRangeAndEmptyF0();
    if (failures == 0)
        std::printf("ContentReadOps tests passed.\n");
    return failures == 0 ? 0 : 1;
}
