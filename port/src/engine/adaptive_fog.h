#pragma once

#include "engine/pc_settings.h"

namespace sk {

class AdaptiveFog {
public:
    static constexpr long long kWarmupMs = 8000;

    float fps() const { return emaMs_ > 0.0f ? 1000.0f / emaMs_ : 0.0f; }

    int Update(int playerPercent, float floorFps, float ceilFps, long long nowMs) {
        if (!initialized_) {
            initialized_ = true;
            percent_ = playerPercent;
            lastStepMs_ = nowMs;
            ResetSamples(nowMs);
            return percent_;
        }
        if (percent_ < playerPercent) percent_ = playerPercent;

        const long long dt = nowMs - lastFrameMs_;
        if (dt >= 1000) {
            ResetSamples(nowMs);
            return percent_;
        }
        // A renderer fallback can update twice within the same frame.
        if (dt <= 5) return percent_;
        lastFrameMs_ = nowMs;
        const float frameMs = static_cast<float>(dt);
        emaMs_ = emaMs_ > 0.0f ? emaMs_ * 0.9f + frameMs * 0.1f : frameMs;
        if (nowMs - lastStepMs_ < 3000) return percent_;

        const float smoothedFps = fps();
        int next = percent_;
        if (smoothedFps < floorFps && 1000.0f / frameMs < floorFps &&
            nowMs >= warmupUntilMs_) {
            // Confirm with consecutive slow samples so an isolated hitch
            // cannot trigger an increase while it lingers in the average.
            if (++upStrikes_ == 2) {
                next = NextDensity(playerPercent, true);
                upStrikes_ = 0;
            }
        } else {
            upStrikes_ = 0;
            if (smoothedFps > ceilFps) next = NextDensity(playerPercent, false);
        }
        if (next != percent_) {
            percent_ = next;
            lastStepMs_ = nowMs;
        }
        return percent_;
    }

private:
    void ResetSamples(long long nowMs) {
        lastFrameMs_ = nowMs;
        emaMs_ = 0.0f;
        upStrikes_ = 0;
        // Frames immediately after a load can spend time streaming the zone.
        warmupUntilMs_ = nowMs + kWarmupMs;
    }

    int NextDensity(int playerPercent, bool up) const {
        int next = percent_;
        for (int density : kFogDensities) {
            if (up && density > percent_ && (next == percent_ || density < next)) {
                next = density;
            } else if (!up && density < percent_ && density >= playerPercent &&
                       (next == percent_ || density > next)) {
                next = density;
            }
        }
        return next;
    }

    bool initialized_ = false;
    int percent_ = 100;
    float emaMs_ = 0.0f;
    long long lastFrameMs_ = 0;
    long long lastStepMs_ = 0;
    long long warmupUntilMs_ = 0;
    int upStrikes_ = 0;
};

}  // namespace sk
