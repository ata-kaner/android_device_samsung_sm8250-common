/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "SensorsSubHal.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <dlfcn.h>
#include <unistd.h>
#include <utils/SystemClock.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <utility>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_0 {
namespace subhal {
namespace implementation {
namespace aod {

namespace {

using ::android::hardware::sensors::V1_0::MetaDataEventType;
using ::android::hardware::sensors::V1_0::SensorFlagBits;
using ::android::hardware::sensors::V1_0::SensorType;

constexpr const char* kBackendLibName = "sensors.ssc.so";
constexpr const char* kSensorHubTypeString = "com.samsung.sensor.sensorhubs";
constexpr uint32_t kSensorHubType = 0x10032;

constexpr const char* kAodBrightnessSensorName = "Samsung AOD Brightness Sensor";
constexpr const char* kAodBrightnessSensorTypeString = "com.samsung.sensor.aod_brightness";
constexpr uint32_t kAodBrightnessSensorType =
        static_cast<uint32_t>(SensorType::DEVICE_PRIVATE_BASE) + 0x72;
constexpr int32_t kDefaultAodHandle = 0x20001;

constexpr const char* kPhysicalLightTypeString = "com.samsung.sensor.physical_light";
constexpr uint32_t kPhysicalLightType =
        static_cast<uint32_t>(SensorType::DEVICE_PRIVATE_BASE) + 0x3e;
constexpr const char* kAutoBrightnessSensorName = "Samsung Auto Brightness Sensor";
constexpr const char* kAutoBrightnessSensorTypeString = "com.samsung.sensor.auto_brightness";
constexpr uint32_t kAutoBrightnessSensorType =
        static_cast<uint32_t>(SensorType::DEVICE_PRIVATE_BASE) + 0x41;
constexpr int32_t kDefaultAutoBrHandle = 0x20002;

constexpr const char* kBacklightBrightnessPath = "/sys/class/backlight/panel0-backlight/brightness";
constexpr const char* kBacklightMaxPath = "/sys/class/backlight/panel0-backlight/max_brightness";
constexpr const char* kSlpiLightBrightnessPath = "/sys/class/sensors/light_sensor/brightness";
constexpr const char* kScreenLumaProp = "sys.als.screen_luma";
constexpr const char* kPersistLeakCoeffProp = "persist.vendor.als.leak_coeff";
constexpr const char* kDefaultLeakCoeffProp = "ro.vendor.sensors.als_leak_coeff";
constexpr const char* kSlpiBrFeedProp = "persist.vendor.als.slpi_br_feed";
constexpr const char* kAlsDebugProp = "persist.vendor.als.debug";
constexpr float kFallbackLeakCoeff = 0.06f;
constexpr float kMinLuxDelta = 0.5f;

struct BrightnessNitPoint {
    float norm;
    float nits;
};

// Matches r8q configs/display/displayconfig.xml screenBrightnessMap (0..486 -> 2..800 nits).
constexpr std::array<BrightnessNitPoint, 15> kScreenBrightnessMap = {{
        {0.0000f, 2.0f},
        {0.0082f, 4.4f},
        {0.0185f, 6.9f},
        {0.0247f, 10.3f},
        {0.0658f, 30.6f},
        {0.2016f, 124.7f},
        {0.3457f, 249.4f},
        {0.4733f, 372.0f},
        {0.5103f, 407.5f},
        {0.5185f, 415.2f},
        {0.5247f, 420.0f},
        {0.5267f, 444.7f},
        {0.5329f, 449.3f},
        {0.5494f, 461.5f},
        {1.0000f, 800.0f},
}};

bool readIntFromFile(const char* path, int32_t* outValue) {
    std::string content;
    if (!::android::base::ReadFileToString(path, &content)) {
        return false;
    }
    char* end = nullptr;
    const long val = std::strtol(content.c_str(), &end, 10);
    if (end == content.c_str()) {
        return false;
    }
    *outValue = static_cast<int32_t>(val);
    return true;
}

float backlightToNits(int32_t blLevel, int32_t maxBl) {
    if (blLevel <= 0 || maxBl <= 0) {
        return 0.0f;
    }
    const float norm = std::clamp(static_cast<float>(blLevel) / static_cast<float>(maxBl),
                                  0.0f, 1.0f);
    for (size_t i = 1; i < kScreenBrightnessMap.size(); ++i) {
        if (norm <= kScreenBrightnessMap[i].norm) {
            const auto& p0 = kScreenBrightnessMap[i - 1];
            const auto& p1 = kScreenBrightnessMap[i];
            const float span = p1.norm - p0.norm;
            if (span <= 0.0f) {
                return p1.nits;
            }
            const float t = (norm - p0.norm) / span;
            return p0.nits + t * (p1.nits - p0.nits);
        }
    }
    return kScreenBrightnessMap.back().nits;
}

float readLeakCoeff() {
    std::string prop = ::android::base::GetProperty(kPersistLeakCoeffProp, "");
    if (prop.empty()) {
        prop = ::android::base::GetProperty(kDefaultLeakCoeffProp, "");
    }
    if (prop.empty()) {
        return kFallbackLeakCoeff;
    }
    char* end = nullptr;
    const float val = std::strtof(prop.c_str(), &end);
    if (end == prop.c_str() || !std::isfinite(val) || val < 0.0f) {
        return kFallbackLeakCoeff;
    }
    return val;
}

float readScreenLuma() {
    const int scaled = ::android::base::GetIntProperty(kScreenLumaProp, -1);
    if (scaled < 0) {
        return 0.5f;
    }
    return std::clamp(static_cast<float>(scaled) / 1000.0f, 0.0f, 1.0f);
}

// Samsung SensorHub / DevicePhysicalContextMonitor (DPCM) protocol constants.
constexpr uint8_t kInstLibAdd = 0xB1;
constexpr uint8_t kInstLibRemove = 0xB2;
constexpr uint8_t kInstLibPutValue = 0xC1;
constexpr uint8_t kCategorySetProperty = 0x17;
constexpr uint8_t kTypeDpcm = 0x38;

// DPCM property sub-commands (DevicePhysicalContextMonitorRunner.setPropertyValue):
//   property 83 (dataType 0x03, sub 0x01): brightness control mode (3 = 4-step auto brightness)
//   property 87/88 (dataType 0x04): scenario ON/OFF bitmasks (0x00 ON / 0x7F OFF disables
//   unrelated pocket/overturn/prox scenarios on SLPI while keeping AOD lux bucketing active).
constexpr uint8_t kDpcmDataTypeConfig = 0x03;
constexpr uint8_t kDpcmDataTypeScenario = 0x04;
constexpr uint8_t kDpcmConfigBrightnessMode = 0x01;
constexpr uint8_t kDpcmBrightnessAuto4Step = 0x03;
constexpr uint8_t kDpcmScenarioEnable = 0x01;
constexpr uint8_t kDpcmScenarioDisable = 0x02;
constexpr uint8_t kDpcmAllScenariosMask = 0x7F;

// Incoming DPCM event header and brightness fields:
//   [0]=0x01 (INST_LIBRARY), [1]=0x01 (TYPE_LIBRARY), [2]=0x38 (DPCM),
//   [3]=0x01 (sub-type), [4]=0x01 (aodStatusList),
//   [5]=AODStatus (101..104 -> AOSP doze brightness buckets 1..4),
//   [6]=AODReason (12 = brightness change).
constexpr uint8_t kEvtInstLibrary = 0x01;
constexpr uint8_t kEvtTypeLibrary = 0x01;
constexpr uint8_t kEvtDpcmSubType = 0x01;
constexpr uint8_t kEvtDpcmMsgStatus = 0x01;
constexpr uint8_t kEvtAodReasonBrightness = 12;
constexpr uint8_t kEvtAodBrightnessMin = 101;
constexpr uint8_t kEvtAodBrightnessMax = 104;
constexpr int32_t kAodBucketBase = 1;

// Single-packet SensorHubDataWriter fast-path payload limit (< 56 bytes).
constexpr size_t kMaxSinglePacketPayload = 55;

using SensorsHalGetSubHalFunc = ISensorsSubHal* (*)(uint32_t*);

bool parseAodBrightnessEvent(const Event& ev, int32_t* outBucket) {
    const uint8_t* data = reinterpret_cast<const uint8_t*>(ev.u.data.data());
    uint32_t totalLen = 0;
    uint16_t startIdx = 0;
    uint16_t endIdx = 0;
    std::memcpy(&totalLen, data, sizeof(totalLen));
    std::memcpy(&startIdx, data + 4, sizeof(startIdx));
    std::memcpy(&endIdx, data + 6, sizeof(endIdx));

    if (startIdx != 0 || endIdx < startIdx) {
        return false;
    }

    const uint32_t packetLen = static_cast<uint32_t>(endIdx - startIdx + 1);
    if (packetLen < 7 || packetLen > 56) {
        return false;
    }

    const uint8_t* raw = data + 8;
    if (raw[0] != kEvtInstLibrary || raw[1] != kEvtTypeLibrary || raw[2] != kTypeDpcm ||
        raw[3] != kEvtDpcmSubType || raw[4] != kEvtDpcmMsgStatus) {
        return false;
    }

    const uint8_t aodStatus = raw[5];
    const uint8_t aodReason = raw[6];
    if (aodReason != kEvtAodReasonBrightness || aodStatus < kEvtAodBrightnessMin ||
        aodStatus > kEvtAodBrightnessMax) {
        return false;
    }

    *outBucket = static_cast<int32_t>(aodStatus - kEvtAodBrightnessMin) + kAodBucketBase;
    return true;
}

}  // namespace

SensorsSubHal::SensorsSubHal()
    : mLibHandle(dlopen(kBackendLibName, RTLD_NOW),
                 [](void* handle) {
                     if (handle != nullptr) {
                         dlclose(handle);
                     }
                 }),
      mBackendCallback(new BackendCallback(this)) {
    if (!mLibHandle) {
        LOG(FATAL) << "dlopen " << kBackendLibName << " failed: " << dlerror();
    }

    auto getSubHal = reinterpret_cast<SensorsHalGetSubHalFunc>(
            dlsym(mLibHandle.get(), "sensorsHalGetSubHal"));
    if (getSubHal == nullptr) {
        LOG(FATAL) << "sensorsHalGetSubHal is missing from " << kBackendLibName;
    }

    uint32_t version = 0;
    mBackend = getSubHal(&version);
    if (mBackend == nullptr || version != SUB_HAL_2_0_VERSION) {
        LOG(FATAL) << "sensorsHalGetSubHal failed for " << kBackendLibName
                   << ::android::base::StringPrintf(" (version=0x%x)", version);
    }

    LOG(INFO) << "Loaded backend sub-HAL " << kBackendLibName << " (" << mBackend->getName() << ")";

    int32_t maxBl = 0;
    if (readIntFromFile(kBacklightMaxPath, &maxBl) && maxBl > 0) {
        mMaxBacklight = maxBl;
    }
}

SensorInfo SensorsSubHal::buildAodSensorInfo(int32_t handle) const {
    SensorInfo info = {};
    info.sensorHandle = handle;
    info.name = kAodBrightnessSensorName;
    info.vendor = "The LineageOS Project";
    info.version = 1;
    info.type = static_cast<SensorType>(kAodBrightnessSensorType);
    info.typeAsString = kAodBrightnessSensorTypeString;
    info.maxRange = 4.0f;
    info.resolution = 1.0f;
    info.power = 0.05f;
    info.minDelay = 0;
    info.fifoReservedEventCount = 0;
    info.fifoMaxEventCount = 0;
    info.requiredPermission = "";
    info.maxDelay = 0;
    info.flags = static_cast<uint32_t>(SensorFlagBits::WAKE_UP) |
                 static_cast<uint32_t>(SensorFlagBits::ON_CHANGE_MODE);
    return info;
}

SensorInfo SensorsSubHal::buildAutoBrightnessSensorInfo(int32_t handle,
                                                        const SensorInfo& baseLight) const {
    SensorInfo info = baseLight;
    info.sensorHandle = handle;
    info.name = kAutoBrightnessSensorName;
    info.vendor = "The LineageOS Project";
    info.version = 1;
    info.type = static_cast<SensorType>(kAutoBrightnessSensorType);
    info.typeAsString = kAutoBrightnessSensorTypeString;
    info.requiredPermission = "";
    info.flags = static_cast<uint32_t>(SensorFlagBits::ON_CHANGE_MODE);
    return info;
}

Return<void> SensorsSubHal::getSensorsList(ISensors::getSensorsList_cb callback) {
    return mBackend->getSensorsList([&](const hidl_vec<SensorInfo>& source) {
        std::vector<SensorInfo> sensors;
        sensors.reserve(source.size() + 2);

        int32_t sensorHubHandle = -1;
        int32_t physicalLightHandle = -1;
        bool hasNativeAutoBr = false;
        SensorInfo physicalLightInfo = {};
        int32_t maxHandle = 0;
        for (const auto& sensor : source) {
            sensors.push_back(sensor);
            maxHandle = std::max(maxHandle, sensor.sensorHandle);
            if (static_cast<uint32_t>(sensor.type) == kSensorHubType ||
                sensor.typeAsString == kSensorHubTypeString) {
                sensorHubHandle = sensor.sensorHandle;
            }
            if (static_cast<uint32_t>(sensor.type) == kPhysicalLightType ||
                sensor.typeAsString == kPhysicalLightTypeString) {
                physicalLightHandle = sensor.sensorHandle;
                physicalLightInfo = sensor;
            }
            if (static_cast<uint32_t>(sensor.type) == kAutoBrightnessSensorType ||
                sensor.typeAsString == kAutoBrightnessSensorTypeString) {
                hasNativeAutoBr = true;
            }
        }

        if (sensorHubHandle >= 0) {
            const int32_t aodHandle = std::max(maxHandle + 1, kDefaultAodHandle);
            maxHandle = std::max(maxHandle, aodHandle);
            {
                std::lock_guard<std::mutex> lock(mStateMutex);
                mSensorHubHandle = sensorHubHandle;
                mAodHandle = aodHandle;
            }
            sensors.push_back(buildAodSensorInfo(aodHandle));
            LOG(INFO) << "Exposed " << kAodBrightnessSensorTypeString
                      << ::android::base::StringPrintf(" (handle=0x%x, sensorHubHandle=0x%x)",
                                                       aodHandle, sensorHubHandle);
        } else {
            LOG(WARNING) << "Backend " << kBackendLibName << " did not expose "
                         << kSensorHubTypeString << "; AOD brightness sensor disabled";
        }

        if (physicalLightHandle >= 0 && !hasNativeAutoBr) {
            const int32_t autoBrHandle = std::max(maxHandle + 1, kDefaultAutoBrHandle);
            {
                std::lock_guard<std::mutex> lock(mStateMutex);
                mPhysicalLightHandle = physicalLightHandle;
                mAutoBrHandle = autoBrHandle;
            }
            sensors.push_back(buildAutoBrightnessSensorInfo(autoBrHandle, physicalLightInfo));
            LOG(INFO) << "Exposed " << kAutoBrightnessSensorTypeString
                      << ::android::base::StringPrintf(" (handle=0x%x, physicalLightHandle=0x%x)",
                                                       autoBrHandle, physicalLightHandle);
        }

        callback(sensors);
    });
}

Return<Result> SensorsSubHal::setOperationMode(OperationMode mode) {
    return mBackend->setOperationMode(mode);
}

Result SensorsSubHal::injectHubCommand(int32_t hubHandle, const std::vector<uint8_t>& payload) {
    if (hubHandle < 0 || payload.empty() || payload.size() > kMaxSinglePacketPayload) {
        return Result::BAD_VALUE;
    }

    Event ev = {};
    ev.timestamp = ::android::elapsedRealtimeNano();
    ev.sensorHandle = hubHandle;
    ev.sensorType = static_cast<SensorType>(kSensorHubType);

    uint8_t* dst = reinterpret_cast<uint8_t*>(ev.u.data.data());
    const uint32_t mode = 0;
    const uint32_t len = static_cast<uint32_t>(payload.size());
    std::memcpy(dst, &mode, sizeof(mode));
    std::memcpy(dst + 4, &len, sizeof(len));
    std::memcpy(dst + 8, payload.data(), payload.size());

    return mBackend->injectSensorData(ev);
}

Result SensorsSubHal::activateAod(bool enabled) {
    std::lock_guard<std::mutex> controlLock(mControlMutex);

    int32_t hubHandle = -1;
    bool needHubActivate = false;
    bool needHubDeactivate = false;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        hubHandle = mSensorHubHandle;
        if (hubHandle < 0) {
            return Result::INVALID_OPERATION;
        }
        if (mAodEnabled == enabled) {
            return Result::OK;
        }
        mAodEnabled = enabled;
        mLastBucket = -1;
        needHubActivate = enabled && !mExternalHubEnabled;
        needHubDeactivate = !enabled && !mExternalHubEnabled;
    }

