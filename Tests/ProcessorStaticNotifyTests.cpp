// Tests/ProcessorStaticNotifyTests.cpp
//
// 波次 5（静态同步与预热）的纯处理器测试：OpenTuneAudioProcessor 的
// BPM / 拍号 setter 在规范值真正改变后发一次合并通知；同值写、非法拍号
// 不通知。工程恢复绕过编辑器直接写处理器，同样经由该通知到达视图。
//
// 不实例化编辑器、不起音频设备；通知是异步合并的，用消息循环推进，
// 不用 sleep 轮询。

#include "PluginProcessor.h"

#include <cstdio>
#include <memory>

namespace {

int checks = 0;
int failures = 0;

void expect(bool condition, const char* what)
{
    ++checks;
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", what);
        ++failures;
    }
}

class RecordingListener final : public juce::ChangeListener
{
public:
    explicit RecordingListener(const OpenTune::OpenTuneAudioProcessor& processor)
        : processor_(processor)
    {
    }

    void changeListenerCallback(juce::ChangeBroadcaster*) override
    {
        ++count;
        lastBpm = processor_.getBpm();
        lastNumerator = processor_.getTimeSigNumerator();
        lastDenominator = processor_.getTimeSigDenominator();
    }

    const OpenTune::OpenTuneAudioProcessor& processor_;
    int count{0};
    double lastBpm{0.0};
    int lastNumerator{0};
    int lastDenominator{0};
};

void drainMessages()
{
    juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
}

} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    OpenTune::OpenTuneAudioProcessor processor;
    auto listener = std::make_unique<RecordingListener>(processor);
    processor.addChangeListener(listener.get());

    // 1. 首次写 BPM：恰好一次通知，规范值可见。
    processor.setBpm(140.0);
    drainMessages();
    expect(listener->count == 1, "setBpm(140) notifies exactly once");
    expect(processor.getBpm() == 140.0, "setBpm(140) commits 140.0");

    // 2. 同值写：不通知。
    processor.setBpm(140.0);
    drainMessages();
    expect(listener->count == 1, "same-value setBpm does not notify");

    // 3. 越界钳制：钳到 1.0，恰好一次通知。
    processor.setBpm(0.5);
    drainMessages();
    expect(listener->count == 2, "setBpm(0.5) notifies exactly once");
    expect(processor.getBpm() == 1.0, "setBpm(0.5) clamps to 1.0");

    // 4. 首次写拍号：恰好一次通知，读回 (3,4)。
    for (int denominator : {1, 2, 4, 8, 16, 32, 64}) {
        expect(processor.isValidTimeSignature(1, denominator), "accepts minimum numerator");
        expect(processor.isValidTimeSignature(64, denominator), "accepts maximum numerator");
    }
    expect(processor.setTimeSignature(3, 4), "setTimeSignature(3,4) succeeds");
    drainMessages();
    expect(listener->count == 3, "setTimeSignature(3,4) notifies exactly once");
    expect(processor.getTimeSigNumerator() == 3 && processor.getTimeSigDenominator() == 4,
           "setTimeSignature(3,4) commits (3,4)");

    // 5. 同值写：不通知。
    expect(processor.setTimeSignature(3, 4), "same-value setTimeSignature succeeds");
    drainMessages();
    expect(listener->count == 3, "same-value setTimeSignature does not notify");

    // 6. 非法拍号：拒绝整对，不修改状态，不通知。
    const auto expectRejected = [&](int numerator, int denominator) {
        expect(!processor.isValidTimeSignature(numerator, denominator), "invalid time signature fails validation");
        expect(!processor.setTimeSignature(numerator, denominator), "invalid time signature is rejected");
        expect(processor.getTimeSigNumerator() == 3 && processor.getTimeSigDenominator() == 4,
               "invalid time signature keeps (3,4)");
    };
    for (int denominator : {0, 3, 5, 128})
        expectRejected(5, denominator);
    expectRejected(0, 4);
    expectRejected(65, 4);
    drainMessages();
    expect(listener->count == 3, "invalid time signatures do not notify");

    // 7. 两次写在同一消息循环推进内：ChangeBroadcaster 合并为一次通知。
    processor.setBpm(90.0);
    processor.setTimeSignature(6, 8);
    drainMessages();
    expect(listener->count == 4, "coalesced BPM+time signature writes notify once");
    expect(processor.getBpm() == 90.0
               && processor.getTimeSigNumerator() == 6
               && processor.getTimeSigDenominator() == 8,
           "coalesced writes commit (90.0,6,8)");

    // 8. 工程恢复语义：直接写处理器，监听器读到的最新值就是这两次写入。
    processor.setBpm(128.0);
    processor.setTimeSignature(7, 8);
    drainMessages();
    expect(listener->count == 5, "project-recovery writes notify once");
    expect(listener->lastBpm == 128.0
               && listener->lastNumerator == 7
               && listener->lastDenominator == 8,
           "project-recovery values reach the listener");

    // 9. 无监听者时写入不崩。
    processor.removeChangeListener(listener.get());
    listener.reset();
    processor.setBpm(133.0);
    processor.setTimeSignature(9, 8);
    drainMessages();
    expect(processor.getBpm() == 133.0
               && processor.getTimeSigNumerator() == 9
               && processor.getTimeSigDenominator() == 8,
           "writes without listeners commit");

    // 10. 编辑器离散置脏通道（A2/F1）：多个事件在同一心跳合并、一次消费归零。
    using EditorDiscrete = OpenTune::OpenTuneAudioProcessor::EditorDiscrete;
    const auto bit = [](EditorDiscrete state) { return static_cast<std::uint32_t>(state); };
    processor.markEditorDiscreteDirty(EditorDiscrete::RenderWork);
    processor.markEditorDiscreteDirty(EditorDiscrete::Analysis);
    processor.markEditorDiscreteDirty(EditorDiscrete::RenderWork);
    const std::uint32_t coalesced = processor.consumeEditorDiscreteDirty();
    expect((coalesced & bit(EditorDiscrete::RenderWork)) != 0,
           "render work event sets RenderWork bit");
    expect((coalesced & bit(EditorDiscrete::Analysis)) != 0,
           "analysis event sets Analysis bit");
    expect(processor.consumeEditorDiscreteDirty() == 0,
           "one heartbeat consumes the mask exactly once");

    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s) out of %d checks\n", failures, checks);
        return 1;
    }
    std::printf("ProcessorStaticNotifyTests OK (%d checks)\n", checks);
    return 0;
}
