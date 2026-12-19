/**
 * 音频源存储（SourceStore）
 *
 * 管理原始音频源的身份与生命周期。每个 Source 只保存显示名、文件路径与
 * 采样率等身份/元数据，不持有音频 PCM；编辑后的结果由 content owner 管理。
 *
 * 线程安全：内部使用 ReadWriteLock，读写均可跨线程调用。
 * 生命周期：retire 标记软删除，垃圾回收在确认无引用后物理删除。
 */
#pragma once

#include <juce_core/juce_core.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <vector>

namespace OpenTune {

class SourceStore {
public:
    struct CreateSourceRequest {
        juce::String displayName;
        juce::String sourceFilePath;  // 原始导入文件路径（空字符串表示无文件来源）
        double sampleRate{0.0};
    };

    struct SourceSnapshot {
        uint64_t sourceId{0};
        juce::String displayName;
        juce::String sourceFilePath;  // 原始导入文件路径
        double sampleRate{0.0};
    };

    SourceStore();
    ~SourceStore();

    SourceStore(const SourceStore&) = delete;
    SourceStore& operator=(const SourceStore&) = delete;

    uint64_t createSource(CreateSourceRequest request, uint64_t forcedSourceId = 0); // 创建新 Source 并返回分配的 sourceId；forcedSourceId 非零时使用指定 ID（用于工程恢复）
    void clear(); // 清空所有 Source（含已 retire 的）
    void reserveSourceId(uint64_t id);
    bool deleteSource(uint64_t sourceId); // 物理删除指定 Source
    bool containsSource(uint64_t sourceId) const;        // active only
    bool getSnapshot(uint64_t sourceId, SourceSnapshot& out) const; // 获取指定 Source 的只读快照

    /** 获取所有 active source 的 ID 列表（用于工程保存等需要枚举的场景） */
    std::vector<uint64_t> getAllActiveSourceIds() const;

    // 软删除与物理回收接口，供垃圾回收使用
    bool retireSource(uint64_t id);
    bool physicallyDeleteIfReclaimable(uint64_t id);
    std::vector<uint64_t> getRetiredSourceIds() const;

private:
    // 内部存储条目
    struct SourceEntry {
        uint64_t sourceId{0};
        juce::String displayName;
        juce::String sourceFilePath;  // 原始导入文件路径
        double sampleRate{0.0};
        bool isRetired_{false};
    };

    juce::ReadWriteLock lock_;
    std::map<uint64_t, SourceEntry> sources_;
    std::atomic<uint64_t> nextSourceId_{1};
};

} // namespace OpenTune