    if (enabled) {
        if (needHubActivate) {
            Result r = mBackend->activate(hubHandle, true);
            if (r != Result::OK) {
                LOG(ERROR) << "Failed to activate SensorHub handle " << hubHandle << ": "
                           << static_cast<int32_t>(r);
                std::lock_guard<std::mutex> lock(mStateMutex);
                mAodEnabled = false;
                return r;
            }
        }

        std::time_t now = std::time(nullptr);
        std::tm utc = {};
        gmtime_r(&now, &utc);

        // 1. Enable SLPI DPCM ("aod") algorithm.
        Result r = injectHubCommand(
                hubHandle, {kInstLibAdd, kTypeDpcm, 0x00, static_cast<uint8_t>(utc.tm_hour),
                            static_cast<uint8_t>(utc.tm_min), static_cast<uint8_t>(utc.tm_sec)});
        if (r != Result::OK) {
            LOG(ERROR) << "Failed to enable SLPI AOD algorithm: " << static_cast<int32_t>(r);
            if (needHubActivate) {
                (void)mBackend->activate(hubHandle, false);
            }
            std::lock_guard<std::mutex> lock(mStateMutex);
            mAodEnabled = false;
            return r;
        }

        // 2. Enable 4-step AOD auto brightness (buckets 0..3 -> AODStatus 101..104, reason 12).
        (void)injectHubCommand(
                hubHandle, {kInstLibPutValue, kCategorySetProperty, kTypeDpcm, kDpcmDataTypeConfig,
                            kDpcmConfigBrightnessMode, 0x00, kDpcmBrightnessAuto4Step});

        // 3. Disable unrelated pocket/overturn/prox scenarios on SLPI; keep brightness active.
        (void)injectHubCommand(
                hubHandle, {kInstLibPutValue, kCategorySetProperty, kTypeDpcm,
                            kDpcmDataTypeScenario, 0x00, 0x00, 0x00, 0x00, kDpcmScenarioEnable});
        (void)injectHubCommand(hubHandle, {kInstLibPutValue, kCategorySetProperty, kTypeDpcm,
                                           kDpcmDataTypeScenario, 0x00, 0x00, 0x00,
                                           kDpcmAllScenariosMask, kDpcmScenarioDisable});

        LOG(INFO) << "Activated SLPI AOD brightness sensor";
        return Result::OK;
    }

