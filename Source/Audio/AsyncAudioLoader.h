#pragma once

/**
 * 异步音频加载器
 *
 * 在后台线程中解码音频文件，解码成功后立即在解码线程上执行产品 prepare 步骤，
 * 完成时在消息线程通知结果。可通过有效性令牌安全丢弃过期通知。
 */

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <functional>
#include <atomic>
#include <memory>

#include "AudioFormatRegistry.h"
#include "../Utils/AppLogger.h"

namespace OpenTune {

/**
 * AsyncAudioLoader - 异步音频加载器类
 *
 * 继承自 juce::Thread，在独立线程中执行解码与 prepare。
 */
class AsyncAudioLoader : public juce::Thread
{
public:
    /** 加载阶段的失败分类，供调用方映射产品错误。 */
    enum class LoadFailure
    {
        None,               // prepare 步骤成功
        UnsupportedFormat,  // 没有注册的解码器接受该文件
        ReadFailed,         // 解码器接受该文件但读取 PCM 失败
        PrepareRejected     // 解码成功、prepare 步骤拒绝
    };

    struct LoadResult
    {
        bool success;
        LoadFailure failure = LoadFailure::None;
    };

    using CompletionCallback = std::function<void(LoadResult)>;

    /**
     * 解码线程上执行的预处理步骤（产品 prepare 的唯一执行位置）。
     * 成功时 buffer 已被消费；失败时返回 false。
     */
    using PrepareCallback = std::function<bool(juce::AudioBuffer<float>&&, double sampleRate)>;

    AsyncAudioLoader() : juce::Thread("AudioLoaderThread")
    {
        validityToken_ = std::make_shared<std::atomic<bool>>(true);
    }

    ~AsyncAudioLoader() override
    {
        *validityToken_ = false;
        stopThread(2000);
    }

    void loadAudioFile(const juce::File& file,
                       CompletionCallback completionCallback,
                       PrepareCallback prepareCallback)
    {
        stopThread(2000);

        fileToLoad_ = file;
        completionCallback_ = std::move(completionCallback);
        prepareCallback_ = std::move(prepareCallback);

        startThread();
    }

    void run() override
    {
        juce::AudioFormatManager formatManager;
        AudioFormatRegistry::registerImportFormats(formatManager);

        std::unique_ptr<juce::AudioFormatReader> reader(formatManager.createReaderFor(fileToLoad_));

        if (reader == nullptr)
        {
            const auto probe = AudioFormatRegistry::probeFile(fileToLoad_);
            AppLogger::error("AsyncAudioLoader: failed path=" + fileToLoad_.getFullPathName()
                + " exists=" + juce::String(probe.fileExists ? "true" : "false")
                + " size=" + juce::String(probe.fileSize)
                + " stream=" + juce::String(probe.streamOpened ? "true" : "false")
                + " registeredFormats=" + probe.registeredFormats
                + " wildcard=" + probe.wildcardFilter
                + " container=" + probe.containerDiagnostics
                + " formatProbe=" + probe.formatDiagnostics);

            notifyCompletion({ false, LoadFailure::UnsupportedFormat });
            return;
        }

        juce::AudioBuffer<float> buffer(static_cast<int>(reader->numChannels),
                                        static_cast<int>(reader->lengthInSamples));

        if (!reader->read(&buffer, 0, static_cast<int>(reader->lengthInSamples), 0, true, true))
        {
            notifyCompletion({ false, LoadFailure::ReadFailed });
            return;
        }

        const double sampleRate = reader->sampleRate;
        if (!prepareCallback_(std::move(buffer), sampleRate))
        {
            notifyCompletion({ false, LoadFailure::PrepareRejected });
            return;
        }

        notifyCompletion({ true, LoadFailure::None });
    }

private:
    void notifyCompletion(LoadResult result)
    {
        auto token = validityToken_;
        juce::MessageManager::callAsync([token, result, callback = completionCallback_]()
        {
            if (token && *token && callback)
                callback(result);
        });
    }

    juce::File fileToLoad_;                             // 要加载的文件
    CompletionCallback completionCallback_;             // 完成回调
    PrepareCallback prepareCallback_;                   // 解码线程上的预处理步骤
    std::shared_ptr<std::atomic<bool>> validityToken_;  // 有效性令牌（用于安全丢弃过期通知）
};

} // namespace OpenTune
