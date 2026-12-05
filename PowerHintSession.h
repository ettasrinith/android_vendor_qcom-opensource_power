/*
* Copyright (c) 2023 Qualcomm Innovation Center, Inc. All rights reserved.
* SPDX-License-Identifier: BSD-3-Clause-Clear
*/

#ifndef __POWERHINTSESSION__
#define __POWERHINTSESSION__

#include <atomic>
#include <unordered_map>
#include <set>
#include <memory>
#include <mutex>

#include "Laminar.h"

#include <aidl/android/hardware/power/WorkDuration.h>
#include <aidl/android/hardware/power/SessionHint.h>
#include <aidl/android/hardware/power/SessionMode.h>
#include <aidl/android/hardware/power/SessionTag.h>
#include <aidl/android/hardware/power/BnPowerHintSession.h>

enum LOAD_TYPE {
    LOAD_UP,
    LOAD_DOWN,
    LOAD_RESET,
    LOAD_RESUME
};

std::shared_ptr<aidl::android::hardware::power::IPowerHintSession> setPowerHintSession(
        int32_t tgid, int32_t uid, const std::vector<int32_t>& threadIds, int64_t durationNanos,
        aidl::android::hardware::power::SessionTag tag =
                aidl::android::hardware::power::SessionTag::OTHER);
int64_t getSessionPreferredRate();

class PowerHintSessionImpl : public aidl::android::hardware::power::BnPowerHintSession{
public:
    explicit PowerHintSessionImpl(
            int32_t tgid, int32_t uid, const std::vector<int32_t>& threadIds, int64_t durationNanos,
            aidl::android::hardware::power::SessionTag tag =
                    aidl::android::hardware::power::SessionTag::OTHER);
    ~PowerHintSessionImpl();
    ndk::ScopedAStatus updateTargetWorkDuration(int64_t targetDurationNanos) override;
    ndk::ScopedAStatus reportActualWorkDuration(
            const std::vector<aidl::android::hardware::power::WorkDuration>& durations) override;
    ndk::ScopedAStatus pause() override;
    ndk::ScopedAStatus resume() override;
    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus sendHint(aidl::android::hardware::power::SessionHint hint) override;
    ndk::ScopedAStatus setThreads(const std::vector<int32_t>& threadIds) override;
    ndk::ScopedAStatus setMode(aidl::android::hardware::power::SessionMode mode, bool enabled) override;
    ndk::ScopedAStatus getSessionConfig(aidl::android::hardware::power::SessionConfig* _aidl_return) override;
    bool taskLoadBoost(int loadType);
    void hintThreadPipeline();
    void hintLowCpuUtil();
    void releaseThreadPipeline();
    void releaseLowCpuUtil();
    void boostCpu();
    void boostGpu();
private:
    int32_t mUid;
    int32_t mTgid;
    int64_t mSessionId;
    std::vector<int32_t> mThreadIds;

    bool mEnableDebug;
    bool mEnableAdpf;
    std::string mTopAppName;
    int mMaxGraphicsPipelineThreads;
    int mNumGraphicsPipelineThreads;
    int mNumPowerEfficiencyThreads;
    bool mGraphicsPipelineMode;
    bool mPowerEfficiencyMode;

    int64_t mTargetWorkDurationNanos;
    int64_t mThresholdNanos;
    unsigned int mConsecutiveDownCount;
    int mTLBHandle;
    int mTLBoostSum;
    std::unique_ptr<LaminarController> mLaminar;
};
#endif /* __POWERHINTSESSION__ */
