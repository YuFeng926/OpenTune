/**
 * 工程会话控制器（ProjectSession）
 *
 * 负责 Standalone 模式下工程生命周期管理：Open / Save / Save As / 未保存修改弹窗。
 * 持有当前工程路径、脏标记、工程快照抓取/应用的协调逻辑。
 *
 * 设计原则：
 *   - 只管理文件级别的生命周期，不触碰 UI 组件（UI 由 PluginEditor 处理）
 *   - 脏标记由外部通过 markDirty() / clearDirty() 设置
 *   - 媒体复制在 Save/Save As 时自动执行
 *   - 使用 Result<void> 统一成功/失败语义
 *
 * 依赖：
 *   - ProjectModel: 数据模型
 *   - ProjectPersistence: 序列化/反序列化
 *   - OpenTuneAudioProcessor: 运行时 shell（抓取/应用状态）
 *   - AppPreferences: 最近工程列表持久化
 */

#pragma once

#include <map>
#include <juce_core/juce_core.h>

#include <memory>

#include "../PluginProcessor.h"
#include "ProjectModel.h"
#include "Error.h"
#include "LocalizationManager.h"

namespace OpenTune {

class AppPreferences;

class ProjectSession {
public:
    // ============================================================================
    // 媒体目录
    // ============================================================================

    // ============================================================================
    // 构造
    // ============================================================================

    explicit ProjectSession(OpenTuneAudioProcessor& processor, AppPreferences& appPreferences);
    ~ProjectSession();

    ProjectSession(const ProjectSession&) = delete;
    ProjectSession& operator=(const ProjectSession&) = delete;

    // ============================================================================
    // 路径查询
    // ============================================================================

    /** 当前是否有关联的工程文件路径 */
    bool hasProjectPath() const noexcept;

    /** 获取当前工程文件路径（可能为空 File） */
    const juce::File& getCurrentProjectFile() const noexcept;

    /** 获取当前工程名（无路径时返回 "Untitled"） */
    juce::String getProjectName() const;

    // ============================================================================
    // 脏状态
    // ============================================================================

    /** 当前工程是否有未保存修改 */
    bool isDirty() const noexcept;

    /** 标记工程为已修改 */
    void markDirty();

    /** 清除脏标记（保存成功后调用） */
    void clearDirty();

    // ============================================================================
    // 两阶段工程 I/O
    // ============================================================================

    /**
     * 保存工作单元。
     * prepareSave(targetFile) 在消息线程构造此结构（captureSnapshot + 目标路径）；
     * executeSaveToFile() 在后台线程消费此结构（纯文件 I/O）。
     */
    struct SaveTask {
        ProjectSnapshot snapshot;
        juce::File targetFile;
        juce::File mediaDirectory;
        Language language = Language::Chinese;
        enum class Mode { Save, Copy } mode = Mode::Save;
        uint64_t dirtyGeneration = 0;
    };

    /** 原子写的两种提交策略：Replace 覆盖已存在的目标，NoReplace 在目标已存在时失败（目标保持原样）。 */
    enum class SavePolicy { Replace, NoReplace };

    /** 在消息线程调用：捕获目标文件快照。返回的 SaveTask 供后台线程使用。 */
    SaveTask prepareSave(const juce::File& targetFile, SaveTask::Mode mode = SaveTask::Mode::Save);

    /** 保存写入成功后在消息线程提交工程状态；Copy 只写文件，不改变当前工程。 */
    void commitSave(const juce::File& file, SaveTask::Mode mode, uint64_t snapshotGeneration);

    /**
     * 在后台线程调用：纯文件 I/O，也是工程保存的唯一原子写入口。
     * 复制媒体文件，把 .otproj 写进目标目录内的临时文件，再按 policy 提交（同目录改名/硬链接，
     * 失败时目标文件保持原样）。不碰任何 ProjectSession 内部状态。
     */
    static Result<void> executeSaveToFile(SaveTask& task, SavePolicy policy);

    struct PreparedProjectSource {
        uint64_t sourceId{0};
        juce::String displayName;
        juce::String sourceFilePath;
        std::shared_ptr<juce::AudioBuffer<float>> audioBuffer;
        double sampleRate{0.0};
        OpenTuneAudioProcessor::PreparedImport preparedImport;
        bool importPrepared{false};
    };

    /** 工程引用的一个媒体文件没有装进工程：路径上没有文件（missing），或文件存在但读不出。 */
    struct SkippedMedia {
        juce::String path;
        bool missing = false;
    };

    struct PreparedOpen {
        ProjectSnapshot snapshot;
        juce::File projectFile;
        std::vector<PreparedProjectSource> sources;
        /** 读取阶段没装进来的媒体（提交时 prepareImport 拒绝的源会追加进来）。 */
        std::vector<SkippedMedia> skippedMedia;
        Language language = Language::Chinese;
    };

    /** 打开提交后报告的媒体事实：owner 一次给出，调用方只搬运字段。 */
    struct OpenedProjectFacts {
        std::vector<SkippedMedia> skippedMedia;
    };

    /** 在后台线程读取工程文件和媒体；运行时 import 准备在消息线程提交时执行。 */
    static Result<PreparedOpen> prepareOpen(const juce::File& file, Language language);

    struct OpenCommitPolicy {
        uint64_t dirtyGeneration{0};
        bool wasDirty{false};
        bool discardUnsaved{false};
    };

    /** 在开始异步打开时的消息线程捕获，用于保留读取期间产生的新编辑。 */
    OpenCommitPolicy captureOpenCommitPolicy(bool discardUnsaved) const noexcept;

    /** 在消息线程一次性提交已读取的工程数据，并在结果里报告没装进来的媒体。 */
    Result<OpenedProjectFacts> commitPreparedOpen(PreparedOpen&& preparedOpen, const OpenCommitPolicy& policy);

    /** 从当前运行时状态抓取完整工程快照 */
    ProjectSnapshot captureSnapshot(SaveTask::Mode mode = SaveTask::Mode::Save) const;

    // ============================================================================
    // 最近工程列表管理
    // ============================================================================

    /** 将工程路径推到最近工程列表顶部（MRU 去重、裁剪） */
    void pushRecentProject(const juce::File& file);

    /** 获取最近工程路径列表 */
    std::vector<juce::File> getRecentProjects() const;

private:
    struct UnloadedReferences {
        std::vector<ProjectSourceEntry> sources;
        std::vector<ProjectContentEntry> contents;
        std::map<int, std::vector<ProjectPlacementEntry>> placements;
    } unloaded_;

    // ============================================================================
    // 媒体辅助
    // ============================================================================

    /** 复制所有引用媒体到指定媒体目录（静态，纯文件 I/O） */
    static Result<void> copyMediaToProjectDirectory(ProjectSnapshot& snapshot,
                                                     const juce::File& mediaDir,
                                                     Language language);

    /** 生成媒体文件的稳定目标文件名 */
    static juce::String generateMediaFileName(const ProjectSourceEntry& source, uint64_t hash);

    // ============================================================================
    // 成员
    // ============================================================================

    OpenTuneAudioProcessor& processorRef_;
    AppPreferences& appPreferencesRef_;
    juce::File currentProjectFile_;
    bool dirty_{false};
    uint64_t dirtyGeneration_{0};

    // 固化工程身份（首次保存生成，后续复用）
    mutable juce::String cachedProjectId_;
    mutable juce::String cachedCreatedAt_;
};

} // namespace OpenTune
