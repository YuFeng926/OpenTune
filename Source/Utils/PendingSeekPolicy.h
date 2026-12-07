#pragma once

namespace OpenTune {

// 时间轴手势落点的归属：停播态归插件自己的编辑光标，播放态归宿主走带。
//
// ARA 只把 requestSetPlaybackPosition 当请求，宿主可以忽略或延迟执行，真实状态由
// companion API 回报（ThirdParty/ARA_SDK-*/ARA_API/ARAInterface.h:2156-2161、
// 2184-2187）。所以这里不判定“请求是否被接受”，也不计时：宿主已经在播，或宿主在
// 停播中自己移动了位置，画面当帧交回宿主绝对秒；否则继续画手势落点。
struct PendingSeekPolicy
{
    // 一次宿主走带观测。判据与当帧绘制共用这一份读数，确认帧不会画判据之前预读的位置。
    struct HostObservation
    {
        double canonicalTimeSeconds = 0.0;
        bool isPlaying = false;
    };

    struct Input
    {
        HostObservation host;
        double pendingTimeSeconds = -1.0;
        double hostTimeAtGestureSeconds = 0.0;
    };

    struct Decision
    {
        bool clearPending = false;
        // 本帧绘制的绝对秒：交还宿主时用观测值，保持时用手势落点。
        double paintSeconds = 0.0;
    };

    static Decision evaluate(const Input& in) noexcept
    {
        Decision decision;
        if (!(in.pendingTimeSeconds >= 0.0))
            return decision;

        // 播放态：宿主走带是唯一权威，手势落点立即失效。
        if (in.host.isPlaying)
        {
            decision.clearPending = true;
            decision.paintSeconds = in.host.canonicalTimeSeconds;
            return decision;
        }

        // 停播态：宿主位置相对手势时刻变了，说明宿主自己到位或另行定位，跟随宿主。
        if (in.host.canonicalTimeSeconds != in.hostTimeAtGestureSeconds)
        {
            decision.clearPending = true;
            decision.paintSeconds = in.host.canonicalTimeSeconds;
            return decision;
        }

        decision.paintSeconds = in.pendingTimeSeconds;
        return decision;
    }
};

} // namespace OpenTune
