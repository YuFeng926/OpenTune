/**
 * Standalone 编曲视图数据模型（StandaloneArrangement）
 *
 * 管理 Standalone 模式下的多轨时间轴：Track、Placement 与播放快照。
 * 每个 Placement 引用一个 Content，并在时间轴上确定起始位置和时长。
 * 本类不持有音频数据本身——音频编辑内容由 content owner 管理。
 *
 * 线程安全：stateLock_ (ReadWriteLock) 保护所有 Track/Placement 状态；
 *          PlaybackSnapshot 由 RealtimeSnapshot 无锁发布并由控制线程回收。
 * 音频线程通过 loadPlaybackSnapshot() 获取不可变快照的短期借用，不持有拥有型句柄。
 */
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include <juce_core/juce_core.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "Content/ContentKey.h"
#include "Content/StandaloneClipContent.h"
#include "Render/PlaybackReadSource.h"
#include "Utils/LocalizationManager.h"
#include "Utils/PlaybackSampleGeometry.h"
#include "Utils/RealtimeSnapshot.h"
#include "Utils/TrackConstants.h"

namespace OpenTune {

class ContentRenderService;

class StandaloneArrangement {
public:
    static constexpr int kTrackCount = MaxTracks;
    using TrackIdentity = uint64_t;

    // 时间轴上的一个片段摆放，引用 ContentKey 标识的内容域
    struct Placement {
        uint64_t placementId{0};
        ContentKey contentKey;                  // 域内容标识（StandaloneClip 路径），替代 contentId
        double timelineStartSeconds{0.0};
        double durationSeconds{0.0};
        float gain{1.0f};
        double fadeInDuration{0.0};
        double fadeOutDuration{0.0};
        double clipInSeconds{0.0};          // Trim start offset in source content (0 = start from beginning)
        juce::String name;
        bool isRetired{false};
        // 排列写入（插入、移动、trim 几何变化、removeTrackAndShift 移位）时由 arrangement 重新赋值；
        // gain、fade、retire/revive 不改变它。Control 的 placement 几何 token 只编码该值。
        uint64_t geometryRevision{0};


        bool isValid() const noexcept
        {
            return placementId != 0 && contentKey.isValid() && durationSeconds > 0.0;
        }

        double timelineEndSeconds() const noexcept
        {
            return timelineStartSeconds + durationSeconds;
        }

    };

    // 单条轨道：包含 Placement 列表、选择状态、混音参数
    struct Track {
        TrackIdentity identity{0};
        std::vector<Placement> placements;
        uint64_t selectedPlacementId{0};
        bool isMuted{false};
        bool isSolo{false};
        float volume{1.0f};
        juce::String name;
        juce::Colour colour;
        std::atomic<float> currentRmsDb{-100.0f};
    };

    struct PlacementSelectionKey {
        int trackId = -1;
        uint64_t placementId = 0;
        TrackIdentity trackIdentity = 0;

        bool operator<(const PlacementSelectionKey& other) const noexcept
        {
            return trackId != other.trackId ? trackId < other.trackId : placementId < other.placementId;
        }

        bool operator==(const PlacementSelectionKey& other) const noexcept
        {
            return trackId == other.trackId && placementId == other.placementId;
        }
    };

    struct SelectionState {
        int activeTrackId = 0;
        TrackIdentity activeTrackIdentity = 0;
        std::array<uint64_t, kTrackCount> selectedPlacementIds{};
        std::array<TrackIdentity, kTrackCount> selectedTrackIdentities{};
        std::set<PlacementSelectionKey> placements;
    };

    // 音频线程消费的放置几何投影。source/geometry 在内容发布或编排几何变化时冻结，
    // 音频线程只做整数区间求交与地址平移，不再从秒重建读取坐标。
    // 增益、淡入淡出属于混音参数（PlaybackPlacementMix），不进入几何快照。
    struct PlaybackPlacement {
        ContentKey contentKey;
        double timelineStartSeconds{0.0};
        double durationSeconds{0.0};
        double clipInSeconds{0.0};

        // 冻结的播放源视图；未配置 ContentRenderService 时保持空视图。
        PlaybackReadSource source;
        // 按播放率冻结的固定映射 (H, D, A, Z)。
        PlaybackSampleGeometry::Placement sampleGeometry;
        // tauForward(clipIn)：自动化求值的内容本地输出时间锚点。
        double outputAnchorSeconds{0.0};

        bool hasPlayableSource() const noexcept
        {
            return source.hasAudio()
                && source.contentSnapshot != nullptr
                && source.contentSnapshot->timeGrid != nullptr;
        }

