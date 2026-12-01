#pragma once

#include <cstdint>

namespace OpenTune {

// Where the plugin draws its edit playhead after a timeline gesture.
//
// The gesture always moves the in-plugin playhead so pitch editing can
// continue. A host that accepts the seek is followed once its transport
// arrives. A host that cannot move keeps the edit cursor until the DAW
// playhead itself moves somewhere else.
struct PendingSeekPolicy
{
    static constexpr double matchToleranceSeconds = 0.05;
    static constexpr double holdDeadlineSeconds = 0.85;

    // One read of the host transport: the same observation feeds both the
    // decision and the frame's absolute seconds, so a confirmation frame can
    // never paint a projection that was read before the observation.
    struct HostObservation
    {
        double canonicalTimeSeconds = 0.0;
        std::uint64_t presentationEpoch = 0;
        bool isPlaying = false;
    };

    struct Input
    {
        HostObservation host;
        double pendingTimeSeconds = -1.0;
        double hostTimeAtGestureSeconds = 0.0;
        double issuedAtSeconds = 0.0;
        double nowSeconds = 0.0;
        std::uint64_t pendingEpoch = 0;
        bool hostBound = false;
        bool hostWasPlayingAtGesture = false;
    };

    struct Decision
    {
        bool holdPending = false;
        bool clearPending = false;
        // The host did not land on the edit cursor. Keep showing it, and stop
        // waiting for a transport confirmation.
        bool detachFromHost = false;
        // Absolute seconds this frame paints: the observation's canonical on a
        // confirmation, the gesture target while pending holds. Unused without
        // a pending seek (the caller keeps the presented projection).
        double paintSeconds = 0.0;
    };

    static bool near(double a, double b) noexcept
    {
        const double delta = a - b;
        return delta <= matchToleranceSeconds && delta >= -matchToleranceSeconds;
    }

    static Decision evaluate(const Input& in) noexcept
    {
        Decision decision;
        if (!(in.pendingTimeSeconds >= 0.0))
            return decision;

        const bool epochAdvanced = in.host.presentationEpoch != in.pendingEpoch;
        const bool hostAtEdit = epochAdvanced
            && near(in.host.canonicalTimeSeconds, in.pendingTimeSeconds);
        if (hostAtEdit)
        {
            decision.clearPending = true;
            decision.paintSeconds = in.host.canonicalTimeSeconds;
            return decision;
        }

        if (!in.hostBound)
        {
            const bool dawMoved = epochAdvanced
                && !near(in.host.canonicalTimeSeconds, in.hostTimeAtGestureSeconds)
                && !near(in.host.canonicalTimeSeconds, in.pendingTimeSeconds);
            if (dawMoved)
            {
                decision.clearPending = true;
                decision.paintSeconds = in.host.canonicalTimeSeconds;
                return decision;
            }
            decision.holdPending = true;
            decision.paintSeconds = in.pendingTimeSeconds;
            return decision;
        }

        if ((in.nowSeconds - in.issuedAtSeconds) >= holdDeadlineSeconds)
        {
            if (in.hostWasPlayingAtGesture && !in.host.isPlaying)
            {
                decision.clearPending = true;
                decision.paintSeconds = in.host.canonicalTimeSeconds;
                return decision;
            }
            decision.holdPending = true;
            decision.detachFromHost = true;
            decision.paintSeconds = in.pendingTimeSeconds;
            return decision;
        }

        decision.holdPending = true;
        decision.paintSeconds = in.pendingTimeSeconds;
        return decision;
    }
};

} // namespace OpenTune
