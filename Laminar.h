/*
 * Copyright (C) 2026 The PenguinOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

#include <aidl/android/hardware/power/SessionTag.h>

/**
 * Keeps a hint session's threads on time by raising their scheduler utilization floor
 * (uclamp.min) when frames run over the target and lowering it again when they have room. Sessions
 * that report GPU time (SurfaceFlinger) also vote for a GPU frequency floor the same way.
 */
class LaminarController {
  public:
    explicit LaminarController(
            const std::vector<int32_t>& threads,
            aidl::android::hardware::power::SessionTag tag =
                    aidl::android::hardware::power::SessionTag::OTHER);
    ~LaminarController();

    // Startup/debug switch (vendor.power.laminar.enabled, default true).
    // Read at session creation and at the static entry points; already-created
    // sessions keep their controller until reset/close. Not a runtime kill
    // switch: flipping it does not affect live sessions, advertised caps or
    // in-flight GPU votes.
    static bool enabled();
    static void setExpensiveRendering(bool expected);
    // Touch input: hold a GPU floor briefly so the first frames of a gesture do not wait for the
    // GPU clock to ramp up.
    static void interaction(int32_t durationMs);

    void setThreads(const std::vector<int32_t>& threads);
    void setTarget(int64_t targetNanos);
    // cpuNanos and gpuNanos are the split of actualNanos when the session reports it, else 0.
    void report(int64_t actualNanos, int64_t cpuNanos = 0, int64_t gpuNanos = 0);
    void loadUp();
    void loadDown();
    void loadSpike();
    // CPU_LOAD_RESET / CPU_LOAD_RESUME: the coming work is unknown, start from a baseline floor.
    void rebaseline();
    void gpuLoadUp();
    void gpuLoadDown();
    void gpuReset();
    void gpuSpike();
    void setPowerEfficiency(bool enabled);
    void setGraphicsPipeline(bool enabled);
    void reset();

  private:
    int effectiveCeilingLocked() const;
    void applyLocked(int value);
    void armIdle();
    void resetIfIdle();

    friend void laminarIdleLoop();

    const aidl::android::hardware::power::SessionTag mTag;
    std::mutex mLock;
    std::vector<int32_t> mThreads;
    int64_t mTargetNanos = 16'666'666;
    int mFloor = 0;
    int mApplied = -1;
    bool mApplyComplete = false;
    int mQuietFrames = 0;
    int mFutileFrames = 0;
    // Highest floor of the current burst, and of the last one once the session went idle.
    int mBurstPeak = 0;
    int mLastBurstPeak = 0;
    // This session's step on the shared GPU frequency floor.
    int mGpuLevel = 0;
    int mGpuQuietFrames = 0;
    bool mPowerEfficiency = false;
    bool mGraphicsPipeline = false;
    bool mSetattrWarned = false;
    std::chrono::steady_clock::time_point mLastBurstEnd;
};