        bool hasPlayableView() const noexcept
        {
            return sampleGeometry.playbackRate > 0.0 && hasPlayableSource();
        }
    };

    // 放置的混音参数；与所属轨道几何 placements 按索引一一对应。
    struct PlaybackPlacementMix {
        float gain{1.0f};
        double fadeInDuration{0.0};
        double fadeOutDuration{0.0};
    };

    // 冻结的播放几何（不可变），由混音快照共享；只在来源、位置或时间网格变化时重建。
    struct PlaybackGeometry {
        std::array<std::vector<PlaybackPlacement>, kTrackCount> tracks;
        // 与 tracks 同序的源 placements 下标（几何与混音共同过滤 isRetired 的唯一边）。
        // 只在 publishPlaybackGeometryLocked 的同一次写循环写入，可由 tracks 源状态重建。
        std::array<std::vector<std::size_t>, kTrackCount> sourcePlacementIndices;
    };

    // 音频线程消费的轨道混音快照（不可变）
    struct PlaybackTrack {
        bool isMuted{false};
        bool isSolo{false};
        float volume{1.0f};
        std::vector<PlaybackPlacementMix> placements;
    };

    // 完整的播放快照，由音频线程通过 loadPlaybackSnapshot() 获取。
    // 几何部分只在来源/位置/时间网格变化时更新；增益、静音、音量只发布新的 tracks。
    struct PlaybackSnapshot {
        uint64_t epoch{0};
        bool anySoloed{false};
        std::shared_ptr<const PlaybackGeometry> geometry;
        std::array<PlaybackTrack, kTrackCount> tracks;
    };

    using PlaybackSnapshotRead = RealtimeSnapshot<PlaybackSnapshot>::Read;

    StandaloneArrangement();
    ~StandaloneArrangement();

    StandaloneArrangement(const StandaloneArrangement&) = delete;
    StandaloneArrangement& operator=(const StandaloneArrangement&) = delete;

    PlaybackSnapshotRead loadPlaybackSnapshot() const;
    void collectPlaybackSnapshots();

    // 在给定采样率上建立一批放置的固定映射 (H, D, A, Z)。
    // 每个放置先按权威 P/E/clipIn 独立投影，再按实际读取域端点把连续
    // 切片接到真正的前驱上并继承同一个 D。实时发布与导出共用此逻辑。
    static void buildPlaybackGeometry(std::vector<PlaybackPlacement>& placements,
                                      double sampleRate);

    // 播放准备：绑定 ContentRenderService 与当前设备播放率并重建冻结视图。
    void configurePlaybackSources(ContentRenderService* renderService, double playbackSampleRate);
    // 内容发布（republish/TimeGrid/渲染请求）后重建冻结的来源视图与几何。
    void refreshPlaybackSnapshot();

    void setLanguage(Language language);

    int getNumTracks() const noexcept { return kTrackCount; }
    TrackIdentity getTrackIdentity(int trackId) const;
    int findTrackIndexByIdentity(TrackIdentity identity) const;

    int getActiveTrackId() const;
    bool setActiveTrack(int trackId);

    bool setTrackMuted(int trackId, bool muted);
    bool isTrackMuted(int trackId) const;
    bool setTrackSolo(int trackId, bool solo);
    bool isTrackSolo(int trackId) const;
    bool setTrackVolume(int trackId, double volume);
    float getTrackVolume(int trackId) const;
    // 删除轨道并将后续轨道上移填补空位，清空最后一个可见槽位
    // visibleCount: 当前可见轨道数（调用方负责之后减少 visibleTrackCount）
    bool removeTrackAndShift(int trackId, int visibleCount);

    bool setTrackColour(int trackId, juce::Colour colour);
    juce::Colour getTrackColour(int trackId) const;

    // 当前会话里用户可见的轨道头数量。播放不消费该值，只用于工程恢复。
    void setVisibleTrackCount(int count);
    int getVisibleTrackCount() const;

    // 排列世界版本：arrangement 是唯一所有者（编辑器、项目加载都经它写入）。
    // structureRevision 覆盖每个 placement 的全部排列字段与 retire/revive；
    // trackStateRevision 覆盖轨道 mute/solo/volume/colour/可见轨道数。
    uint64_t getStructureRevision() const;
    uint64_t getTrackStateRevision() const;
    float getTrackRmsDb(int trackId) const;
    bool setTrackRmsDb(int trackId, float rmsDb);