    // Disable SLPI DPCM ("aod") algorithm.
    (void)injectHubCommand(hubHandle, {kInstLibRemove, kTypeDpcm, 0x00, 0x00});
    if (needHubDeactivate) {
        (void)mBackend->activate(hubHandle, false);
    }

    LOG(INFO) << "Deactivated SLPI AOD brightness sensor";
    return Result::OK;
}

Result SensorsSubHal::activateAutoBrightness(bool enabled) {
    std::lock_guard<std::mutex> controlLock(mControlMutex);

    int32_t physHandle = -1;
    bool needActivate = false;
    bool needDeactivate = false;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        physHandle = mPhysicalLightHandle;
        if (physHandle < 0) {
            return Result::INVALID_OPERATION;
        }
        if (mAutoBrEnabled == enabled) {
            return Result::OK;
        }
        mAutoBrEnabled = enabled;
        mLastOutLux = -1.0f;
        mLastSlpiBr = -1;
        needActivate = enabled && !mExternalPhysLightEnabled;
        needDeactivate = !enabled && !mExternalPhysLightEnabled;
    }

    if (enabled) {
        if (needActivate) {
            Result r = mBackend->activate(physHandle, true);
            if (r != Result::OK) {
                LOG(ERROR) << "Failed to activate physical_light handle " << physHandle << ": "
                           << static_cast<int32_t>(r);
                std::lock_guard<std::mutex> lock(mStateMutex);
                mAutoBrEnabled = false;
                return r;
            }
        }
        int32_t blLevel = 0;
        if (readIntFromFile(kBacklightBrightnessPath, &blLevel)) {
            maybeFeedSlpiBrightness(blLevel);
        }
        LOG(INFO) << "Activated compensated auto brightness sensor";
        return Result::OK;
    }

