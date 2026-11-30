#include "../Source/PluginProcessor.h"
#include "../Source/Standalone/StandaloneMediaOperations.h"
#include "../Source/StandaloneArrangement.h"

#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include <juce_gui_basics/juce_gui_basics.h>

// 导入产品规则回归：覆盖 docs/API引入控制复杂度精简计划.md §7 对照表中可离线判定的用例。
// 只驱动 Source/Standalone/StandaloneMediaOperations 这一处产品判定：
//   * planImport      —— 目标轨、容量接受/截断、新轨满槽（§7 335、337-341 行）；
//   * ImportOperation —— 计划受理、逐项失败与作业终态（§7 344、347-348 行）。
// 需要真实解码音频才能观察的判据（提交后的 placement 轨号/起点/时长/revision、dirty、
// ITEMS_TRIMMED 警告、提交后可见轨数增长、多声道 too_many_channels）不在此伪造素材。

namespace {

using OpenTune::OpenTuneAudioProcessor;
using OpenTune::StandaloneMediaOperations::ImportError;
using OpenTune::StandaloneMediaOperations::ImportLayout;
using OpenTune::StandaloneMediaOperations::ImportOperation;
using OpenTune::StandaloneMediaOperations::ImportRequest;
using OpenTune::StandaloneMediaOperations::planImport;

bool expect(bool condition, const char* message)
{
    if (!condition)
        std::cerr << message << '\n';
    return condition;
}

// 计划判定只读取路径，不触碰文件系统；用不存在的路径即可，不新建任何文件。
std::vector<juce::File> missingFiles(int count)
{
    std::vector<juce::File> files;
    files.reserve(static_cast<std::size_t>(count));
    const auto directory = juce::File::getCurrentWorkingDirectory();
    for (int index = 0; index < count; ++index)
        files.push_back(directory.getChildFile("import-plan-missing-" + juce::String(index) + ".wav"));
    return files;
}

bool hasImportError(const std::optional<ImportError>& error, const char* kind, const char* reason)
{
    return error.has_value() && error->kind == kind && error->reason == reason;
}

struct ProcessorFixture
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    OpenTuneAudioProcessor processor;

    ProcessorFixture()
    {
        processor.prepareToPlay(44100.0, 512);
        arrangement().setVisibleTrackCount(4);
    }

    OpenTune::StandaloneArrangement& arrangement() { return *processor.getStandaloneArrangement(); }
};

// §7 335「单文件导入」+ R1：显式 trackId 覆盖活动轨；未给目标时落在活动轨。
// 起点秒、时长、content revision、dirty、撤销条数需要真实解码提交，本用例不断言。
bool testSingleImportTargetsTheRequestedTrack()
{
    ProcessorFixture fixture;
    auto& arrangement = fixture.arrangement();
    if (!expect(arrangement.setActiveTrack(1), "single-import fixture could not set the active track"))
        return false;

    ImportRequest explicitTrack;
    explicitTrack.files = missingFiles(1);
    explicitTrack.trackId = 2;
    const auto explicitPlan = planImport(fixture.processor, explicitTrack);
    if (!expect(explicitPlan.firstTrackId == 2, "an explicit trackId must win over the active track"))
        return false;
    if (!expect(explicitPlan.acceptedCount == 1 && explicitPlan.trimmedCount == 0,
                "one file on an explicit track must be accepted without trimming"))
        return false;
    if (!expect(!explicitPlan.rejection.has_value(),
                "an explicit valid trackId must not be rejected"))
        return false;

    if (!expect(arrangement.setActiveTrack(3), "single-import fixture could not move the active track"))
        return false;
    ImportRequest activeTrack;
    activeTrack.files = missingFiles(1);
    const auto activePlan = planImport(fixture.processor, activeTrack);
    return expect(activePlan.firstTrackId == 3,
                  "without trackId or newTrack the import must target the active track")
        && expect(activePlan.acceptedCount == 1 && activePlan.trimmedCount == 0,
                  "the active-track import of one file must accept exactly that file");
}

// §7 340「新轨（空槽）」：newTrack 取下一个可见槽。提交后可见轨数 3→4 与
// TRACK_AUTO_REVEALED 需要真实解码提交，本用例只断言计划的目标轨与接受数。
bool testNewTrackTakesTheNextVisibleSlot()
{
    ProcessorFixture fixture;
    fixture.arrangement().setVisibleTrackCount(3);

    ImportRequest request;
    request.files = missingFiles(1);
    request.newTrack = true;
    const auto plan = planImport(fixture.processor, request);
    if (!expect(plan.firstTrackId == 3, "newTrack must target the next visible slot"))
        return false;
    if (!expect(plan.acceptedCount == 1 && plan.trimmedCount == 0,
                "one file into a free new track must be accepted without trimming"))
        return false;
    return expect(!plan.rejection.has_value(), "a free track slot must not be rejected");
}

