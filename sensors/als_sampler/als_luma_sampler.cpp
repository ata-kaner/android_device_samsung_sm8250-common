/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android/gui/BnRegionSamplingListener.h>
#include <binder/IBinder.h>
#include <binder/IPCThreadState.h>
#include <binder/IServiceManager.h>
#include <binder/ProcessState.h>
#include <gui/SurfaceComposerClient.h>
#include <ui/Rect.h>
#include <utils/RefBase.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

namespace {

using ::android::IBinder;
using ::android::IPCThreadState;
using ::android::ProcessState;
using ::android::Rect;
using ::android::sp;
using ::android::status_t;
using ::android::String16;
using ::android::SurfaceComposerClient;
using ::android::wp;
using ::android::base::GetProperty;
using ::android::base::SetProperty;
using ::android::binder::Status;
using ::android::gui::BnRegionSamplingListener;

constexpr const char* kSamplingRectProp = "ro.als.sampling_rect";
constexpr const char* kScreenLumaProp = "sys.als.screen_luma";
// Quantize median luma (0.0..1.0) to 0..1000 and ignore changes smaller than 1%.
constexpr int kLumaScale = 1000;
constexpr int kLumaDeltaThreshold = 10;

bool parseSamplingRect(const std::string& value, Rect* outRect) {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    if (std::sscanf(value.c_str(), "%d,%d,%d,%d", &left, &top, &right, &bottom) != 4) {
        return false;
    }
    if (left < 0 || top < 0 || right <= left || bottom <= top) {
        return false;
    }
    *outRect = Rect(left, top, right, bottom);
    return true;
}

class AlsRegionSamplingListener : public BnRegionSamplingListener {
  public:
    Status onSampleCollected(float medianLuma) override {
        if (!std::isfinite(medianLuma)) {
            return Status::ok();
        }
        const float clamped = std::clamp(medianLuma, 0.0f, 1.0f);
        const int scaled = static_cast<int>(std::lround(clamped * kLumaScale));
        const int prev = mLastScaled.load(std::memory_order_relaxed);
        if (prev < 0 || std::abs(scaled - prev) >= kLumaDeltaThreshold ||
            (scaled == 0 && prev != 0) || (scaled == kLumaScale && prev != kLumaScale)) {
            mLastScaled.store(scaled, std::memory_order_relaxed);
            SetProperty(kScreenLumaProp, std::to_string(scaled));
        }
        return Status::ok();
    }

    void reset() { mLastScaled.store(-1, std::memory_order_relaxed); }

  private:
    std::atomic<int> mLastScaled{-1};
};

class SurfaceFlingerDeathRecipient : public IBinder::DeathRecipient {
  public:
    void binderDied(const wp<IBinder>& /* who */) override {
        std::lock_guard<std::mutex> lock(mMutex);
        mDead = true;
        mCv.notify_all();
    }

    void waitForDeath() {
        std::unique_lock<std::mutex> lock(mMutex);
        mCv.wait(lock, [this]() { return mDead; });
        mDead = false;
    }

  private:
    std::mutex mMutex;
    std::condition_variable mCv;
    bool mDead = false;
};

}  // namespace

int main() {
    const std::string rectStr = GetProperty(kSamplingRectProp, "");
    Rect samplingRect;
    if (!parseSamplingRect(rectStr, &samplingRect)) {
        LOG(INFO) << "No valid " << kSamplingRectProp << " configured ('" << rectStr
                  << "'); exiting";
        return 0;
    }

    sp<ProcessState> proc = ProcessState::self();
    proc->setThreadPoolMaxThreadCount(2);
    proc->startThreadPool();

    sp<AlsRegionSamplingListener> listener = sp<AlsRegionSamplingListener>::make();
    sp<SurfaceFlingerDeathRecipient> deathRecipient = sp<SurfaceFlingerDeathRecipient>::make();

    LOG(INFO) << "Starting ALS region luma sampler on rect (" << samplingRect.left << ","
              << samplingRect.top << "," << samplingRect.right << "," << samplingRect.bottom << ")";

    while (true) {
        sp<IBinder> sf = android::defaultServiceManager()->waitForService(String16("SurfaceFlinger"));
        if (sf == nullptr) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        listener->reset();
        const status_t status =
                SurfaceComposerClient::addRegionSamplingListener(samplingRect, nullptr, listener);
        if (status != android::OK) {
            LOG(ERROR) << "addRegionSamplingListener failed: " << status << "; retrying";
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        const status_t linkStatus = sf->linkToDeath(deathRecipient);
        if (linkStatus != android::OK) {
            LOG(WARNING) << "linkToDeath(SurfaceFlinger) failed: " << linkStatus << "; retrying";
            (void)SurfaceComposerClient::removeRegionSamplingListener(listener);
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        LOG(INFO) << "Registered SurfaceFlinger region sampling listener";
        deathRecipient->waitForDeath();
        LOG(WARNING) << "SurfaceFlinger died; re-registering region sampling listener";
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    IPCThreadState::self()->joinThreadPool();
    return 0;
}