    if (needDeactivate) {
        (void)mBackend->activate(physHandle, false);
    }
    LOG(INFO) << "Deactivated compensated auto brightness sensor";
    return Result::OK;
}

void SensorsSubHal::maybeFeedSlpiBrightness(int32_t blLevel) {
    if (!::android::base::GetBoolProperty(kSlpiBrFeedProp, true)) {
        return;
    }
    const int32_t slpiBr = std::clamp(blLevel, 0, 255);
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        if (slpiBr == mLastSlpiBr) {
            return;
        }
        mLastSlpiBr = slpiBr;
    }
    const std::string payload = ::android::base::StringPrintf("%03d\n", slpiBr);
    if (!::android::base::WriteStringToFile(payload, kSlpiLightBrightnessPath)) {
        PLOG(WARNING) << "Failed to write SLPI light brightness (" << slpiBr << ") to "
                      << kSlpiLightBrightnessPath;
    }
}

float SensorsSubHal::compensateLux(float rawLux, int32_t* outBl, float* outNits, float* outLuma,
                                   float* outBleed, float* outCoeff) {
    int32_t blLevel = 0;
    if (!readIntFromFile(kBacklightBrightnessPath, &blLevel)) {
        blLevel = 0;
    }
    maybeFeedSlpiBrightness(blLevel);

    int32_t maxBl = 486;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        maxBl = mMaxBacklight;
    }
    const float nits = backlightToNits(blLevel, maxBl);
    const float luma = readScreenLuma();
    const float coeff = readLeakCoeff();
    const float bleed = nits * luma * coeff;
    const float compensated = std::max(0.0f, rawLux - bleed);

    *outBl = blLevel;
    *outNits = nits;
    *outLuma = luma;
    *outBleed = bleed;
    *outCoeff = coeff;
    return compensated;
}

