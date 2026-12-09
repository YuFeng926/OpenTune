#pragma once

#include "PluginProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace OpenTune::TestSupport {

// 处理器级测试夹具：JUCE GUI 初始化必须先于 processor 构造（processor 的成员会
// 触碰消息线程对象），播放参数固定 44100 Hz / 512 帧。
struct ProcessorFixture
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    OpenTuneAudioProcessor processor;

    ProcessorFixture()
    {
        processor.prepareToPlay(44100.0, 512);
    }
};

} // namespace OpenTune::TestSupport
