#pragma once

/**
 * 异步音频加载器
 * 
 * 在后台线程中异步加载音频文件，避免阻塞UI线程。
 * 支持进度回调和完成回调，可通过有效性令牌安全取消。
 */

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <functional>
#include <atomic>
#include <memory>

#include "AudioFormatRegistry.h"
#include "../Utils/AppLogger.h"
#include "../Utils/LocalizationManager.h"

namespace OpenTune {

/**
 * AsyncAudioLoader - 异步音频加载器类
 * 
 * 继承自juce::Thread，在独立线程中执行音频文件加载。
 */
class AsyncAudioLoader : public juce::Thread
{
public:
    /** 解码阶段的失败分类，供调用方映射产品错误（扩展名/声道等产品规则仍由调用方判定）。 */
    enum class LoadFailure
    {
        None,               // 解码成功（或失败原因由 prepare 步骤给出）
        UnsupportedFormat,  // 没有注册的解码器接受该文件
        ReadFailed,         // 解码器接受该文件但读取 PCM 失败
        PrepareRejected     // 解码成功、prepare 步骤拒绝；原因在 prepare 步骤内部分类
    };

    /**
     * LoadResult - 加载结果结构
     */
    struct LoadResult
    {
        bool success;                       // 是否成功（指定 prepare 步骤时，prepare 成功才为 true）
        juce::String errorMessage;          // 错误信息
        juce::AudioBuffer<float> audioBuffer;   // 音频缓冲区（prepare 步骤成功后为空，buffer 已被消费）
        double sampleRate;                  // 采样率
        juce::String sourceFilePath;        // 原始导入文件路径（空字符串表示无文件来源，如 ARA）
        LoadFailure failure = LoadFailure::None;  // 失败分类
    };

    /**
     * 进度回调类型
     * @param progress 进度（0.0-1.0）
     * @param status 状态描述
     */
    using ProgressCallback = std::function<void(float, const juce::String&)>;
    
    /**
     * 完成回调类型
     * @param result 加载结果
     */
    using CompletionCallback = std::function<void(LoadResult)>;

    /**
     * 解码线程上执行的预处理步骤（产品 prepare 的唯一执行位置）。
     * 成功时 buffer 已被消费，加载完成回调不再携带音频数据；
     * 失败时返回 false，errorMessage 为完成回调的错误文案。
     */
    using PrepareCallback = std::function<bool(juce::AudioBuffer<float>&&, double sampleRate,
                                               juce::String& errorMessage)>;

    AsyncAudioLoader() : juce::Thread("AudioLoaderThread") 
    {
        validityToken_ = std::make_shared<std::atomic<bool>>(true);
    }

    ~AsyncAudioLoader() override
    {
        *validityToken_ = false;
        stopThread(2000);
    }

    /**
     * 异步加载音频文件
     * @param file 要加载的文件
     * @param progressCallback 进度回调
     * @param completionCallback 完成回调
     * @param prepareCallback 解码线程上的预处理步骤（为空时完成回调携带原始音频）
     */
    void loadAudioFile(const juce::File& file,
                       ProgressCallback progressCallback,
                       CompletionCallback completionCallback,
                       PrepareCallback prepareCallback = {})
    {
        stopThread(2000);

        language_ = LocalizationManager::getInstance().resolveLanguage();
        fileToLoad_ = file;
        progressCallback_ = progressCallback;
        completionCallback_ = completionCallback;
        prepareCallback_ = std::move(prepareCallback);

        startThread();
    }