Return<Result> SensorsSubHal::activate(int32_t sensorHandle, bool enabled) {
    int32_t aodHandle = -1;
    int32_t hubHandle = -1;
    int32_t autoBrHandle = -1;
    int32_t physHandle = -1;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        aodHandle = mAodHandle;
        hubHandle = mSensorHubHandle;
        autoBrHandle = mAutoBrHandle;
        physHandle = mPhysicalLightHandle;
    }

    if (sensorHandle == aodHandle && aodHandle >= 0) {
        return activateAod(enabled);
    }

    if (sensorHandle == autoBrHandle && autoBrHandle >= 0) {
        return activateAutoBrightness(enabled);
    }

    if (sensorHandle == hubHandle && hubHandle >= 0) {
        std::lock_guard<std::mutex> controlLock(mControlMutex);
        bool forwardToBackend = true;
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            mExternalHubEnabled = enabled;
            if (!enabled && mAodEnabled) {
                // Keep SensorHub active while AOD brightness owns SLPI DPCM.
                forwardToBackend = false;
            }
        }
        if (forwardToBackend) {
            return mBackend->activate(sensorHandle, enabled);
        }
        return Result::OK;
    }

    if (sensorHandle == physHandle && physHandle >= 0) {
        std::lock_guard<std::mutex> controlLock(mControlMutex);
        bool forwardToBackend = true;
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            mExternalPhysLightEnabled = enabled;
            if (!enabled && mAutoBrEnabled) {
                // Keep physical_light active while auto_brightness consumes it.
                forwardToBackend = false;
            }
        }
        if (forwardToBackend) {
            return mBackend->activate(sensorHandle, enabled);
        }
        return Result::OK;
    }

    return mBackend->activate(sensorHandle, enabled);
}