// §7 341「新轨（满槽）」：全部轨槽可见时 newTrack 整批拒绝，且不计入 trimmed。
bool testNewTrackAtCapacityIsRejected()
{
    ProcessorFixture fixture;
    fixture.arrangement().setVisibleTrackCount(OpenTuneAudioProcessor::MAX_TRACKS);

    ImportRequest request;
    request.files = missingFiles(1);
    request.newTrack = true;
    const auto plan = planImport(fixture.processor, request);
    // §5.5：新轨满槽的项 trimmed:false，错误为 track_capacity，不计 counts.trimmed；请求本身不被拒绝。
    if (!expect(!plan.rejection.has_value(), "a full new track must not reject the request itself"))
        return false;
    if (!expect(plan.itemRejection.has_value(), "newTrack with every slot visible must fail every item"))
        return false;
    if (!expect(plan.itemRejection->kind == "INVALID_ARGUMENT" && plan.itemRejection->reason == "track_capacity",
                "the full-slot item error must be INVALID_ARGUMENT/track_capacity"))
        return false;
    if (!expect(plan.itemRejection->detail.find("every track slot is visible") != std::string::npos,
                "the full-slot item error detail must be 'every track slot is visible'"))
        return false;
    return expect(plan.acceptedCount == 0 && plan.trimmedCount == 0,
                  "a rejected new-track import must accept nothing and trim nothing");
}

// §7 337「分轨布局（有余量）」：可见 2 轨、起点轨 2 时 6 个文件全部接受。
// 提交后占轨 2-7、可见轨数变为 8 需要真实解码提交，本用例只断言计划契约。
bool testSeparateTracksAcceptsFilesWithinCapacity()
{
    ProcessorFixture fixture;
    fixture.arrangement().setVisibleTrackCount(2);

    ImportRequest request;
    request.files = missingFiles(6);
    request.layout = ImportLayout::SeparateTracks;
    request.trackId = 2;
    const auto plan = planImport(fixture.processor, request);
    if (!expect(plan.firstTrackId == 2, "separate tracks must start at the requested track"))
        return false;
    if (!expect(plan.acceptedCount == 6,
                "six files must fit the MaxTracks - firstTrackId remaining slots"))
        return false;
    return expect(plan.trimmedCount == 0 && !plan.rejection.has_value(),
                  "a batch within the track capacity must trim nothing and not be rejected");
}

// §7 338「分轨布局（截断）」：14 个文件、起点轨 2 → 接受 10 项、截断 4 项。
bool testSeparateTracksTrimsFilesBeyondCapacity()
{
    ProcessorFixture fixture;
    fixture.arrangement().setVisibleTrackCount(2);

    ImportRequest request;
    request.files = missingFiles(14);
    request.layout = ImportLayout::SeparateTracks;
    request.trackId = 2;
    const auto plan = planImport(fixture.processor, request);
    if (!expect(plan.firstTrackId == 2, "separate tracks must start at the requested track"))
        return false;
    if (!expect(plan.acceptedCount == 10,
                "separate tracks must accept MaxTracks - firstTrackId files"))
        return false;
    if (!expect(plan.trimmedCount == 4, "the four files beyond track 11 must be trimmed"))
        return false;
    return expect(!plan.rejection.has_value(),
                  "capacity trimming must not become a batch rejection");
}

// §7 339「分轨布局（单文件余量）」：trackId 11、3 个文件 → 只接受轨 11 的 1 项。
bool testSeparateTracksKeepsTheLastRemainingSlot()
{
    ProcessorFixture fixture;
    fixture.arrangement().setVisibleTrackCount(OpenTuneAudioProcessor::MAX_TRACKS);

    ImportRequest request;
    request.files = missingFiles(3);
    request.layout = ImportLayout::SeparateTracks;
    request.trackId = 11;
    const auto plan = planImport(fixture.processor, request);
    if (!expect(plan.firstTrackId == 11, "separate tracks must start at track 11"))
        return false;
    if (!expect(plan.acceptedCount == 1, "track 11 is the last slot, so only one file fits"))
        return false;
    if (!expect(plan.trimmedCount == 2, "the two files beyond track 11 must be trimmed"))
        return false;
    return expect(!plan.rejection.has_value(), "a partially fitting batch must not be rejected");
}

