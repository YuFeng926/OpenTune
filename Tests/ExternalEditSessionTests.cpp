#include "Utils/ExternalEditSession.h"

#include <cstdio>
#include <vector>

#include "TestAssert.h"

// ExternalEditSession 四态检查契约：
//   Pending      �?�?edit.xml / 未标�?returned / 其它非解析失败；
//   CorruptCurve �?edit.xml 已返回但 curve.bin 存在且损坏（可修复后重试）；
//   CorruptEq    �?edit.xml 已返回但其中 EQ 非法：空�?/ slot 缺失或越�?/ type 越界
//                  （同样可修复后重试，整份退回）�?
//   Ok           �?返回且曲线可读、EQ 合法，读取结果与写入内容一致�?
//
// 纯文件契约测试：不实例化 Processor，不依赖消息线程�?

namespace {

using OpenTune::ContentKey;
using OpenTune::DomainKind;
using OpenTune::ExternalCurveCheckResult;
using OpenTune::ExternalEditSession;

std::shared_ptr<OpenTune::PitchCurveSnapshot> makeCurve()
{
    // 合法最小曲线：2 �?F0/energy，无修正段�?
    std::vector<float> f0{110.0f, 220.0f};
    std::vector<float> energy{0.5f, 0.6f};
    return std::make_shared<OpenTune::PitchCurveSnapshot>(
        f0, energy, std::vector<OpenTune::PitchCorrectionSegment>{}, 512, 44100.0);
}

OpenTune::EditableContentSnapshot makeSnapshot(std::shared_ptr<OpenTune::PitchCurveSnapshot> curve)
{
    OpenTune::EditableContentSnapshot snapshot;
    auto audio = std::make_shared<const juce::AudioBuffer<float>>(1, 512);
    snapshot.audioBuffer = audio;
    snapshot.audioSampleRate = 44100.0;
    snapshot.pitchCurve = std::move(curve);
    return snapshot;
}

juce::File makeTempDirectory()
{
    // 临时目录落在进程工作目录（构建目录）下，不写系统 %TEMP%：受限环境下系统
    // 临时目录不可写，用例会在后续文件操作上崩溃而不是给出干净的失败�?
    auto directory = juce::File::getCurrentWorkingDirectory()
        .getChildFile("external-edit-test-tmp")
        .getChildFile(juce::Uuid().toDashedString());
    if (!directory.createDirectory())
        return {};
    return directory;
}

ContentKey testKey()
{
    ContentKey key;
    key.domainKind = DomainKind::RegularVST3Capture;
    key.objectId = 42;
    return key;
}

// 手写 returned 文档：第一个音符带指定 EQ 形态；第二个音符与包络点是“其它字段”，
// 用来确认�?EQ 只让整份退回，不会局部吞掉音�?曲线/包络�?
juce::String returnedXmlWithEq(const juce::String& eqXml)
{
    const juce::String domain = juce::String(static_cast<int>(DomainKind::RegularVST3Capture));
    return juce::String("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n")
        + "<ExternalEdit status=\"returned\" domain=\"" + domain + "\" objectId=\"42\""
          " semitone=\"0\" cents=\"0\">\n"
        + "  <Note start=\"0.0\" end=\"0.5\" pitch=\"220.0\" originalPitch=\"220.0\" pitchOffset=\"0.0\""
          " retuneSpeed=\"0.5\" pitchDriftScale=\"1.0\" vibratoDepth=\"0.0\" vibratoRate=\"6.0\""
          " outputGainDb=\"0.0\" isVoiced=\"1\">\n"
        + eqXml
        + "\n  </Note>\n"
        + "  <Note start=\"0.5\" end=\"1.0\" pitch=\"440.0\" originalPitch=\"440.0\" pitchOffset=\"0.0\""
          " retuneSpeed=\"0.5\" pitchDriftScale=\"1.0\" vibratoDepth=\"0.0\" vibratoRate=\"6.0\""
          " outputGainDb=\"0.0\" isVoiced=\"1\"/>\n"
        + "  <EnvelopePoint time=\"0.0\" gainDb=\"0.0\"/>\n"
        + "</ExternalEdit>\n";
}

void testPendingWithoutReturn()
{
    const auto directory = makeTempDirectory();
    if (!directory.isDirectory()) { check(false, "temp directory unavailable"); return; }
    const auto snapshot = makeSnapshot(makeCurve());
    check(ExternalEditSession::writeSession(directory, testKey(), snapshot),
          "session written");

    const auto checkResult = ExternalEditSession::checkReturned(directory);
    check(checkResult.result == ExternalCurveCheckResult::Pending,
          "unreturned session is Pending");
    directory.deleteRecursively();
}

void testOkResultRoundTrip()
{
    const auto directory = makeTempDirectory();
    if (!directory.isDirectory()) { check(false, "temp directory unavailable"); return; }
    const auto snapshot = makeSnapshot(makeCurve());
    check(ExternalEditSession::writeSession(directory, testKey(), snapshot),
          "session written");

    const auto returned = makeSnapshot(makeCurve());
    check(ExternalEditSession::writeReturn(directory, returned),
          "return written");

    const auto checkResult = ExternalEditSession::checkReturned(directory);
    check(checkResult.result == ExternalCurveCheckResult::Ok,
          "returned session with valid curve is Ok");
    check(checkResult.document.returned, "document is marked returned");
    check(checkResult.document.sourceKey == testKey(), "source key preserved");
    check(checkResult.document.pitchCurve != nullptr, "curve present");
    if (checkResult.document.pitchCurve != nullptr) {
        check(checkResult.document.pitchCurve->getSnapshot()->getOriginalF0().size() == 2,
              "curve F0 frame count round-trips");
        check(checkResult.document.pitchCurve->getSnapshot()->getHopSize() == 512,
              "curve hop size round-trips");
    }
    directory.deleteRecursively();
}

void testCorruptCurveDetected()
{
    const auto directory = makeTempDirectory();
    if (!directory.isDirectory()) { check(false, "temp directory unavailable"); return; }
    const auto snapshot = makeSnapshot(makeCurve());
    check(ExternalEditSession::writeSession(directory, testKey(), snapshot),
          "session written");

    const auto returned = makeSnapshot(makeCurve());
    check(ExternalEditSession::writeReturn(directory, returned),
          "return written");

    // 模拟损坏：truncate curve.bin 到非法大小（保留 OTC1 magic 以外的随机字节）�?
    const auto curve = directory.getChildFile("curve.bin");
    check(curve.existsAsFile(), "curve.bin exists before corruption");
    check(curve.replaceWithText(juce::String("OTC1broken")),
          "curve.bin corrupted");

    const auto checkResult = ExternalEditSession::checkReturned(directory);
    check(checkResult.result == ExternalCurveCheckResult::CorruptCurve,
          "corrupt returned curve is reported as CorruptCurve");

    // 会话目录保持原样：修复曲线后可重试�?
    check(ExternalEditSession::audioFile(directory).existsAsFile(),
          "session directory preserved for retry");
    directory.deleteRecursively();
}

// �?EQ 形态（空链 / slot=-1 / slot 缺失 / type=260）：整份外部编辑退回并�?CorruptEq�?
// 修复该音符的 EQ 后同一次检查立刻回�?Ok，说明其它音符、包络与曲线原样保留�?
void testCorruptEqRejectsWholeEdit()
{
    const juce::String validEq =
        "<EqSettings active=\"1\">"
        "<Filter type=\"1\" frequencyHz=\"500.0\" gainDb=\"0.0\" q=\"2.0\" slot=\"0\" bypassed=\"0\"/>"
        "</EqSettings>";

    struct EqShape
    {
        const char* label;
        const char* eqXml;
    };
    const EqShape shapes[] = {
        { "empty filter chain", "<EqSettings active=\"1\"/>" },
        { "slot=-1", "<EqSettings active=\"1\"><Filter type=\"2\" frequencyHz=\"3000.0\" gainDb=\"0.0\" q=\"2.0\" slot=\"-1\" bypassed=\"0\"/></EqSettings>" },
        { "slot missing", "<EqSettings active=\"1\"><Filter type=\"2\" frequencyHz=\"3000.0\" gainDb=\"0.0\" q=\"2.0\" bypassed=\"0\"/></EqSettings>" },
        { "type=260", "<EqSettings active=\"1\"><Filter type=\"260\" frequencyHz=\"3000.0\" gainDb=\"0.0\" q=\"2.0\" slot=\"2\" bypassed=\"0\"/></EqSettings>" },
    };

    for (const auto& shape : shapes) {
        const auto directory = makeTempDirectory();
    if (!directory.isDirectory()) { check(false, "temp directory unavailable"); return; }
        check(ExternalEditSession::writeSession(directory, testKey(), makeSnapshot(makeCurve())),
              "session written");
        const auto editXml = directory.getChildFile("edit.xml");
        check(editXml.replaceWithText(returnedXmlWithEq(shape.eqXml)), "returned XML written");

        const auto corrupt = ExternalEditSession::checkReturned(directory);
        check(corrupt.result == ExternalCurveCheckResult::CorruptEq,
              (juce::String("corrupt EQ (") + shape.label + ") fails the whole edit").toRawUTF8());
        check(ExternalEditSession::audioFile(directory).existsAsFile(),
              "session audio preserved for retry");
        check(directory.getChildFile("curve.bin").existsAsFile(),
              "session curve preserved for retry");

        // 只改该音符的 EQ，其余内容一字未动�?
        check(editXml.replaceWithText(returnedXmlWithEq(validEq)), "repaired XML written");
        const auto repaired = ExternalEditSession::checkReturned(directory);
        check(repaired.result == ExternalCurveCheckResult::Ok,
              (juce::String("fixed EQ (") + shape.label + ") becomes Ok").toRawUTF8());
        check(repaired.document.notes.size() == 2, "both notes survive the retry");
        check(repaired.document.notes.front().eq.has_value(), "repaired note keeps its EQ");
        check(repaired.document.pitchCurve != nullptr, "curve survives the retry");
        if (repaired.document.pitchCurve != nullptr) {
            check(repaired.document.pitchCurve->getSnapshot()->getOriginalF0().size() == 2,
                  "curve F0 frames survive the retry");
        }
        directory.deleteRecursively();
    }
}

void testMalformedReturnedXmlIsPending()
{
    const auto directory = makeTempDirectory();
    if (!directory.isDirectory()) { check(false, "temp directory unavailable"); return; }
    const auto snapshot = makeSnapshot(makeCurve());
    check(ExternalEditSession::writeSession(directory, testKey(), snapshot),
          "session written");
    check(ExternalEditSession::writeReturn(directory, snapshot),
          "return written");

    check(directory.getChildFile("edit.xml").replaceWithText(
              "<<<"),
          "returned XML corrupted");

    const auto checkResult = ExternalEditSession::checkReturned(directory);
    check(checkResult.result == ExternalCurveCheckResult::Pending,
          "malformed returned XML is not reported as a corrupt curve");
    directory.deleteRecursively();
}

// 手写 curve.bin：用指定魔数写出与生产端同序的载荷。写 OTC1 时省掉每段的
// retuneSpeedAuthored 位，用来复现旧外部编辑器（另一个安装版本）返回的载荷�?
void writeRawCurve(const juce::File& file, const char* magic,
                   const std::vector<OpenTune::PitchCorrectionSegment>& segments,
                   bool writeAuthoredFlag)
{
    const auto writeRawFloats = [](juce::OutputStream& out, const std::vector<float>& values)
    {
        out.writeInt(static_cast<int>(values.size()));
        for (const float value : values)
            out.writeFloat(value);
    };

    file.deleteFile();
    juce::FileOutputStream stream(file);
    stream.write(magic, 4);
    stream.writeInt(512);
    stream.writeDouble(44100.0);
    writeRawFloats(stream, {110.0f, 120.0f, 130.0f, 140.0f});
    writeRawFloats(stream, {0.5f, 0.6f, 0.7f, 0.8f});
    stream.writeInt(0);
    stream.writeInt(static_cast<int>(segments.size()));
    for (const auto& segment : segments) {
        stream.writeInt(segment.startFrame);
        stream.writeInt(segment.endFrame);
        stream.writeInt(static_cast<int>(segment.source));
        writeRawFloats(stream, segment.f0Data);
        writeRawFloats(stream, segment.baseF0Data);
        stream.writeFloat(segment.parameterSnapshot.retuneSpeed);
        stream.writeFloat(segment.parameterSnapshot.vibratoDepth);
        stream.writeFloat(segment.parameterSnapshot.vibratoRate);
        stream.writeFloat(segment.parameterSnapshot.pitchDriftScale);
        if (writeAuthoredFlag)
            stream.writeBool(segment.parameterSnapshot.retuneSpeedAuthored);
    }
}

OpenTune::PitchCorrectionSegment makeReturnedSegment(int startFrame, int endFrame,
                                                     float retuneSpeed, bool authored)
{
    OpenTune::PitchCorrectionSegment segment;
    segment.startFrame = startFrame;
    segment.endFrame = endFrame;
    segment.f0Data = {1.0f + static_cast<float>(startFrame), 2.0f + static_cast<float>(startFrame)};
    segment.baseF0Data = {3.0f + static_cast<float>(startFrame), 4.0f + static_cast<float>(startFrame)};
    segment.parameterSnapshot.retuneSpeed = retuneSpeed;
    segment.parameterSnapshot.retuneSpeedAuthored = authored;
    return segment;
}

std::shared_ptr<OpenTune::PitchCurveSnapshot> makeCurveWithSegments(
    const std::vector<OpenTune::PitchCorrectionSegment>& segments)
{
    return std::make_shared<OpenTune::PitchCurveSnapshot>(
        std::vector<float>{110.0f, 120.0f, 130.0f, 140.0f},
        std::vector<float>{0.5f, 0.6f, 0.7f, 0.8f}, segments, 512, 44100.0);
}

// OTC2 载荷：每段多写一�?retuneSpeedAuthored，往返保留授权源�?
void testAuthoredFlagRoundTripsThroughReturn()
{
    const auto directory = makeTempDirectory();
    if (!directory.isDirectory()) { check(false, "temp directory unavailable"); return; }
    const auto session = makeSnapshot(makeCurve());
    check(ExternalEditSession::writeSession(directory, testKey(), session), "session written");

    const auto returned = makeSnapshot(makeCurveWithSegments({
        makeReturnedSegment(0, 2, 0.15f, true),
        makeReturnedSegment(2, 4, 1.0f, false),
    }));
    check(ExternalEditSession::writeReturn(directory, returned), "return written");

    const auto checkResult = ExternalEditSession::checkReturned(directory);
    check(checkResult.result == ExternalCurveCheckResult::Ok, "OTC2 return is Ok");
    if (checkResult.document.pitchCurve == nullptr) { directory.deleteRecursively(); return; }
    const auto& segments = checkResult.document.pitchCurve->getSnapshot()->getCorrectionSegments();
    check(segments.size() == 2, "OTC2 payload keeps both segments");
    if (segments.size() != 2) { directory.deleteRecursively(); return; }
    check(segments[0].parameterSnapshot.retuneSpeed == 0.15f
              && segments[0].parameterSnapshot.retuneSpeedAuthored,
          "OTC2 payload keeps the authored retune value and its source");
    check(segments[1].parameterSnapshot.retuneSpeed == 1.0f
              && !segments[1].parameterSnapshot.retuneSpeedAuthored,
          "OTC2 payload keeps a note-derived segment unmarked");
    directory.deleteRecursively();
}

// 旧外部编辑器返回�?OTC1 载荷没有 retuneSpeedAuthored 位：每段少一位，两个�?
// 的边界与参数必须各就各位，标记读�?false（音符权威）�?
void testLegacyCurvePayloadKeepsFieldOffsets()
{
    const auto directory = makeTempDirectory();
    if (!directory.isDirectory()) { check(false, "temp directory unavailable"); return; }
    check(ExternalEditSession::writeSession(directory, testKey(), makeSnapshot(makeCurve())),
          "session written");
    check(ExternalEditSession::writeReturn(directory, makeSnapshot(makeCurve())),
          "return written");

    writeRawCurve(directory.getChildFile("curve.bin"), "OTC1", {
        makeReturnedSegment(0, 2, 0.15f, false),
        makeReturnedSegment(2, 4, 1.0f, false),
    }, false);

    const auto checkResult = ExternalEditSession::checkReturned(directory);
    check(checkResult.result == ExternalCurveCheckResult::Ok, "legacy OTC1 payload decodes as Ok");
    if (checkResult.document.pitchCurve == nullptr) { directory.deleteRecursively(); return; }
    const auto& segments = checkResult.document.pitchCurve->getSnapshot()->getCorrectionSegments();
    check(segments.size() == 2, "legacy payload keeps both segments");
    if (segments.size() != 2) { directory.deleteRecursively(); return; }
    check(segments[0].startFrame == 0 && segments[0].endFrame == 2
              && segments[1].startFrame == 2 && segments[1].endFrame == 4,
          "legacy payload field offsets stay aligned across segments");
    check(segments[0].parameterSnapshot.retuneSpeed == 0.15f
              && segments[1].parameterSnapshot.retuneSpeed == 1.0f,
          "legacy payload keeps per-segment retune values");
    check(!segments[0].parameterSnapshot.retuneSpeedAuthored
              && !segments[1].parameterSnapshot.retuneSpeedAuthored,
          "legacy payload reads back note authority");
    directory.deleteRecursively();
}

} // namespace

int main()
{
    testPendingWithoutReturn();
    testOkResultRoundTrip();
    testCorruptCurveDetected();
    testCorruptEqRejectsWholeEdit();
    testMalformedReturnedXmlIsPending();
    testAuthoredFlagRoundTripsThroughReturn();
    testLegacyCurvePayloadKeepsFieldOffsets();

    if (failures == 0)
    {
        std::puts("ExternalEditSessionTests: all checks passed.");
        return 0;
    }

    std::fprintf(stderr, "ExternalEditSessionTests: %d check(s) failed.\n", failures);
    return 1;
}