Return<Result> SensorsSubHal::batch(int32_t sensorHandle, int64_t samplingPeriodNs,
                                    int64_t maxReportLatencyNs) {
    int32_t aodHandle = -1;
    int32_t autoBrHandle = -1;
    int32_t physHandle = -1;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        aodHandle = mAodHandle;
        autoBrHandle = mAutoBrHandle;
        physHandle = mPhysicalLightHandle;
    }
    if (sensorHandle == aodHandle && aodHandle >= 0) {
        return Result::OK;
    }
    if (sensorHandle == autoBrHandle && autoBrHandle >= 0 && physHandle >= 0) {
        return mBackend->batch(physHandle, samplingPeriodNs, maxReportLatencyNs);
    }
    return mBackend->batch(sensorHandle, samplingPeriodNs, maxReportLatencyNs);
}

Result SensorsSubHal::flushSyntheticSensor(int32_t handle, bool enabled) {
    if (!enabled || handle < 0) {
        return Result::BAD_VALUE;
    }

    sp<IHalProxyCallback> callback;
    {
        std::lock_guard<std::mutex> lock(mCallbackMutex);
        callback = mHalProxyCallback;
    }
    if (callback == nullptr) {
        return Result::INVALID_OPERATION;
    }

    Event ev = {};
    ev.timestamp = 0;
    ev.sensorHandle = handle;
    ev.sensorType = SensorType::META_DATA;
    ev.u.meta.what = MetaDataEventType::META_DATA_FLUSH_COMPLETE;
    std::vector<Event> events = {ev};
    callback->postEvents(events, callback->createScopedWakelock(false));
    return Result::OK;
}

Return<Result> SensorsSubHal::flush(int32_t sensorHandle) {
    int32_t aodHandle = -1;
    bool aodEnabled = false;
    int32_t autoBrHandle = -1;
    bool autoBrEnabled = false;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        aodHandle = mAodHandle;
        aodEnabled = mAodEnabled;
        autoBrHandle = mAutoBrHandle;
        autoBrEnabled = mAutoBrEnabled;
    }
    if (sensorHandle == aodHandle && aodHandle >= 0) {
        return flushSyntheticSensor(aodHandle, aodEnabled);
    }
    if (sensorHandle == autoBrHandle && autoBrHandle >= 0) {
        return flushSyntheticSensor(autoBrHandle, autoBrEnabled);
    }
    return mBackend->flush(sensorHandle);
}

Return<Result> SensorsSubHal::injectSensorData(const Event& event) {
    int32_t aodHandle = -1;
    int32_t autoBrHandle = -1;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        aodHandle = mAodHandle;
        autoBrHandle = mAutoBrHandle;
    }
    if ((event.sensorHandle == aodHandle && aodHandle >= 0) ||
        (event.sensorHandle == autoBrHandle && autoBrHandle >= 0)) {
        return Result::INVALID_OPERATION;
    }
    return mBackend->injectSensorData(event);
}

Return<void> SensorsSubHal::registerDirectChannel(const SharedMemInfo& mem,
                                                  ISensors::registerDirectChannel_cb callback) {
    return mBackend->registerDirectChannel(mem, callback);
}

Return<Result> SensorsSubHal::unregisterDirectChannel(int32_t channelHandle) {
    return mBackend->unregisterDirectChannel(channelHandle);
}

Return<void> SensorsSubHal::configDirectReport(int32_t sensorHandle, int32_t channelHandle,
                                               RateLevel rate,
                                               ISensors::configDirectReport_cb callback) {
    int32_t aodHandle = -1;
    int32_t autoBrHandle = -1;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        aodHandle = mAodHandle;
        autoBrHandle = mAutoBrHandle;
    }
    if ((sensorHandle == aodHandle && aodHandle >= 0) ||
        (sensorHandle == autoBrHandle && autoBrHandle >= 0)) {
        callback(Result::BAD_VALUE, 0);
        return Void();
    }
    return mBackend->configDirectReport(sensorHandle, channelHandle, rate, callback);
}

std::string SensorsSubHal::dumpState() const {
    std::lock_guard<std::mutex> lock(mStateMutex);
    return ::android::base::StringPrintf(
            "Samsung AOD Brightness Sensor (SLPI DPCM):\n"
            "  aod_handle: 0x%x\n"
            "  sensorhub_handle: 0x%x\n"
            "  aod_enabled: %d\n"
            "  external_hub_enabled: %d\n"
            "  last_bucket: %d\n"
            "Samsung Auto Brightness Sensor (Screen-Luminance Compensated):\n"
            "  auto_br_handle: 0x%x\n"
            "  physical_light_handle: 0x%x\n"
            "  auto_br_enabled: %d\n"
            "  external_phys_light_enabled: %d\n"
            "  max_backlight: %d\n"
            "  last_bl_level: %d\n"
            "  last_slpi_br: %d\n"
            "  last_nits: %.1f\n"
            "  last_luma: %.3f\n"
            "  last_leak_coeff: %.4f\n"
            "  last_bleed_lux: %.2f\n"
            "  last_raw_lux: %.2f\n"
            "  last_out_lux: %.2f\n",
            mAodHandle, mSensorHubHandle, mAodEnabled ? 1 : 0, mExternalHubEnabled ? 1 : 0,
            mLastBucket, mAutoBrHandle, mPhysicalLightHandle, mAutoBrEnabled ? 1 : 0,
            mExternalPhysLightEnabled ? 1 : 0, mMaxBacklight, mLastBlLevel, mLastSlpiBr, mLastNits,
            mLastLuma, mLastLeakCoeff, mLastBleedLux, mLastRawLux, mLastOutLux);
}

