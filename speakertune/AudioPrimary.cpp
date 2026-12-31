/*
 * SPDX-FileCopyrightText: 2026 Markus Schmidt
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Primary audio HAL that puts the speaker correction in front of the stock one.
 *
 * It loads the stock HAL and replaces a few entries in the function tables that the stock HAL
 * hands out. All objects stay the ones of the stock HAL, so everything else works as before.
 */

#define LOG_TAG "SpeakerTune"

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <memory>
#include <mutex>

#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <log/log.h>

#include "SpeakerTune.h"

#ifndef STOCK_HAL
#define STOCK_HAL "/vendor/lib64/hw/audio.primary.blair.so"
#endif

using speakertune::SpeakerTune;
using speakertune::State;

namespace {

struct Stream {
    audio_io_handle_t handle;
    decltype(audio_stream_out::write) write;
    decltype(audio_stream::standby) standby;
    std::atomic<bool> speaker{false};
    std::atomic<bool> stopped{true};

    /* Only used while writing. */
    SpeakerTune tune;
    State logged;
};

struct {
    decltype(audio_hw_device::open_output_stream) openOutputStream;
    decltype(audio_hw_device::close_output_stream) closeOutputStream;
    decltype(audio_hw_device::create_audio_patch) createAudioPatch;
    decltype(audio_hw_device::set_parameters) setParameters;
} gStock;

std::mutex gLock;
std::map<const void*, std::shared_ptr<Stream>> gStreams;

std::shared_ptr<Stream> find(const void* stream) {
    std::lock_guard<std::mutex> lock(gLock);
    const auto it = gStreams.find(stream);
    return it == gStreams.end() ? nullptr : it->second;
}

bool isSpeaker(audio_devices_t device) {
    return device == AUDIO_DEVICE_OUT_SPEAKER || device == AUDIO_DEVICE_OUT_SPEAKER_SAFE;
}

ssize_t streamWrite(audio_stream_out* out, const void* buffer, size_t bytes) {
    const auto stream = find(out);
    if (stream == nullptr) return -ENODEV;

    constexpr size_t kFrameSize = speakertune::kChannels * sizeof(int16_t);
    if (buffer == nullptr || bytes == 0 || bytes % kFrameSize != 0) {
        return stream->write(out, buffer, bytes);
    }

    if (stream->stopped.exchange(false)) stream->tune.start();
    const void* tuned = stream->tune.process(static_cast<const int16_t*>(buffer),
                                             bytes / kFrameSize, stream->speaker);
    const State& state = stream->tune.state();
    if (!(state == stream->logged)) {
        ALOGI("output %d: correction %s, matching %s, speakers %s", stream->handle,
              state.active ? "on" : "off", state.match ? "on" : "off",
              state.swapped ? "swapped" : "normal");
        stream->logged = state;
    }
    return stream->write(out, tuned, bytes);
}

int streamStandby(audio_stream* common) {
    const auto stream = find(common);
    if (stream == nullptr) return -ENODEV;
    stream->stopped = true;
    return stream->standby(common);
}

int openOutputStream(audio_hw_device* device, audio_io_handle_t handle, audio_devices_t devices,
                     audio_output_flags_t flags, audio_config* config, audio_stream_out** out,
                     const char* address) {
    const int ret =
            gStock.openOutputStream(device, handle, devices, flags, config, out, address);
    if (ret != 0 || out == nullptr || *out == nullptr) return ret;

    /* Everything that the mixer of the system plays, but no calls and no direct outputs. */
    constexpr uint32_t kMixed =
            AUDIO_OUTPUT_FLAG_PRIMARY | AUDIO_OUTPUT_FLAG_FAST | AUDIO_OUTPUT_FLAG_DEEP_BUFFER;
    if ((flags & kMixed) == 0 || (flags & ~kMixed) != 0 ||
        config->format != AUDIO_FORMAT_PCM_16_BIT ||
        config->channel_mask != AUDIO_CHANNEL_OUT_STEREO ||
        config->sample_rate != speakertune::kSampleRate) {
        ALOGI("output %d: not corrected (flags %#x, format %#x, %u Hz)", handle, flags,
              config->format, config->sample_rate);
        return ret;
    }

    std::lock_guard<std::mutex> lock(gLock);
    if (gStreams.count(*out) != 0) return ret;
    auto stream = std::make_shared<Stream>();
    stream->handle = handle;
    stream->write = (*out)->write;
    stream->standby = (*out)->common.standby;
    stream->speaker = isSpeaker(devices);
    gStreams[*out] = stream;
    (*out)->write = streamWrite;
    (*out)->common.standby = streamStandby;
    ALOGI("output %d: ready", handle);
    return ret;
}

void closeOutputStream(audio_hw_device* device, audio_stream_out* out) {
    /* Undo everything first, as the stock HAL may still use the stream while closing it. */
    const auto stream = find(out);
    if (stream != nullptr) {
        out->write = stream->write;
        out->common.standby = stream->standby;
        std::lock_guard<std::mutex> lock(gLock);
        gStreams.erase(out);
    }
    gStock.closeOutputStream(device, out);
}

int createAudioPatch(audio_hw_device* device, unsigned int numSources,
                     const audio_port_config* sources, unsigned int numSinks,
                     const audio_port_config* sinks, audio_patch_handle_t* handle) {
    const int ret =
            gStock.createAudioPatch(device, numSources, sources, numSinks, sinks, handle);
    if (ret != 0 || numSources != 1 || sources[0].type != AUDIO_PORT_TYPE_MIX) return ret;

    bool speaker = numSinks > 0;
    for (unsigned int i = 0; i < numSinks; i++) {
        speaker = speaker && sinks[i].type == AUDIO_PORT_TYPE_DEVICE &&
                  isSpeaker(sinks[i].ext.device.type);
    }
    std::lock_guard<std::mutex> lock(gLock);
    for (const auto& entry : gStreams) {
        if (entry.second->handle == sources[0].ext.mix.handle) entry.second->speaker = speaker;
    }
    return ret;
}

int setParameters(audio_hw_device* device, const char* pairs) {
    const int ret = gStock.setParameters(device, pairs);

    /* The stock HAL swaps the two channels at 270 degrees, after this correction. */
    static constexpr char kKey[] = "rotation=";
    for (const char* p = pairs; p != nullptr && *p != '\0';) {
        if (strncmp(p, kKey, sizeof(kKey) - 1) == 0) {
            SpeakerTune::sSwapped = atoi(p + sizeof(kKey) - 1) == 270;
        }
        p = strchr(p, ';');
        if (p != nullptr) p++;
    }
    return ret;
}

int openDevice(const hw_module_t*, const char* id, hw_device_t** device) {
    static const hw_module_t* const stock = []() -> const hw_module_t* {
        void* lib = dlopen(STOCK_HAL, RTLD_NOW);
        if (lib == nullptr) {
            ALOGE("cannot load the stock HAL: %s", dlerror());
            return nullptr;
        }
        return static_cast<const hw_module_t*>(dlsym(lib, HAL_MODULE_INFO_SYM_AS_STR));
    }();
    if (stock == nullptr) return -ENODEV;

    const int ret = stock->methods->open(stock, id, device);
    if (ret != 0 || device == nullptr || *device == nullptr) return ret;

    auto* hal = reinterpret_cast<audio_hw_device*>(*device);
    if (hal->open_output_stream != openOutputStream) {
        gStock = {hal->open_output_stream, hal->close_output_stream, hal->create_audio_patch,
                  hal->set_parameters};
        hal->open_output_stream = openOutputStream;
        hal->close_output_stream = closeOutputStream;
        hal->create_audio_patch = createAudioPatch;
        hal->set_parameters = setParameters;
        ALOGI("in front of the stock HAL");
    }
    return ret;
}

hw_module_methods_t gMethods = {.open = openDevice};

}  // namespace

extern "C" __attribute__((visibility("default"))) audio_module HAL_MODULE_INFO_SYM = {
        .common =
                {
                        .tag = HARDWARE_MODULE_TAG,
                        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
                        .hal_api_version = HARDWARE_HAL_API_VERSION,
                        .id = AUDIO_HARDWARE_MODULE_ID,
                        .name = "Moto G85 audio HAL with speaker correction",
                        .author = "makuko",
                        .methods = &gMethods,
                },
};
