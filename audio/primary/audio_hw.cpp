/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "audio_hw_sm8250"

#include <algorithm>
#include <atomic>
#include <dlfcn.h>
#include <mutex>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <tinyalsa/asoundlib.h>

namespace {

constexpr char kStockLibPath[] = "/vendor/lib/hw/audio.primary.kona.so";

constexpr int kSlotPositions0[] = {0, 1, 0, 1};
constexpr int kSlotPositions90[] = {1, 1, 0, 0};
constexpr int kSlotPositions180[] = {1, 0, 1, 0};
constexpr int kSlotPositions270[] = {0, 0, 1, 1};

std::mutex gHookLock;
std::mutex gStreamsLock;

hw_module_t* gStockModule;
bool gHasQuadSpeakerSlots;
std::atomic<bool> gBtWbsEnabled{false};
std::atomic<audio_mode_t> gAudioMode{AUDIO_MODE_NORMAL};
std::atomic<int> gUpscalerMode{-1};
int (*gStockClose)(hw_device_t*);
int (*gStockSetMode)(audio_hw_device*, audio_mode_t);
int (*gStockSetParameters)(audio_hw_device*, const char*);
char* (*gStockGetParameters)(const audio_hw_device*, const char*);
int (*gStockOpenOutputStream)(audio_hw_device*, audio_io_handle_t, audio_devices_t,
                              audio_output_flags_t, audio_config*, audio_stream_out**, const char*);
void (*gStockCloseOutputStream)(audio_hw_device*, audio_stream_out*);
std::vector<audio_stream_out*> gOutputStreams;
std::vector<audio_stream_out*> gOffloadStreams;

void setMixerValueByName(mixer* mixer, const char* name, int value) {
    const auto ctl = mixer_get_ctl_by_name(mixer, name);

    if (ctl == nullptr) {
        ALOGE("Failed to find mixer ctl for %s", name);
        return;
    }

    if (mixer_ctl_set_value(ctl, 0, value) < 0) {
        ALOGE("Failed to set ctl value %d for %s", value, name);
    }
}

bool probeQuadSpeakerSlots() {
    const auto mixer = mixer_open(0);
    if (mixer == nullptr) {
        return false;
    }

    const bool hasQuadSlots = mixer_get_ctl_by_name(mixer, "FL ASPRX1 Slot Position") != nullptr;
    mixer_close(mixer);
    return hasQuadSlots;
}

void setSlotPositions(const int* values) {
    if (!gHasQuadSpeakerSlots) {
        return;
    }

    const auto mixer = mixer_open(0);

    if (mixer == nullptr) {
        ALOGE("Failed to open mixer");
        return;
    }

    setMixerValueByName(mixer, "FL ASPRX1 Slot Position", values[0]);
    setMixerValueByName(mixer, "FR ASPRX1 Slot Position", values[1]);
    setMixerValueByName(mixer, "RL ASPRX1 Slot Position", values[2]);
    setMixerValueByName(mixer, "RR ASPRX1 Slot Position", values[3]);

    mixer_close(mixer);
}

void appendParam(std::string& dst, const char* key, const char* value) {
    if (!dst.empty()) {
        dst += ';';
    }
    dst += key;
    dst += '=';
    dst += value;
}

void forwardToOutputStreams(const std::string& kvpairs) {
    if (kvpairs.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(gStreamsLock);
    for (audio_stream_out* out : gOutputStreams) {
        if (out != nullptr && out->common.set_parameters != nullptr) {
            out->common.set_parameters(&out->common, kvpairs.c_str());
        }
    }
}

int adevSetParameters(audio_hw_device* dev, const char* kvpairs) {
    const auto parms = str_parms_create_str(kvpairs);

    if (parms == nullptr) {
        return gStockSetParameters(dev, kvpairs);
    }

    std::string params = kvpairs;
    std::string streamParams;
    bool modified = false;
    char value[32];

    if (str_parms_get_str(parms, "rotation", value, sizeof(value)) >= 0) {
        int displayRotation = -1;
        if (!strcmp(value, "0")) {
            setSlotPositions(kSlotPositions0);
            displayRotation = 0;
        } else if (!strcmp(value, "90")) {
            setSlotPositions(kSlotPositions90);
            displayRotation = 1;
        } else if (!strcmp(value, "180")) {
            setSlotPositions(kSlotPositions180);
            displayRotation = 2;
        } else if (!strcmp(value, "270")) {
            setSlotPositions(kSlotPositions270);
            displayRotation = 3;
        }

        // Replace AOSP's "rotation" with Samsung's "g_hw_display_rotation"
        // so the stock HAL updates ADSP SoundBooster's "SB rotation" control,
        // and mirror inverted-landscape orientation to "g_record_tx_inversion".
        str_parms_del(parms, "rotation");
        if (displayRotation >= 0) {
            const std::string rotStr = std::to_string(displayRotation);
            appendParam(streamParams, "g_hw_display_rotation", rotStr.c_str());
            str_parms_add_int(parms, "g_hw_display_rotation", displayRotation);
            str_parms_add_str(parms, "g_record_tx_inversion",
                              (displayRotation == 3) ? "true" : "false");
        }
        modified = true;
    }

    if (str_parms_get_str(parms, "bt_wbs", value, sizeof(value)) >= 0) {
        const bool wbsOn = !strcmp(value, "on");
        gBtWbsEnabled.store(wbsOn, std::memory_order_release);
        str_parms_del(parms, "bt_wbs");
        str_parms_add_str(parms, "g_sco_samplerate", wbsOn ? "16000" : "8000");
        modified = true;
    }

    // Stock HAL parses UHQ and upscaler keys only in sec_out_set_parameters.
    if (str_parms_get_str(parms, "l_effect_upscaler_mode", value, sizeof(value)) >= 0) {
        const int mode = atoi(value);
        if (mode >= 0 && mode <= 2) {
            gUpscalerMode.store(mode, std::memory_order_release);
            appendParam(streamParams, "l_effect_upscaler_mode", value);
        }
        str_parms_del(parms, "l_effect_upscaler_mode");
        modified = true;
    }

    if (str_parms_get_str(parms, "l_uhq_external_support_samplerate", value, sizeof(value)) >= 0) {
        appendParam(streamParams, "l_uhq_external_support_samplerate", value);
        str_parms_del(parms, "l_uhq_external_support_samplerate");
        modified = true;
    }

    if (str_parms_get_str(parms, "l_uhq_update_format", value, sizeof(value)) >= 0) {
        appendParam(streamParams, "l_uhq_update_format", value);
        str_parms_del(parms, "l_uhq_update_format");
        if (str_parms_get_str(parms, "l_uhq_wide_resolution_enable", value, sizeof(value)) >= 0) {
            appendParam(streamParams, "l_uhq_wide_resolution_enable", value);
            str_parms_del(parms, "l_uhq_wide_resolution_enable");
        }
        modified = true;
    }

    if (str_parms_get_str(parms, "l_fmradio_external_key", value, sizeof(value)) >= 0) {
        appendParam(streamParams, "l_fmradio_external_key", value);
        str_parms_del(parms, "l_fmradio_external_key");
        if (str_parms_get_str(parms, "device", value, sizeof(value)) >= 0) {
            appendParam(streamParams, "device", value);
            str_parms_del(parms, "device");
        }
        if (str_parms_get_str(parms, "enable", value, sizeof(value)) >= 0) {
            appendParam(streamParams, "enable", value);
            str_parms_del(parms, "enable");
        }
        modified = true;
    }

    if (modified) {
        const auto str = str_parms_to_str(parms);
        if (str != nullptr) {
            params = str;
            free(str);
        } else {
            params.clear();
        }
    }

    str_parms_destroy(parms);

    const int ret = (!modified || !params.empty()) ? gStockSetParameters(dev, params.c_str()) : 0;

    // Forward stream-scoped Samsung parameters (rotation, UHQ, upscaler) to
    // active output streams so sec_out_set_parameters applies them immediately.
    forwardToOutputStreams(streamParams);

    return ret;
}

char* adevGetParameters(const audio_hw_device* dev, const char* keys) {
    const auto query = str_parms_create_str(keys);
    if (query == nullptr) {
        return gStockGetParameters(dev, keys);
    }

    char value[32];
    if (str_parms_get_str(query, "bt_wbs", value, sizeof(value)) < 0) {
        str_parms_destroy(query);
        return gStockGetParameters(dev, keys);
    }

    str_parms_del(query, "bt_wbs");
    char* remainingKeys = str_parms_to_str(query);
    str_parms_destroy(query);

    str_parms* reply = nullptr;
    if (remainingKeys != nullptr && remainingKeys[0] != '\0') {
        char* stockReply = gStockGetParameters(dev, remainingKeys);
        if (stockReply != nullptr) {
            reply = str_parms_create_str(stockReply);
            free(stockReply);
        }
    }
    free(remainingKeys);

    if (reply == nullptr) {
        reply = str_parms_create();
    }
    str_parms_add_str(reply, "bt_wbs",
                      gBtWbsEnabled.load(std::memory_order_acquire) ? "on" : "off");
    char* ret = str_parms_to_str(reply);
    str_parms_destroy(reply);
    return ret;
}

bool isSoundBoosterRotationStream(audio_output_flags_t flags) {
    if (flags & AUDIO_OUTPUT_FLAG_COMPRESS_OFFLOAD) {
        return true;
    }
    if (flags & (AUDIO_OUTPUT_FLAG_DIRECT | AUDIO_OUTPUT_FLAG_INCALL_MUSIC |
                 AUDIO_OUTPUT_FLAG_MMAP_NOIRQ | AUDIO_OUTPUT_FLAG_RAW |
                 AUDIO_OUTPUT_FLAG_VOIP_RX)) {
        return false;
    }
    return true;
}

int adevOpenOutputStream(audio_hw_device* dev, audio_io_handle_t handle, audio_devices_t devices,
                         audio_output_flags_t flags, audio_config* config,
                         audio_stream_out** stream_out, const char* address) {
    // HIDL versions before 7.1 represent spatializer outputs as FAST | DEEP_BUFFER.
    // The stock HAL prioritizes FAST, whose short buffers cannot sustain the
    // software spatializer. Select its buffered PCM path instead.
    if ((flags & (AUDIO_OUTPUT_FLAG_FAST | AUDIO_OUTPUT_FLAG_DEEP_BUFFER)) ==
        (AUDIO_OUTPUT_FLAG_FAST | AUDIO_OUTPUT_FLAG_DEEP_BUFFER)) {
        flags = static_cast<audio_output_flags_t>(flags & ~AUDIO_OUTPUT_FLAG_FAST);
    }

    const int ret = gStockOpenOutputStream(dev, handle, devices, flags, config, stream_out, address);
    if (ret == 0 && stream_out != nullptr && *stream_out != nullptr) {
        bool notifyMusicActive = false;
        {
            std::lock_guard<std::mutex> lock(gStreamsLock);
            if (isSoundBoosterRotationStream(flags)) {
                gOutputStreams.push_back(*stream_out);
            }
            if (flags & AUDIO_OUTPUT_FLAG_COMPRESS_OFFLOAD) {
                notifyMusicActive = gOffloadStreams.empty();
                gOffloadStreams.push_back(*stream_out);
            }
        }
        if (notifyMusicActive) {
            gStockSetParameters(dev, "l_stream_music_active=true");
        }
        const int upscalerMode = gUpscalerMode.load(std::memory_order_acquire);
        if (upscalerMode >= 0 && (flags & AUDIO_OUTPUT_FLAG_COMPRESS_OFFLOAD) &&
            (*stream_out)->common.set_parameters != nullptr) {
            const std::string param = "l_effect_upscaler_mode=" + std::to_string(upscalerMode);
            (*stream_out)->common.set_parameters(&(*stream_out)->common, param.c_str());
        }
    }
    return ret;
}

void adevCloseOutputStream(audio_hw_device* dev, audio_stream_out* stream) {
    bool notifyMusicInactive = false;
    {
        std::lock_guard<std::mutex> lock(gStreamsLock);
        gOutputStreams.erase(std::remove(gOutputStreams.begin(), gOutputStreams.end(), stream),
                             gOutputStreams.end());
        const auto prevSize = gOffloadStreams.size();
        gOffloadStreams.erase(std::remove(gOffloadStreams.begin(), gOffloadStreams.end(), stream),
                              gOffloadStreams.end());
        notifyMusicInactive = (prevSize > 0 && gOffloadStreams.empty());
    }
    if (notifyMusicInactive) {
        gStockSetParameters(dev, "l_stream_music_active=false");
    }
    gStockCloseOutputStream(dev, stream);
}

int adevSetMode(audio_hw_device* dev, audio_mode_t mode) {
    const audio_mode_t prevMode = gAudioMode.exchange(mode, std::memory_order_acq_rel);

    if (mode == AUDIO_MODE_CALL_SCREEN && prevMode != AUDIO_MODE_CALL_SCREEN) {
        gStockSetParameters(dev, "l_screen_call=on");
    }

    const int ret = gStockSetMode(dev, mode);
    if (ret != 0) {
        gAudioMode.store(prevMode, std::memory_order_release);
        if (mode == AUDIO_MODE_CALL_SCREEN && prevMode != AUDIO_MODE_CALL_SCREEN) {
            gStockSetParameters(dev, "l_screen_call=off");
        }
        return ret;
    }

    if (prevMode == AUDIO_MODE_CALL_SCREEN && mode != AUDIO_MODE_CALL_SCREEN) {
        gStockSetParameters(dev, "l_screen_call=off");
    }

    return 0;
}

int adevClose(hw_device_t* device) {
    bool notifyMusicInactive = false;
    {
        std::lock_guard<std::mutex> lock(gStreamsLock);
        gOutputStreams.clear();
        notifyMusicInactive = !gOffloadStreams.empty();
        gOffloadStreams.clear();
    }
    if (notifyMusicInactive) {
        gStockSetParameters(reinterpret_cast<audio_hw_device*>(device),
                            "l_stream_music_active=false");
    }
    gAudioMode.store(AUDIO_MODE_NORMAL, std::memory_order_release);
    gUpscalerMode.store(-1, std::memory_order_release);
    return gStockClose(device);
}

int adevOpen(const hw_module_t* /* module */, const char* name, hw_device_t** device) {
    hw_module_t* stockModule = nullptr;
    {
        std::lock_guard<std::mutex> lock(gHookLock);
        if (gStockModule == nullptr) {
            const auto handle = dlopen(kStockLibPath, RTLD_NOW);

            if (handle == nullptr) {
                ALOGE("Failed to dlopen %s: %s", kStockLibPath, dlerror());
                return -EINVAL;
            }

            gStockModule = static_cast<hw_module_t*>(dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR));

            if (gStockModule == nullptr) {
                ALOGE("Failed to find %s in %s", HAL_MODULE_INFO_SYM_AS_STR, kStockLibPath);
                dlclose(handle);
                return -EINVAL;
            }

            gStockModule->dso = handle;
        }
        stockModule = gStockModule;
    }

    const auto ret = stockModule->methods->open(stockModule, name, device);

    if (ret != 0) {
        return ret;
    }

    // The stock HAL casts the device back to its private struct in every callback,
    // so hook the function pointers in place rather than wrapping the device.
    const auto adev = reinterpret_cast<audio_hw_device*>(*device);

    {
        std::lock_guard<std::mutex> lock(gHookLock);
        if (adev->set_parameters != adevSetParameters) {
            gHasQuadSpeakerSlots = probeQuadSpeakerSlots();
            gStockClose = adev->common.close;
            gStockSetMode = adev->set_mode;
            gStockSetParameters = adev->set_parameters;
            gStockGetParameters = adev->get_parameters;
            gStockOpenOutputStream = adev->open_output_stream;
            gStockCloseOutputStream = adev->close_output_stream;
            adev->common.close = adevClose;
            adev->set_mode = adevSetMode;
            adev->set_parameters = adevSetParameters;
            adev->get_parameters = adevGetParameters;
            adev->open_output_stream = adevOpenOutputStream;
            adev->close_output_stream = adevCloseOutputStream;
        }
    }

    return 0;
}

hw_module_methods_t gModuleMethods = {
        .open = adevOpen,
};

}  // namespace

audio_module HAL_MODULE_INFO_SYM = {
        .common =
                {
                        .tag = HARDWARE_MODULE_TAG,
                        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
                        .hal_api_version = HARDWARE_HAL_API_VERSION,
                        .id = AUDIO_HARDWARE_MODULE_ID,
                        .name = "sm8250 audio HAL wrapper",
                        .author = "The LineageOS Project",
                        .methods = &gModuleMethods,
                },
};
