#pragma once

#include "PluginProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace OpenTune::TestSupport {

// 处理器级测试夹具：JUCE GUI 初始化必须先于 processor 构造（processor 的成员会
// 触碰消息线程对象），播放参数固定 44100 Hz / 512 帧。
// visibleTracks 可选：>0 时设置可见轨道数，默认 0 表示不设置。
struct ProcessorFixture
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    OpenTuneAudioProcessor processor;

    explicit ProcessorFixture(int visibleTracks = 0)
    {
        processor.prepareToPlay(44100.0, 512);
        if (visibleTracks > 0)
            processor.getStandaloneArrangement()->setVisibleTrackCount(visibleTracks);
    }
};

} // namespace OpenTune::TestSupport