// §7 336「顺序布局」：3 个文件、sequential、显式起点 5.0 s 全部落在同一条轨。
// 三项起点 5.0 / 5.0+d1 / 5.0+d1+d2 由提交时推进（StandaloneMediaOperations.cpp:285-286），
// 需要可解码素材；离线只断言计划契约，不用假文件触发解码。
bool testSequentialPlanKeepsOneTrackAndTheRequestedStart()
{
    ProcessorFixture fixture;
    if (!expect(fixture.arrangement().setActiveTrack(2),
                "sequential fixture could not set the active track"))
        return false;

    ImportRequest request;
    request.files = missingFiles(3);
    request.layout = ImportLayout::Sequential;
    request.startTimelineSec = 5.0;
    const auto plan = planImport(fixture.processor, request);
    if (!expect(plan.firstTrackId == 2, "sequential layout must keep the single target track"))
        return false;
    if (!expect(plan.acceptedCount == 3, "sequential layout must accept every file on one track"))
        return false;
    return expect(plan.trimmedCount == 0 && !plan.rejection.has_value(),
                  "sequential layout must neither trim nor reject within capacity");
}

// §7 344「非音频扩展名」：扩展名不参与任何导入判定（§5.4 删除了 path_bad_extension）。
// 离线可判定：计划受理 notes.txt；缺失路径的失败原因为 file_not_found（而非扩展名类错误）。
// 真实 .txt 的 unsupported_format 需要解码线程完成回调，本测试不伪造文件。
bool testNonAudioExtensionIsOnlyRejectedByTheMissingFile()
{
    ProcessorFixture fixture;
    ImportRequest request;
    request.files = {juce::File::getCurrentWorkingDirectory().getChildFile("notes.txt")};

    const auto plan = planImport(fixture.processor, request);
    if (!expect(!plan.rejection.has_value() && plan.acceptedCount == 1 && plan.trimmedCount == 0,
                "a notes.txt path must not be rejected by the import plan"))
        return false;

    ImportOperation operation(fixture.processor, request);
    operation.start();
    if (!expect(!operation.rejection().has_value(),
                "accepting a notes.txt path must not set a plan rejection"))
        return false;
    if (!expect(operation.items().size() == 1, "the import must carry exactly one item"))
        return false;

    operation.step();
    if (!expect(operation.finished(), "a missing notes.txt item must settle the import"))
        return false;

    const auto& item = operation.items().front();
    if (!expect(!item.trimmed && !item.imported,
                "a missing notes.txt item must be failed, neither trimmed nor imported"))
        return false;
    return expect(hasImportError(item.error, "NOT_FOUND", "file_not_found"),
                  "a missing notes.txt path must fail as file_not_found, not as a bad extension");
}

// §7 347「作业终态」：有待解码项时作业未完成，step() 在解码完成前不得推进终态。
// 用测试可执行文件本身（存在、非音频、不新建文件）制造一个待解码项：解码完成回调
// 只经消息队列回到步进线程，故 start() 之后本进程必然观察到未完成。
bool testImportOperationStaysRunningWhileDecoding()
{
    ProcessorFixture fixture;
    ImportRequest request;
    request.files = {juce::File::getSpecialLocation(juce::File::currentExecutableFile)};

    ImportOperation operation(fixture.processor, request);
    operation.start();
    if (!expect(!operation.rejection().has_value(),
                "an existing non-audio path must not be rejected by the import plan"))
        return false;
    if (!expect(operation.items().size() == 1 && !operation.items().front().imported
                    && !operation.items().front().error.has_value(),
                "a pending decode must leave its item undecided"))
        return false;
    if (!expect(!operation.finished(), "an import waiting for a decode must not be finished"))
        return false;

    operation.step();
    return expect(!operation.finished(), "stepping before the decode completes must not finish the import");
}

