/*
 * Copyright (C) 2026 The PenguinOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "Laminar"

#include "Laminar.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <sys/syscall.h>
#include <thread>
#include <unordered_map>
#include <unistd.h>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>


namespace {

constexpr int kMaxFloor = 1024;
constexpr int kCeiling = 448;
constexpr int kPowerEfficiencyCeiling = 96;
constexpr int kPipelineFloor = 256;
constexpr int kFutileFrames = 8;
// A frame over target raises the floor by this much of the full range per unit of overrun.
constexpr double kRaiseGain = 1.5;
// Frames with room lower it more gently, so one quick frame does not drop a busy session.
constexpr double kLowerGain = 0.6;
// Frames under this share of the target count as having room.
constexpr double kRoomRatio = 0.75;
constexpr int kQuietFramesBeforeLowering = 2;
constexpr int kMinStep = 24;
constexpr int kApplyThreshold = 16;
constexpr int kLoadUpFloor = 384;
constexpr int kLoadDownStep = 64;
// A session that stops reporting frames is idle; its floor drops back after this long.
constexpr auto kIdleReset = std::chrono::milliseconds(150);
// Floor for the first frames after CPU_LOAD_RESET, which HWUI sends when it starts drawing again
// after 100 ms without frames (a new touch, fling or animation). Those frames have no history to
// react to, so starting them at 0 made every gesture miss its first frames.
constexpr int kResetFloor = 256;
// A burst that starts this soon after the previous one ended likely needs a similar floor.
constexpr auto kBurstMemory = std::chrono::milliseconds(1000);

// Start GPU votes at a share of this device's maximum clock, then climb its supported levels.
// Frequencies themselves are discovered from the driver, never copied from another SoC.
constexpr int kGpuMinFloorPercent = 30;
// Frames with GPU time under this share of the target count as having room.
constexpr double kGpuRoomRatio = 0.5;
// GPU limited: SurfaceFlinger composes on the GPU after its CPU work, so both add up.
constexpr double kGpuLateShare = 0.5;
// Lower one step only after about 200 ms of easy frames at 120 Hz
constexpr int kGpuQuietFramesBeforeLowering = 24;
// Each GPU vote expires independently, including when CPU-only reports keep a session alive.
constexpr int kGpuLeaseMs = 150;
constexpr const char* kGpuMinFreqPath = "/sys/class/kgsl/kgsl-3d0/devfreq/min_freq";
// The vote lasts only while frames keep being reported
constexpr int kExpensiveRenderingLeaseMs = 100;
// Vote only for a stream of blurred frames. Single composites, like the ones region sampling
// causes a few times a second on an idle screen, are not worth a GPU floor.
constexpr auto kExpensiveStreamGap = std::chrono::milliseconds(50);
// Input events renew the touch vote about every 100 ms while a finger is down
constexpr int kInteractionGpuLeaseMs = 150;
constexpr int kInteractionGpuLeaseMaxMs = 1000; // clamp: a malformed framework duration must not lease the GPU floor indefinitely

// Discover supported levels once; only floor transitions write sysfs afterward.
const std::vector<int64_t>& gpuStepsHz() {
    static const std::vector<int64_t> steps = [] {
        constexpr const char* paths[] = {
                "/sys/class/kgsl/kgsl-3d0/gpu_available_frequencies",
                "/sys/class/kgsl/kgsl-3d0/devfreq/available_frequencies",
        };
        for (const char* path : paths) {
            std::string contents;
            if (!android::base::ReadFileToString(path, &contents)) continue;

            std::istringstream input(contents);
            std::vector<int64_t> frequencies;
            int64_t frequencyHz;
            while (input >> frequencyHz) {
                // Keep exact driver frequencies, including fractional MHz steps.
                if (frequencyHz > 0 && frequencyHz <= 10'000'000'000LL) {
                    frequencies.push_back(frequencyHz);
                }
            }
            if (frequencies.empty()) continue;
            std::sort(frequencies.begin(), frequencies.end());
            frequencies.erase(std::unique(frequencies.begin(), frequencies.end()),
                              frequencies.end());

            const int64_t minimum =
                    (static_cast<int64_t>(frequencies.back()) * kGpuMinFloorPercent + 99) / 100;
            const auto first = std::lower_bound(frequencies.begin(), frequencies.end(), minimum);
            std::vector<int64_t> levels = {0};  // No vote: leave the clock to the governor.
            levels.insert(levels.end(), first, frequencies.end());
            LOG(INFO) << "GPU floor uses " << levels.size() - 1
                      << " driver levels up to " << levels.back() << " Hz";
            return levels;
        }
        LOG(WARNING) << "No readable GPU frequency table; keeping CPU hints without GPU votes";
        return std::vector<int64_t>{0};
    }();
    return steps;
}

// Blurred frames vote for the share of the maximum GPU clock in this
// property, or the lowest step without it (matches upstream Rust Laminar).
int expensiveRenderingStep() {
    static const int step = [] {
        const int percent = android::base::GetIntProperty(
                "ro.vendor.power.laminar.blur_gpu_percent", 0);
        if (percent < 1 || percent > 100) return 1;
        const auto& steps = gpuStepsHz();
        if (steps.size() <= 1) return 1;
        const int64_t target = (steps.back() * percent + 99) / 100;
        for (size_t i = 1; i < steps.size(); ++i) {
            if (steps[i] >= target) return static_cast<int>(i);
        }
        return 1;
    }();
    return step;
}

constexpr uint64_t kKeepAll = 0x18;
constexpr uint64_t kUtilClampMin = 0x20;

struct SchedAttr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
    uint32_t sched_util_min;
    uint32_t sched_util_max;
};

// 0 = applied, 1 = thread gone (ESRCH), -1 = failed.
int setUtilMin(int32_t tid, int value) {
    SchedAttr attr = {};
    attr.size = sizeof(attr);
    attr.sched_flags = kKeepAll | kUtilClampMin;
    attr.sched_util_min = static_cast<uint32_t>(value);
    attr.sched_util_max = kMaxFloor;
    // sched_setattr can transiently return EINVAL while a thread migrates
    // between SCHED_FIFO and SCHED_NORMAL; retry a few times before failing.
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (syscall(__NR_sched_setattr, tid, &attr, 0) == 0) return 0;
        if (errno == ESRCH) return 1;
        if (errno != EINVAL && errno != EAGAIN && errno != EINTR && errno != EBUSY) return -1;
        if (attempt < 2) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return -1;
}

std::mutex gIdleLock;
std::condition_variable gIdleCv;
std::unordered_map<LaminarController*, std::chrono::steady_clock::time_point> gIdleDeadlines;
std::once_flag gIdleThreadOnce;

// The GPU is shared, so the floor is the highest step any session votes for.
struct GpuVote {
    int step;
    std::chrono::steady_clock::time_point deadline;
};
std::mutex gGpuLock;
std::condition_variable gGpuCv;
std::unordered_map<const void*, GpuVote> gGpuVotes;
std::once_flag gGpuThreadOnce;
int gGpuApplied = 0;
std::string gGpuBaseline;
bool gGpuWriteFailed = false;
int64_t gGpuLastWritten = -1;

// Per-thread uclamp.min ownership: the kernel floor for a thread is the
// highest vote among its owners, so one session releasing cannot clobber
// another session's floor on a shared thread.
struct TidFloorState {
    int applied = -1;
    std::unordered_map<const LaminarController*, int> desired;
};
std::mutex gTidFloorLock;
std::unordered_map<int32_t, TidFloorState> gTidFloors;

// Caller holds gTidFloorLock.
int effectiveTidFloorLocked(const TidFloorState& state) {
    int result = 0;
    for (const auto& [_, value] : state.desired) result = std::max(result, value);
    return result;
}

// Sets this owner's vote for tid and applies the effective floor.
// Returns true when the effective value is in place (or the thread is gone).
bool applyTidFloor(const LaminarController* owner, int32_t tid, int desiredValue) {
    std::lock_guard<std::mutex> lock(gTidFloorLock);
    auto& state = gTidFloors[tid];
    if (desiredValue > 0) {
        state.desired[owner] = desiredValue;
    } else {
        state.desired.erase(owner);
    }
    const int effective = effectiveTidFloorLocked(state);
    if (effective == state.applied) return true;
    const int rc = setUtilMin(tid, effective);
    if (rc == 0) {
        state.applied = effective;
        return true;
    }
    if (rc == 1) {
        gTidFloors.erase(tid);
        return true;
    }
    return false;
}

// Caller holds gGpuLock. Preserve the pre-existing floor when our last vote ends.
void applyGpuVoteLocked() {
    int top = 0;
    for (const auto& [_, vote] : gGpuVotes) top = std::max(top, vote.step);
    if (top == gGpuApplied) {
        if (top == 0) gGpuBaseline.clear();
        return;
    }
    if (gGpuApplied == 0 && gGpuBaseline.empty() &&
        !android::base::ReadFileToString(kGpuMinFreqPath, &gGpuBaseline)) {
        if (!gGpuWriteFailed) PLOG(WARNING) << "Cannot read GPU minimum frequency";
        gGpuWriteFailed = true;
        return;
    }
    // Do not lower a higher floor that another owner had already requested.
    const int64_t wantHz = std::max<int64_t>(
            top == 0 ? 0 : gpuStepsHz()[top], std::strtoll(gGpuBaseline.c_str(), nullptr, 10));
    // If an external owner raised the floor above what we last wrote, adopt
    // its value as the baseline instead of clobbering it with our next write.
    if (gGpuLastWritten >= 0) {
        std::string current;
        if (android::base::ReadFileToString(kGpuMinFreqPath, &current)) {
            const int64_t currentHz = std::strtoll(current.c_str(), nullptr, 10);
            if (currentHz > gGpuLastWritten && currentHz > wantHz) {
                gGpuBaseline = std::to_string(currentHz);
                gGpuLastWritten = currentHz;
                gGpuApplied = top;
                if (top == 0) gGpuBaseline.clear();
                gGpuWriteFailed = false;
                return;
            }
        }
    }
    if (!android::base::WriteStringToFile(std::to_string(wantHz), kGpuMinFreqPath)) {
        if (!gGpuWriteFailed) PLOG(WARNING) << "Cannot write GPU minimum frequency";
        gGpuWriteFailed = true;
        return;
    }
    gGpuWriteFailed = false;
    gGpuLastWritten = wantHz;
    gGpuApplied = top;
    if (top == 0) gGpuBaseline.clear();
}

void gpuLeaseLoop() {
    std::unique_lock<std::mutex> lock(gGpuLock);
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = gGpuVotes.begin(); it != gGpuVotes.end();) {
            if (it->second.deadline <= now) it = gGpuVotes.erase(it);
            else ++it;
        }
        applyGpuVoteLocked();
        if (gGpuVotes.empty() && gGpuApplied == 0) {
            gGpuCv.wait(lock);
        } else {
            // Also retry a failed release; an I/O error must not strand a high floor.
            auto next = now + std::chrono::milliseconds(kGpuLeaseMs);
            for (const auto& [_, vote] : gGpuVotes) next = std::min(next, vote.deadline);
            gGpuCv.wait_until(lock, next);
        }
    }
}

void setGpuVote(const void* owner, int step, int leaseMs = kGpuLeaseMs) {
    std::call_once(gGpuThreadOnce, [] { std::thread(gpuLeaseLoop).detach(); });
    std::lock_guard<std::mutex> lock(gGpuLock);
    if (step > 0 && step < static_cast<int>(gpuStepsHz().size())) {
        gGpuVotes[owner] = {step, std::chrono::steady_clock::now() +
                                std::chrono::milliseconds(leaseMs)};
    } else {
        gGpuVotes.erase(owner);
    }
    applyGpuVoteLocked();
    gGpuCv.notify_one();
}

const int gExpensiveRenderingOwner = 0;
std::atomic<bool> gExpensiveRendering = false;
std::atomic<int64_t> gLastExpensiveFrameNs = 0;
const int gInteractionOwner = 0;

}  // namespace

void laminarIdleLoop() {
    std::unique_lock<std::mutex> lock(gIdleLock);
    while (true) {
        if (gIdleDeadlines.empty()) {
            gIdleCv.wait(lock);
            continue;
        }
        auto next = std::chrono::steady_clock::time_point::max();
        for (const auto& [controller, deadline] : gIdleDeadlines) next = std::min(next, deadline);
        gIdleCv.wait_until(lock, next);
        auto now = std::chrono::steady_clock::now();
        for (auto it = gIdleDeadlines.begin(); it != gIdleDeadlines.end();) {
            if (it->second <= now) {
                // Reset under gIdleLock so a controller being destroyed waits for it.
                it->first->resetIfIdle();
                it = gIdleDeadlines.erase(it);
            } else {
                ++it;
            }
        }
    }
}

LaminarController::LaminarController(const std::vector<int32_t>& threads,
                                     aidl::android::hardware::power::SessionTag tag)
    : mTag(tag), mThreads(threads) {}

LaminarController::~LaminarController() {
    {
        std::lock_guard<std::mutex> lock(gIdleLock);
        gIdleDeadlines.erase(this);
    }
    if (mTag == aidl::android::hardware::power::SessionTag::SURFACEFLINGER) {
        setExpensiveRendering(false);
    }
    reset();
}

bool LaminarController::enabled() {
    return android::base::GetBoolProperty("vendor.power.laminar.enabled", true);
}

int LaminarController::effectiveCeilingLocked() const {
    return mPowerEfficiency ? kPowerEfficiencyCeiling : kCeiling;
}

// Sent just before SurfaceFlinger composes blur or a color conversion on the GPU
void LaminarController::setExpensiveRendering(bool expected) {
    gExpensiveRendering = expected;
    if (!expected) setGpuVote(&gExpensiveRenderingOwner, 0);
}

void LaminarController::interaction(int32_t durationMs) {
    setGpuVote(&gInteractionOwner, 1, std::min(std::max(durationMs, kInteractionGpuLeaseMs), kInteractionGpuLeaseMaxMs));
}

void LaminarController::setThreads(const std::vector<int32_t>& threads) {
    std::lock_guard<std::mutex> lock(mLock);
    int floor = mApplied;
    applyLocked(0);
    mThreads = threads;
    mApplied = -1;
    mApplyComplete = false;
    applyLocked(std::max(floor, 0));
}

void LaminarController::setTarget(int64_t targetNanos) {
    std::lock_guard<std::mutex> lock(mLock);
    if (targetNanos > 0) mTargetNanos = targetNanos;
}

void LaminarController::report(int64_t actualNanos, int64_t cpuNanos, int64_t gpuNanos) {
    if (mTag == aidl::android::hardware::power::SessionTag::SURFACEFLINGER && gExpensiveRendering) {
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        const int64_t last = gLastExpensiveFrameNs.exchange(now);
        if (now - last < std::chrono::nanoseconds(kExpensiveStreamGap).count()) {
            setGpuVote(&gExpensiveRenderingOwner, expensiveRenderingStep(), kExpensiveRenderingLeaseMs);
        }
    }
    {
        std::lock_guard<std::mutex> lock(mLock);
        // First frame after the session went idle. Sessions that send no CPU_LOAD_RESET, like
        // SurfaceFlinger's, start from the last burst's floor here like rebaseline() does.
        if (mFloor == 0 && mBurstPeak == 0 && mLastBurstPeak > 0 &&
            std::chrono::steady_clock::now() - mLastBurstEnd < kBurstMemory) {
            mFloor = std::min(kCeiling, mLastBurstPeak * 3 / 4);
        }
        const int ceiling = effectiveCeilingLocked();
        const int minActiveFloor = (mGraphicsPipeline && !mPowerEfficiency)
                ? std::min(kPipelineFloor, ceiling)
                : 0;
        // The utilization floor only helps the CPU part of the work. When the session reports the
        // split, GPU bound frames must not raise it.
        const int64_t cpuWork = cpuNanos > 0 ? cpuNanos : actualNanos;
        double ratio = static_cast<double>(cpuWork) / static_cast<double>(mTargetNanos);
        if (ratio > 1.0) {
            mQuietFrames = 0;
            if (mFloor >= ceiling && ++mFutileFrames >= kFutileFrames) {
                mFloor = std::max(minActiveFloor, ceiling / 2);
                mFutileFrames = 0;
            } else {
                int step = std::max(kMinStep,
                                    static_cast<int>(kRaiseGain * (ratio - 1.0) * kMaxFloor));
                mFloor = std::min(ceiling, mFloor + step);
            }
        } else if (ratio < kRoomRatio) {
            mFutileFrames = 0;
            if (++mQuietFrames >= kQuietFramesBeforeLowering) {
                int step = std::max(kMinStep / 2,
                                    static_cast<int>(kLowerGain * (kRoomRatio - ratio) * kMaxFloor));
                mFloor = std::max(minActiveFloor, mFloor - step);
            }
        } else {
            mQuietFrames = 0;
            mFutileFrames = 0;
        }
        mFloor = std::clamp(mFloor, minActiveFloor, ceiling);
        mBurstPeak = std::max(mBurstPeak, mFloor);
        applyLocked(mFloor);

        if (gpuNanos > 0 && !mPowerEfficiency) {
            const double gpuRatio =
                    static_cast<double>(gpuNanos) / static_cast<double>(mTargetNanos);
            const double actualRatio =
                    static_cast<double>(actualNanos) / static_cast<double>(mTargetNanos);
            if (gpuRatio > 1.0 || (actualRatio > 1.0 && gpuRatio >= kGpuLateShare)) {
                const int maxLevel = static_cast<int>(gpuStepsHz().size()) - 1;
                const bool farBehind = gpuRatio > 1.5 || actualRatio > 1.5;
                mGpuLevel = std::min(maxLevel, mGpuLevel + (farBehind ? 2 : 1));
                mGpuQuietFrames = 0;
            } else if (gpuRatio < kGpuRoomRatio && actualRatio < kRoomRatio) {
                if (++mGpuQuietFrames >= kGpuQuietFramesBeforeLowering) {
                    mGpuLevel = std::max(0, mGpuLevel - 1);
                    mGpuQuietFrames = 0;
                }
            } else {
                mGpuQuietFrames = 0;
            }
            // Serialize against reset()/pause so an older report cannot resurrect a vote.
            setGpuVote(this, mGpuLevel);
        }
    }
    armIdle();
}

void LaminarController::loadUp() {
    {
        std::lock_guard<std::mutex> lock(mLock);
        mFloor = std::max(mFloor, std::min(kLoadUpFloor, effectiveCeilingLocked()));
        applyLocked(mFloor);
    }
    armIdle();
}

void LaminarController::loadDown() {
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(mLock);
        const int minActiveFloor = (mGraphicsPipeline && !mPowerEfficiency)
                ? std::min(kPipelineFloor, effectiveCeilingLocked())
                : 0;
        mFloor = std::max(minActiveFloor, mFloor - kLoadDownStep);
        mQuietFrames = 0;
        mFutileFrames = 0;
        applyLocked(mFloor);
        active = mFloor > 0 || mGpuLevel > 0;
    }
    if (active) armIdle();
}

void LaminarController::loadSpike() {
    {
        std::lock_guard<std::mutex> lock(mLock);
        mFloor = effectiveCeilingLocked();
        applyLocked(mFloor);
    }
    armIdle();
}

void LaminarController::rebaseline() {
    {
        std::lock_guard<std::mutex> lock(mLock);
        int floor = mGraphicsPipeline ? std::max(kResetFloor, kPipelineFloor) : kResetFloor;
        if (std::chrono::steady_clock::now() - mLastBurstEnd < kBurstMemory) {
            floor = std::max(floor, mLastBurstPeak * 3 / 4);
        }
        mFloor = std::min(effectiveCeilingLocked(), floor);
        mFutileFrames = 0;
        mQuietFrames = 0;
        mBurstPeak = mFloor;
        applyLocked(mFloor);
    }
    armIdle();
}

void LaminarController::gpuLoadUp() {
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (mPowerEfficiency) return;
        const int maxLevel = static_cast<int>(gpuStepsHz().size()) - 1;
        mGpuLevel = std::min(maxLevel, mGpuLevel + 1);
        mGpuQuietFrames = 0;
        setGpuVote(this, mGpuLevel);
        active = mGpuLevel > 0 || mFloor > 0;
    }
    if (active) armIdle();
}

void LaminarController::gpuLoadDown() {
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(mLock);
        mGpuLevel = std::max(0, mGpuLevel - 1);
        mGpuQuietFrames = 0;
        setGpuVote(this, mGpuLevel);
        active = mGpuLevel > 0 || mFloor > 0;
    }
    if (active) armIdle();
}

void LaminarController::gpuReset() {
    std::lock_guard<std::mutex> lock(mLock);
    mGpuLevel = 0;
    mGpuQuietFrames = 0;
    setGpuVote(this, 0);
}

void LaminarController::gpuSpike() {
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (mPowerEfficiency) return;
        const int maxLevel = static_cast<int>(gpuStepsHz().size()) - 1;
        mGpuLevel = std::max(0, maxLevel);
        mGpuQuietFrames = 0;
        setGpuVote(this, mGpuLevel);
        active = mGpuLevel > 0 || mFloor > 0;
    }
    if (active) armIdle();
}

void LaminarController::setPowerEfficiency(bool enabled) {
    std::lock_guard<std::mutex> lock(mLock);
    mPowerEfficiency = enabled;
    if (enabled) {
        mFloor = std::min(mFloor, kPowerEfficiencyCeiling);
        applyLocked(mFloor);
        if (mGpuLevel > 0) {
            mGpuLevel = 0;
            mGpuQuietFrames = 0;
            setGpuVote(this, 0);
        }
    }
}

void LaminarController::setGraphicsPipeline(bool enabled) {
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(mLock);
        mGraphicsPipeline = enabled;
        if (enabled && !mPowerEfficiency) {
            mFloor = std::min(effectiveCeilingLocked(), std::max(mFloor, kPipelineFloor));
            applyLocked(mFloor);
            active = mFloor > 0;
        }
    }
    if (active) armIdle();
}

void LaminarController::armIdle() {
    std::call_once(gIdleThreadOnce, [] { std::thread(laminarIdleLoop).detach(); });
    std::lock_guard<std::mutex> lock(gIdleLock);
    gIdleDeadlines[this] = std::chrono::steady_clock::now() + kIdleReset;
    gIdleCv.notify_one();
}

void LaminarController::resetIfIdle() {
    std::lock_guard<std::mutex> lock(mLock);
    mLastBurstPeak = mBurstPeak;
    mLastBurstEnd = std::chrono::steady_clock::now();
    mBurstPeak = 0;
    mFloor = 0;
    mQuietFrames = 0;
    applyLocked(0);
    mGpuLevel = 0;
    mGpuQuietFrames = 0;
    setGpuVote(this, 0);
}

void LaminarController::reset() {
    if (mTag == aidl::android::hardware::power::SessionTag::SURFACEFLINGER) {
        setExpensiveRendering(false);
    }
    std::lock_guard<std::mutex> lock(mLock);
    mFloor = 0;
    mQuietFrames = 0;
    applyLocked(0);
    mGpuLevel = 0;
    mGpuQuietFrames = 0;
    setGpuVote(this, 0);
}

void LaminarController::applyLocked(int value) {
    // Skip only when the last value was fully applied to every live thread;
    // a partial failure must retry on the next report even at the same floor.
    if (mApplyComplete && value != 0 && std::abs(value - mApplied) < kApplyThreshold) return;
    if (value == mApplied && mApplyComplete) return;
    bool allApplied = true;
    for (int32_t tid : mThreads) {
        if (tid <= 0) continue;
        if (applyTidFloor(this, tid, value)) {
            mSetattrWarned = false;
        } else {
            allApplied = false;
            if (!mSetattrWarned) {
                PLOG(WARNING) << "sched_setattr uclamp.min " << value << " on " << tid;
                mSetattrWarned = true;
            }
        }
    }
    if (allApplied) mApplied = value;
    mApplyComplete = allApplied;
}