Return<void> SensorsSubHal::debug(const hidl_handle& fd, const hidl_vec<hidl_string>& args) {
    if (fd.getNativeHandle() != nullptr && fd->numFds >= 1) {
        int dupFd = dup(fd->data[0]);
        if (dupFd >= 0) {
            if (FILE* out = fdopen(dupFd, "w"); out != nullptr) {
                std::string dump = dumpState();
                std::fwrite(dump.data(), 1, dump.size(), out);
                std::fclose(out);
            } else {
                close(dupFd);
            }
        }
    }
    return mBackend->debug(fd, args);
}

const std::string SensorsSubHal::getName() {
    return "Samsung-AOD-SubHAL";
}

Return<Result> SensorsSubHal::initialize(const sp<IHalProxyCallback>& halProxyCallback) {
    {
        std::lock_guard<std::mutex> controlLock(mControlMutex);
        int32_t hubHandle = -1;
        bool wasAodEnabled = false;
        int32_t physHandle = -1;
        bool wasAutoBrEnabled = false;
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            hubHandle = mSensorHubHandle;
            wasAodEnabled = mAodEnabled;
            mAodEnabled = false;
            mExternalHubEnabled = false;
            mLastBucket = -1;

            physHandle = mPhysicalLightHandle;
            wasAutoBrEnabled = mAutoBrEnabled;
            mAutoBrEnabled = false;
            mExternalPhysLightEnabled = false;
            mLastOutLux = -1.0f;
            mLastSlpiBr = -1;
        }
        if (wasAodEnabled && hubHandle >= 0) {
            (void)injectHubCommand(hubHandle, {kInstLibRemove, kTypeDpcm, 0x00, 0x00});
            (void)mBackend->activate(hubHandle, false);
        }
        if (wasAutoBrEnabled && physHandle >= 0) {
            (void)mBackend->activate(physHandle, false);
        }
    }

    {
        std::lock_guard<std::mutex> lock(mCallbackMutex);
        mHalProxyCallback = halProxyCallback;
    }
    return mBackend->initialize(mBackendCallback);
}

void SensorsSubHal::forwardBackendEvents(const std::vector<Event>& events,
                                         ScopedWakelock wakelock) {
    sp<IHalProxyCallback> callback;
    {
        std::lock_guard<std::mutex> lock(mCallbackMutex);
        callback = mHalProxyCallback;
    }
    if (callback == nullptr) {
        return;
    }

    int32_t aodHandle = -1;
    int32_t hubHandle = -1;
    bool aodEnabled = false;
    bool externalHubEnabled = false;
    int32_t autoBrHandle = -1;
    int32_t physHandle = -1;
    bool autoBrEnabled = false;
    bool externalPhysEnabled = false;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        aodHandle = mAodHandle;
        hubHandle = mSensorHubHandle;
        aodEnabled = mAodEnabled;
        externalHubEnabled = mExternalHubEnabled;
        autoBrHandle = mAutoBrHandle;
        physHandle = mPhysicalLightHandle;
        autoBrEnabled = mAutoBrEnabled;
        externalPhysEnabled = mExternalPhysLightEnabled;
    }

    std::vector<Event> aodEvents;
    std::vector<Event> autoBrEvents;
    std::vector<Event> forwarded;
    forwarded.reserve(events.size());

    for (const auto& ev : events) {
        if (static_cast<uint32_t>(ev.sensorType) == kSensorHubType ||
            (hubHandle >= 0 && ev.sensorHandle == hubHandle)) {
            if (static_cast<uint32_t>(ev.sensorType) == kSensorHubType && aodEnabled &&
                aodHandle >= 0) {
                int32_t bucket = -1;
                if (parseAodBrightnessEvent(ev, &bucket)) {
                    bool shouldEmit = false;
                    {
                        std::lock_guard<std::mutex> lock(mStateMutex);
                        if (mAodEnabled && bucket != mLastBucket) {
                            mLastBucket = bucket;
                            shouldEmit = true;
                        }
                    }
                    if (shouldEmit) {
                        Event aodEv = {};
                        aodEv.timestamp =
                                ev.timestamp != 0 ? ev.timestamp : ::android::elapsedRealtimeNano();
                        aodEv.sensorHandle = aodHandle;
                        aodEv.sensorType = static_cast<SensorType>(kAodBrightnessSensorType);
                        aodEv.u.scalar = static_cast<float>(bucket);
                        aodEvents.push_back(aodEv);
                        LOG(INFO) << "SLPI AOD brightness bucket -> " << bucket;
                    }
                }
            }
            if (externalHubEnabled) {
                forwarded.push_back(ev);
            }
            continue;
        }

        if (static_cast<uint32_t>(ev.sensorType) == kPhysicalLightType ||
            (physHandle >= 0 && ev.sensorHandle == physHandle)) {
            if (static_cast<uint32_t>(ev.sensorType) == kPhysicalLightType && autoBrEnabled &&
                autoBrHandle >= 0) {
                const float rawLux = ev.u.data[0];
                // Ignore Samsung Cam Lux sentinel values (-1.0f / -2.0f).
                if (std::isfinite(rawLux) && rawLux >= 0.0f) {
                    int32_t blLevel = 0;
                    float nits = 0.0f;
                    float luma = 0.5f;
                    float bleed = 0.0f;
                    float coeff = kFallbackLeakCoeff;
                    const float outLux =
                            compensateLux(rawLux, &blLevel, &nits, &luma, &bleed, &coeff);

                    bool shouldEmit = false;
                    {
                        std::lock_guard<std::mutex> lock(mStateMutex);
                        mLastRawLux = rawLux;
                        mLastBlLevel = blLevel;
                        mLastNits = nits;
                        mLastLuma = luma;
                        mLastBleedLux = bleed;
                        mLastLeakCoeff = coeff;
                        if (mAutoBrEnabled &&
                            (mLastOutLux < 0.0f || std::fabs(outLux - mLastOutLux) >= kMinLuxDelta ||
                             (outLux == 0.0f && mLastOutLux != 0.0f))) {
                            mLastOutLux = outLux;
                            shouldEmit = true;
                        }
                    }
                    if (shouldEmit) {
                        Event brEv = {};
                        brEv.timestamp =
                                ev.timestamp != 0 ? ev.timestamp : ::android::elapsedRealtimeNano();
                        brEv.sensorHandle = autoBrHandle;
                        brEv.sensorType = static_cast<SensorType>(kAutoBrightnessSensorType);
                        brEv.u.scalar = outLux;
                        autoBrEvents.push_back(brEv);

                        if (::android::base::GetBoolProperty(kAlsDebugProp, false)) {
                            LOG(INFO) << ::android::base::StringPrintf(
                                    "ALS comp: raw=%.1f bl=%d nits=%.1f luma=%.3f coeff=%.4f "
                                    "bleed=%.1f -> out=%.1f",
                                    rawLux, blLevel, nits, luma, coeff, bleed, outLux);
                        }
                    }
                }
            }
            if (externalPhysEnabled) {
                forwarded.push_back(ev);
            }
            continue;
        }

        forwarded.push_back(ev);
    }

    if (!aodEvents.empty()) {
        callback->postEvents(aodEvents, callback->createScopedWakelock(true));
    }
    if (!autoBrEvents.empty()) {
        callback->postEvents(autoBrEvents, callback->createScopedWakelock(false));
    }
    if (!forwarded.empty()) {
        callback->postEvents(forwarded, std::move(wakelock));
    }
}