    int getNumPlacements(int trackId) const;
    uint64_t getPlacementId(int trackId, int placementIndex) const;
    int findPlacementIndexById(int trackId, uint64_t placementId) const;
    bool getPlacementByIndex(int trackId, int placementIndex, Placement& out) const;
    bool getPlacementById(int trackId, uint64_t placementId, Placement& out) const;
    uint64_t getSelectedPlacementId(int trackId) const;
    int getSelectedPlacementIndex(int trackId) const;
    bool selectPlacement(int trackId, uint64_t placementId);
    bool setSelectedPlacementIndex(int trackId, int placementIndex);
    std::set<PlacementSelectionKey> getSelectedPlacements() const;
    SelectionState getSelectionState() const;
    bool setSelectionState(const SelectionState& state);
    void clear();
    void reservePlacementId(uint64_t id);

    bool insertPlacement(int trackId, Placement& placement);
    /** Inserts at a zero-based index in the active (non-retired) placement sequence. */
    bool insertPlacement(int trackId, int insertIndex, Placement& placement);
    bool insertPlacements(int trackId, std::vector<Placement>& placements);
    bool deletePlacementById(int trackId, uint64_t placementId, Placement* deletedOut = nullptr, int* deletedIndexOut = nullptr);
    struct PlacementMove {
        int sourceTrackId = -1;
        int targetTrackId = -1;
        uint64_t placementId = 0;
        double newTimelineStartSeconds = 0.0;
    };

    enum class PlacementMoveResult { Applied, Unchanged, Rejected };
    PlacementMoveResult applyPlacementMoves(const std::vector<PlacementMove>& moves);
    bool setPlacementGain(int trackId, uint64_t placementId, float gain);
    bool setPlacementTrim(int trackId, uint64_t placementId, double clipInSeconds, double durationSeconds);
    bool setPlacementFade(int trackId, uint64_t placementId, double fadeInDuration, double fadeOutDuration);
    // 一次写锁内完成 trim + timelineStart 更新，只发布一次快照
    bool setPlacementTrimAndTimelineStart(int trackId, uint64_t placementId,
                                          double clipInSeconds, double durationSeconds,
                                          double timelineStartSeconds);
    bool setPlacementTrimState(int trackId, uint64_t placementId,
                               double clipInSeconds, double durationSeconds, double timelineStartSeconds,
                               double fadeInDuration, double fadeOutDuration);

    // 软删除/恢复接口，供 UndoAction 和垃圾回收使用
    bool retirePlacement(int trackId, uint64_t placementId);
    bool revivePlacement(int trackId, uint64_t placementId);
    bool referencesContentAnyState(ContentKey contentKey) const;
    bool referencesContentActive(ContentKey contentKey) const;

    // 已 retire 的 Placement 信息，用于垃圾回收判断
    struct RetiredPlacementEntry {
        int trackId;
        TrackIdentity trackIdentity;
        uint64_t placementId;
        ContentKey contentKey;
    };
    std::vector<RetiredPlacementEntry> getRetiredPlacements() const;

private:
    juce::String defaultTrackName(int trackId) const;
    static bool isDefaultTrackName(const juce::String& name, int trackId);

    static bool isValidTrackId(int trackId) noexcept;
    static int selectIndexAfterErase(int currentSelectedIndex, int erasedIndex, int remainingCount);
    bool placementIdExistsUnlocked(uint64_t placementId) const;
    int findPlacementIndexUnlocked(int trackId, uint64_t placementId) const;
    void refreshSelectedPlacementUnlocked(int trackId, int preferredIndex);
    void publishPlaybackGeometryLocked();
    void publishPlaybackMixLocked();
    void bumpTrackStateLocked() noexcept { ++trackStateRevision_; }
    uint64_t assignGeometryRevisionLocked() noexcept { return nextGeometryRevision_++; }

    mutable juce::ReadWriteLock stateLock_;
    std::array<Track, kTrackCount> tracks_;
    std::set<PlacementSelectionKey> selectedPlacements_;
    Language language_ = Language::Chinese;
    int activeTrackId_{0};
    int visibleTrackCount_{kDefaultVisibleTracks};
    uint64_t nextPlaybackEpoch_{1};
    uint64_t nextPlacementId_{1};
    TrackIdentity nextTrackIdentity_{1};
    uint64_t structureRevision_{0};
    uint64_t trackStateRevision_{0};
    uint64_t nextGeometryRevision_{1};

    RealtimeSnapshot<PlaybackSnapshot> playbackSnapshot_;
    std::shared_ptr<const PlaybackGeometry> playbackGeometry_;

    // Playback source provider configured at prepareToPlay. Frozen source views
    // and sample geometry are captured into the published snapshot on every
    // arrangement or content publication; the audio thread reads them lock-free.
    ContentRenderService* playbackSourceService_{nullptr};
    double playbackSampleRate_{0.0};
};


} // namespace OpenTune