    /**
     * 线程执行函数
     */
    void run() override
    {
        updateProgress(0.0f, Loc::get(language_, "Opening file..."));

        juce::AudioFormatManager formatManager;
        AudioFormatRegistry::registerImportFormats(formatManager);

        std::unique_ptr<juce::AudioFormatReader> reader(formatManager.createReaderFor(fileToLoad_));

        if (reader == nullptr)
        {
            const auto fileExt = fileToLoad_.getFileExtension().toLowerCase();
            const auto probe = AudioFormatRegistry::probeFile(fileToLoad_);
            const auto supportedWildcard = probe.wildcardFilter.replaceCharacters("*", "");

            juce::String detail = Loc::get(language_, "Could not open this audio file.\n");
            detail += Loc::get(language_, "File: ") + fileToLoad_.getFileName() + "\n";
            if (fileExt.isNotEmpty())
                detail += Loc::get(language_, "Extension: ") + fileExt + "\n";

            detail += Loc::get(language_, "Exists: ")
                + Loc::get(language_, probe.fileExists ? Loc::Keys::kYes : Loc::Keys::kNo) + "\n";
            if (probe.fileSize >= 0)
                detail += Loc::get(language_, "File size: ") + juce::String(probe.fileSize)
                    + " " + Loc::get(language_, "bytes") + "\n";
            detail += Loc::get(language_, "Stream accessible: ")
                + Loc::get(language_, probe.streamOpened ? Loc::Keys::kYes : Loc::Keys::kNo) + "\n";

            if (supportedWildcard.isNotEmpty())
                detail += Loc::get(language_, "Supported formats: ") + supportedWildcard;
            else
                detail += Loc::get(language_, "No audio decoders are registered in this environment.");

            if (probe.registeredFormats.isNotEmpty())
                detail += "\n" + Loc::get(language_, "Registered decoders: ") + probe.registeredFormats;

            if (probe.containerDiagnostics.isNotEmpty())
                detail += "\n" + Loc::get(language_, "Container diagnostics: ") + probe.containerDiagnostics;

            AppLogger::error("AsyncAudioLoader: failed path=" + fileToLoad_.getFullPathName()
                + " exists=" + juce::String(probe.fileExists ? "true" : "false")
                + " size=" + juce::String(probe.fileSize)
                + " stream=" + juce::String(probe.streamOpened ? "true" : "false")
                + " registeredFormats=" + probe.registeredFormats
                + " wildcard=" + probe.wildcardFilter
                + " container=" + probe.containerDiagnostics
                + " formatProbe=" + probe.formatDiagnostics);

            notifyCompletion({ false, detail, {}, 0.0, {}, LoadFailure::UnsupportedFormat });
            return;
        }

        updateProgress(0.1f, Loc::get(language_, "Reading audio data..."));

        juce::AudioBuffer<float> buffer(static_cast<int>(reader->numChannels),
                                        static_cast<int>(reader->lengthInSamples));

        if (!reader->read(&buffer, 0, static_cast<int>(reader->lengthInSamples), 0, true, true))
        {
            notifyCompletion({ false, Loc::get(language_, "Failed to read audio data. The file may be corrupted or use an unsupported encoding."), {}, 0.0, {}, LoadFailure::ReadFailed });
            return;
        }

        const double sampleRate = reader->sampleRate;
        if (prepareCallback_)
        {
            juce::String prepareError;
            if (!prepareCallback_(std::move(buffer), sampleRate, prepareError))
            {
                notifyCompletion({ false, prepareError, {}, sampleRate, {}, LoadFailure::PrepareRejected });
                return;
            }
            updateProgress(1.0f, Loc::get(language_, "Loading complete"));
            notifyCompletion({ true, {}, {}, sampleRate });
            return;
        }

        updateProgress(1.0f, Loc::get(language_, "Loading complete"));
        notifyCompletion({ true, {}, std::move(buffer), sampleRate });
    }

    /**
     * 取消加载
     */
    void cancelLoad()
    {
        stopThread(2000);
    }

private:
    /**
     * 更新进度（线程安全）
     */
    void updateProgress(float progress, const juce::String& status)
    {
        if (progressCallback_)
        {
            auto token = validityToken_;
            juce::MessageManager::callAsync([token, progress, status, callback = progressCallback_]()
            {
                if (token && *token && callback)
                {
                    callback(progress, status);
                }
            });
        }
    }

    /**
     * 通知完成（线程安全）
     */
    void notifyCompletion(LoadResult result)
    {
        if (completionCallback_)
        {
            auto token = validityToken_;
            juce::MessageManager::callAsync([token, result = std::move(result), callback = completionCallback_]()
            {
                if (token && *token && callback)
                {
                    callback(result);
                }
            });
        }
    }

    juce::File fileToLoad_;                             // 要加载的文件
    ProgressCallback progressCallback_;                 // 进度回调
    CompletionCallback completionCallback_;             // 完成回调
    PrepareCallback prepareCallback_;                   // 解码线程上的预处理步骤
    std::shared_ptr<std::atomic<bool>> validityToken_;  // 有效性令牌（用于安全取消）
    Language language_ = Language::Chinese;
};

} // namespace OpenTune