// §7 347/348「作业终态」「多文件作业」的失败侧：缺失文件逐项结算为失败，
// 整个作业进入终态且不再变化（不用真实音频即可离线判定）。
bool testImportOperationSettlesMissingFiles()
{
    ProcessorFixture fixture;
    ImportRequest request;
    request.files = missingFiles(2);
    request.layout = ImportLayout::Sequential;   // 多文件必须同轨；single 布局只接受首项。

    ImportOperation operation(fixture.processor, request);
    operation.start();
    if (!expect(!operation.rejection().has_value(), "missing files must not be rejected by the plan"))
        return false;
    if (!expect(operation.finished(), "fully missing files must settle the import during start"))
        return false;
    if (!expect(operation.importedCount() == 0 && operation.failedCount() == 2
                    && operation.trimmedCount() == 0,
                "the settled import must count both failed items and no imported or trimmed ones"))
        return false;
    for (const auto& item : operation.items())
        if (!expect(hasImportError(item.error, "NOT_FOUND", "file_not_found"),
                    "every missing file must settle as file_not_found"))
            return false;

    const auto itemCount = operation.items().size();
    operation.step();
    return expect(operation.finished() && operation.items().size() == itemCount,
                  "stepping a finished import must keep the terminal state");
}

// §7 338/339 + §5.5：被容量截断的项不解码、不被提交失败覆盖，counts 只统计非 trim 项的失败。
bool testTrimmedItemsAreNeverDecodedOrCommitted()
{
    ProcessorFixture fixture;
    ImportRequest request;
    request.files = missingFiles(14);
    request.layout = ImportLayout::SeparateTracks;
    request.trackId = 2;

    ImportOperation operation(fixture.processor, request);
    operation.start();
    operation.step();
    if (!expect(operation.finished(), "missing files must settle the import without a decode"))
        return false;
    if (!expect(operation.items().size() == 14 && operation.trimmedCount() == 4,
                "14 files from track 2 must accept 10 and trim 4"))
        return false;
    if (!expect(operation.failedCount() == 10 && operation.importedCount() == 0,
                "only the accepted items fail; the trimmed ones are not counted as failures"))
        return false;
    for (std::size_t index = 0; index < operation.items().size(); ++index) {
        const auto& item = operation.items()[index];
        if (index < 10) {
            if (!expect(!item.trimmed && hasImportError(item.error, "NOT_FOUND", "file_not_found"),
                        "an accepted missing file must fail as file_not_found and stay untrimmed"))
                return false;
            continue;
        }
        // 被截断的项保留自身的 track_capacity；它们从不进入解码与提交。
        if (!expect(item.trimmed && hasImportError(item.error, "INVALID_ARGUMENT", "track_capacity"),
                    "a trimmed item must keep INVALID_ARGUMENT/track_capacity"))
            return false;
    }
    return true;
}

// §7 341 + §5.5：新轨满槽是逐项失败（trimmed:false、counts.trimmed==0），不是整次调用的拒绝。
bool testFullNewTrackFailsEveryItem()
{
    ProcessorFixture fixture;
    fixture.arrangement().setVisibleTrackCount(OpenTuneAudioProcessor::MAX_TRACKS);
    ImportRequest request;
    request.files = missingFiles(2);
    request.layout = ImportLayout::Sequential;
    request.newTrack = true;

    ImportOperation operation(fixture.processor, request);
    operation.start();
    if (!expect(!operation.rejection().has_value(), "a full new track must not reject the request itself"))
        return false;
    if (!expect(operation.finished(), "a full new track must settle every item during start"))
        return false;
    if (!expect(operation.trimmedCount() == 0 && operation.failedCount() == 2,
                "every item of a full new track fails and none is trimmed"))
        return false;
    for (const auto& item : operation.items())
        if (!expect(!item.trimmed && hasImportError(item.error, "INVALID_ARGUMENT", "track_capacity"),
                    "every item of a full new track must fail as INVALID_ARGUMENT/track_capacity"))
            return false;
    return true;
}

// §7 343「多声道」（6 声道文件 → too_many_channels）需要真实多声道素材进入解码线程，
// 离线无法在不伪造音频的前提下判定，故不写假断言。

} // namespace

int main()
{
    bool passed = testSingleImportTargetsTheRequestedTrack()
        && testNewTrackTakesTheNextVisibleSlot()
        && testNewTrackAtCapacityIsRejected()
        && testSeparateTracksAcceptsFilesWithinCapacity()
        && testSeparateTracksTrimsFilesBeyondCapacity()
        && testSeparateTracksKeepsTheLastRemainingSlot()
        && testSequentialPlanKeepsOneTrackAndTheRequestedStart()
        && testNonAudioExtensionIsOnlyRejectedByTheMissingFile()
        && testImportOperationStaysRunningWhileDecoding()
        && testImportOperationSettlesMissingFiles()
        && testTrimmedItemsAreNeverDecodedOrCommitted()
        && testFullNewTrackFailsEveryItem();
    if (!passed)
        std::cerr << "StandaloneImportPlanTests failed\n";
    return passed ? 0 : 1;
}