ScopedWakelock SensorsSubHal::createBackendWakelock(bool lock) {
    sp<IHalProxyCallback> callback;
    {
        std::lock_guard<std::mutex> lockGuard(mCallbackMutex);
        callback = mHalProxyCallback;
    }
    CHECK(callback != nullptr);
    return callback->createScopedWakelock(lock);
}

Return<void> SensorsSubHal::forwardDynamicSensorsConnected(
        const hidl_vec<SensorInfo>& sensorInfos) {
    sp<IHalProxyCallback> callback;
    {
        std::lock_guard<std::mutex> lock(mCallbackMutex);
        callback = mHalProxyCallback;
    }
    if (callback != nullptr) {
        return callback->onDynamicSensorsConnected(sensorInfos);
    }
    return Void();
}

Return<void> SensorsSubHal::forwardDynamicSensorsDisconnected(
        const hidl_vec<int32_t>& sensorHandles) {
    sp<IHalProxyCallback> callback;
    {
        std::lock_guard<std::mutex> lock(mCallbackMutex);
        callback = mHalProxyCallback;
    }
    if (callback != nullptr) {
        return callback->onDynamicSensorsDisconnected(sensorHandles);
    }
    return Void();
}

Return<void> SensorsSubHal::BackendCallback::onDynamicSensorsConnected(
        const hidl_vec<SensorInfo>& sensorInfos) {
    return mParent->forwardDynamicSensorsConnected(sensorInfos);
}

Return<void> SensorsSubHal::BackendCallback::onDynamicSensorsDisconnected(
        const hidl_vec<int32_t>& sensorHandles) {
    return mParent->forwardDynamicSensorsDisconnected(sensorHandles);
}

void SensorsSubHal::BackendCallback::postEvents(const std::vector<Event>& events,
                                                ScopedWakelock wakelock) {
    mParent->forwardBackendEvents(events, std::move(wakelock));
}

ScopedWakelock SensorsSubHal::BackendCallback::createScopedWakelock(bool lock) {
    return mParent->createBackendWakelock(lock);
}

}  // namespace aod
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_0
}  // namespace sensors
}  // namespace hardware
}  // namespace android

ISensorsSubHal* sensorsHalGetSubHal(uint32_t* version) {
    static ::android::hardware::sensors::V2_0::subhal::implementation::aod::SensorsSubHal subHal;
    *version = SUB_HAL_2_0_VERSION;
    return &subHal;
}
