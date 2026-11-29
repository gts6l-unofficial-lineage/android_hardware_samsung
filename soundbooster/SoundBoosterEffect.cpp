/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "SoundBoosterEffectPlus"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <vector>

#include <cutils/properties.h>
#include <hardware/audio_effect.h>
#include <log/log.h>
#include <system/audio.h>

#include "SoundBoosterInterface.h"

static const effect_uuid_t SOUNDBOOSTER_EFFECT_TYPE = {
        0xee8aeac0, 0x5d4b, 0x11e5, 0xa837, {0x08, 0x00, 0x20, 0x0c, 0x9a, 0x66}};

static const effect_uuid_t SOUNDBOOSTER_EFFECT_IMPL = {
        0x50de45f0, 0x5d4c, 0x11e5, 0xa837, {0x08, 0x00, 0x20, 0x0c, 0x9a, 0x66}};

static const char* const SOUNDBOOSTER_PARAM_FILE = "/vendor/etc/SoundBoosterParam.txt";

static const effect_descriptor_t SOUNDBOOSTER_DESCRIPTOR = {
        SOUNDBOOSTER_EFFECT_TYPE,
        SOUNDBOOSTER_EFFECT_IMPL,
        EFFECT_CONTROL_API_VERSION,
        0x01000290,
        75,
        25,
        "SoundBooster Plus",
        "Samsung",
};

// Engine selected by the factory: 0 is the light one, 1 the music one, which follows the volume
// in sixteen steps, and 2 the legacy one.
constexpr uint32_t SB_MODE_DEFAULT = 2;
constexpr uint32_t SB_MODE_MAX = 2;

// Optional configuration of the device.
// Engine to use instead of SB_MODE_DEFAULT.
static const char* const SB_PROP_MODE = "ro.vendor.audio.soundbooster.mode";
// Volume in dB at each of the sixteen steps, rising and separated by commas. The stock effect
// carries this table and hands it to the library together with the parameter file. Without
// it the library spaces the steps 3 dB apart.
static const char* const SB_PROP_VOLUME_TABLE = "ro.vendor.audio.soundbooster.volume_table";
// Follow the stream volume that PARAM_STREAM_GAIN reports, see SoundBooster_trackVolume().
static const char* const SB_PROP_VOLUME_TRACKING = "ro.vendor.audio.soundbooster.volume_tracking";
// Channels the library returns: 2, or 4 for the libraries that drive four speakers
// (lib_SoundBooster_ver_Quad_*.so). Those take stereo and give every speaker its own tuning,
// so the output the effect sits on must have four channels, see SoundBooster_processQuad().
static const char* const SB_PROP_CHANNELS = "ro.vendor.audio.soundbooster.channels";

constexpr size_t SB_VOLUME_STEPS = 16;

constexpr uint32_t SB_CHANNELS_STEREO = 2;
constexpr uint32_t SB_CHANNELS_QUAD = 4;
// Frames the library takes per call when its input is not the buffer of the framework.
constexpr size_t SB_SCRATCH_FRAMES = 1024;

constexpr int32_t SB_STREAM_GAIN_UNKNOWN = INT32_MIN;
// Largest gain that undoes the stream volume. A volume below -50 dB switches the library off.
constexpr float SB_TRACK_MAX_DB = 48.0f;
// Level above full scale at which the signal counts as louder than the reported volume.
constexpr float SB_TRACK_OVER = 1.26f;
// After that, time to wait before the gain rises again.
constexpr float SB_TRACK_HOLD_S = 1.0f;
// Rate at which the gain follows the reported volume.
constexpr float SB_TRACK_SLEW_DB_PER_S = 20.0f;

enum EffectState {
    EFFECT_STATE_UNINITIALIZED = 0,
    EFFECT_STATE_INITIALIZED = 1,
    EFFECT_STATE_ACTIVE = 2,
};

enum EffectParam {
    PARAM_READ_PARAM = 0,
    PARAM_ROTATION = 1,
    PARAM_FLAT_MOTION = 2,
    // Not a parameter of the stock effect: gain in millibels that the framework applies to
    // the loudest stream playing, sent by SoundBoosterStage.
    PARAM_STREAM_GAIN = 0x100,
};

class SoundBooster {
  public:
    SoundBooster(uint32_t mode, uint32_t channels);
    ~SoundBooster();

    int init(uint32_t sampleRate, audio_format_t format);
    int process(void* out, const void* in, size_t frames, float volume);
    bool isFloat() const { return mBitDepth == BIT_DEPTH_FLOAT; }
    void clear();
    void setRotation(int rotation);
    void setFlatMotion(int flat);
    void readParam();
    bool isEnabledDevice(uint32_t device);
    void setDevice(uint32_t device);
    void setSessionId(int32_t sessionId);

  private:
    ISoundBooster* mInterface;
    uint32_t mMode;
    uint32_t mChannels;
    int32_t mSessionId;
    bool mEnabled;
    uint32_t mSampleRate;
    audio_format_t mFormat;
    int mBitDepth;
    // In the unit of the library: 100 is 0 dB, one less is 1 dB less.
    float mVolumeTable[SB_VOLUME_STEPS + 1];
    bool mHasVolumeTable;

    void readVolumeTable();
    void loadParameter();
};

SoundBooster::SoundBooster(uint32_t mode, uint32_t channels)
    : mInterface(nullptr),
      mMode(mode),
      mChannels(channels),
      mSessionId(0),
      mEnabled(false),
      mSampleRate(0),
      mFormat(AUDIO_FORMAT_INVALID),
      mBitDepth(BIT_DEPTH_NONE),
      mVolumeTable{},
      mHasVolumeTable(false) {
    readVolumeTable();
    if (mMode > SB_MODE_MAX) {
        ALOGE("Invalid SoundBooster mode %u", mMode);
        mMode = SB_MODE_DEFAULT;
    }
    mInterface = SoundBoosterFactory::Create(static_cast<int>(mMode), 0);
}

SoundBooster::~SoundBooster() {
    if (mInterface != nullptr) {
        SoundBoosterFactory::Destroy(mInterface);
        mInterface = nullptr;
    }
    mEnabled = false;
}

void SoundBooster::readVolumeTable() {
    char value[PROPERTY_VALUE_MAX];
    if (property_get(SB_PROP_VOLUME_TABLE, value, "") <= 0) {
        return;
    }
    const char* pos = value;
    for (size_t i = 0; i < SB_VOLUME_STEPS; i++) {
        char* end = nullptr;
        float db = strtof(pos, &end);
        bool last = i == SB_VOLUME_STEPS - 1;
        if (end == pos || *end != (last ? '\0' : ',') || db < -100.0f || db > 0.0f ||
            (i > 0 && db + 100.0f < mVolumeTable[i - 1] + 1.0f)) {
            ALOGE("Ignoring %s: need %zu rising values from -100 to 0, at least 1 dB apart",
                  SB_PROP_VOLUME_TABLE, SB_VOLUME_STEPS);
            return;
        }
        mVolumeTable[i] = db + 100.0f;
        pos = end + 1;
    }
    mHasVolumeTable = true;
}

void SoundBooster::loadParameter() {
    if (access(SOUNDBOOSTER_PARAM_FILE, 0) != 0) {
        ALOGE("Cannot find SoundBoosterParam.txt");
        return;
    }
    mInterface->LoadParameter(SOUNDBOOSTER_PARAM_FILE, 0, mHasVolumeTable ? mVolumeTable : nullptr);
}

int SoundBooster::init(uint32_t sampleRate, audio_format_t format) {
    if (mInterface == nullptr) {
        mInterface = SoundBoosterFactory::Create(static_cast<int>(mMode), 0);
        if (mInterface == nullptr) {
            return -ENODEV;
        }
    }

    int bitDepth = BIT_DEPTH_NONE;
    if (format == AUDIO_FORMAT_PCM_FLOAT) {
        bitDepth = BIT_DEPTH_FLOAT;
    } else if (format == AUDIO_FORMAT_PCM_8_24_BIT) {
        bitDepth = BIT_DEPTH_8_24;
    }

    mSampleRate = sampleRate;
    mFormat = format;
    mBitDepth = bitDepth;

    mInterface->Init(static_cast<BitDepth>(bitDepth));
    mInterface->SamplingRateConfig(static_cast<int>(sampleRate));

    loadParameter();
    return 0;
}

int SoundBooster::process(void* out, const void* in, size_t frames, float volume) {
    if (frames == 0 || mInterface == nullptr) {
        return 0;
    }
    mEnabled = true;
    return compatExe(mInterface, out, in, static_cast<int>(frames), volume);
}

void SoundBooster::clear() {
    if (mInterface != nullptr) {
        compatBuffClear(mInterface);
    }
}

void SoundBooster::setRotation(int rotation) {
    if (mInterface == nullptr) {
        return;
    }
    if (rotation == 3) {
        rotation = 1;
    } else if (rotation == 1) {
        rotation = 3;
    }
    mInterface->SetOrientation(static_cast<Orientation>(rotation));
}

void SoundBooster::setFlatMotion(int flat) {
    if (mInterface == nullptr) {
        return;
    }
    mInterface->SetMotion(flat);
    ALOGI("[GOF] setFlatMotion : flat %d", flat);
}

void SoundBooster::readParam() {
    if (mInterface == nullptr) {
        return;
    }
    loadParameter();
}

bool SoundBooster::isEnabledDevice(uint32_t device) {
    if (mChannels == SB_CHANNELS_QUAD) {
        // The audio HAL keeps four channels as long as the speakers are among the devices,
        // so the effect must keep filling them. setDevice() takes the tuning out then.
        return (device & AUDIO_DEVICE_BIT_IN) == 0 && (device & AUDIO_DEVICE_OUT_SPEAKER) != 0;
    }
    return device == AUDIO_DEVICE_OUT_SPEAKER;
}

void SoundBooster::setDevice(uint32_t device) {
    if (mInterface == nullptr || mChannels != SB_CHANNELS_QUAD) {
        return;
    }
    // As the stock effect: the tuning is for the speakers alone. Switched off, the library
    // copies left and right to the two speakers of each side.
    compatOnOff(mInterface, device == AUDIO_DEVICE_OUT_SPEAKER);
}

void SoundBooster::setSessionId(int32_t sessionId) {
    mSessionId = sessionId;
}

struct SoundBoosterEffect {
    const struct effect_interface_s* itfe;
    int32_t sessionId;
    EffectState state;
    int32_t mode;
    float logVolume;
    float leftVolume;
    float rightVolume;
    uint32_t curDevice;
    bool enabled;
    int32_t rotation;
    int32_t flatMotion;
    int32_t spkMode;
    SoundBooster* dsp;
    uint32_t sampleRate;
    // Channels of the buffers of the framework and of the library. A library for four speakers
    // on a stereo output cannot work: the effect passes the signal through then.
    uint32_t channels;
    uint32_t dspChannels;
    std::vector<float> scratch;
    bool volumeTracking;
    std::atomic<int32_t> streamGain;
    float trackGain;
    uint32_t trackHold;
};

static uint32_t SoundBooster_defaultMode() {
    int32_t mode = property_get_int32(SB_PROP_MODE, SB_MODE_DEFAULT);
    if (mode < 0 || mode > static_cast<int32_t>(SB_MODE_MAX)) {
        ALOGE("Invalid SoundBooster mode %d in %s", mode, SB_PROP_MODE);
        return SB_MODE_DEFAULT;
    }
    return mode;
}

/*
 * The stock framework runs the effect on the mix before it applies the volume, and tells it the
 * volume: the library works on a full-scale signal and picks the tuning of that volume step.
 * Here the effect sits behind the stream volume. With volume tracking, the gain that
 * PARAM_STREAM_GAIN reports is taken out again in front of the library and put back behind it,
 * and the library is told the volume that was taken out.
 *
 * The report is late when a louder stream starts. A signal that would pass full scale by more
 * than SB_TRACK_OVER is therefore taken as proof of a higher volume: the gain drops at once to
 * what the signal allows and stays there for a while, so that the library sees a higher volume,
 * never a lower one, than the one that plays.
 *
 * Sets the gains at the start and the end of the buffer, returns the volume in dB.
 */
static float SoundBooster_trackVolume(SoundBoosterEffect* e, const float* samples, size_t frames,
                                      float* gainStart, float* gainEnd) {
    float want = 1.0f;
    int32_t streamGain = e->streamGain.load(std::memory_order_relaxed);
    if (streamGain != SB_STREAM_GAIN_UNKNOWN) {
        float db = fminf(fmaxf(streamGain * -0.01f, 0.0f), SB_TRACK_MAX_DB);
        want = powf(10.0f, db / 20.0f);
    }

    float peak = 0.0f;
    for (size_t i = 0; i < frames * 2; i++) {
        peak = fmaxf(peak, fabsf(samples[i]));
    }

    // The library delays the signal, so the two gains do not cancel while they change. Change
    // them slowly enough for that not to matter.
    float seconds = static_cast<float>(frames) / static_cast<float>(e->sampleRate);
    float slew = powf(10.0f, SB_TRACK_SLEW_DB_PER_S * seconds / 20.0f);
    float start = e->trackGain;
    float end = start;
    if (want <= start) {
        end = fmaxf(want, start / slew);
    } else if (e->trackHold > frames) {
        e->trackHold -= frames;
    } else {
        e->trackHold = 0;
        end = fminf(want, start * slew);
    }

    if (peak * fmaxf(start, end) > SB_TRACK_OVER) {
        float limit = fmaxf(1.0f / peak, 1.0f);
        start = fminf(start, limit);
        end = fminf(end, limit);
        e->trackHold = static_cast<uint32_t>(SB_TRACK_HOLD_S * static_cast<float>(e->sampleRate));
    }

    e->trackGain = end;
    *gainStart = start;
    *gainEnd = end;
    return -20.0f * log10f(end);
}

static void SoundBooster_applyGain(float* samples, size_t frames, uint32_t channels, float start,
                                   float end, bool invert) {
    if (start == 1.0f && end == 1.0f) {
        return;
    }
    float step = (end - start) / static_cast<float>(frames);
    for (size_t i = 0; i < frames; i++) {
        float gain = start + step * static_cast<float>(i + 1);
        if (invert) {
            gain = 1.0f / gain;
        }
        for (uint32_t c = 0; c < channels; c++) {
            samples[channels * i + c] *= gain;
        }
    }
}

/*
 * Runs the library on stereo and scales what it returns, which has two or four channels, back
 * by the gain of the volume tracking. out and in may be the same buffer for a stereo library.
 */
static void SoundBooster_run(SoundBoosterEffect* e, float* out, float* in, size_t frames) {
    if (e->volumeTracking && e->sampleRate != 0) {
        float start, end;
        float volume = SoundBooster_trackVolume(e, in, frames, &start, &end);
        SoundBooster_applyGain(in, frames, SB_CHANNELS_STEREO, start, end, false);
        e->dsp->process(out, in, frames, fmaxf(e->logVolume + volume, -100.0f));
        SoundBooster_applyGain(out, frames, e->dspChannels, start, end, true);
    } else {
        e->dsp->process(out, in, frames, e->logVolume);
    }
}

/*
 * A library for four speakers: the framework mixes stereo into the front pair of its four
 * channels. The library takes that pair, with the back pair folded in for the rare track that
 * has one, and fills all four channels, one per speaker.
 */
static void SoundBooster_processQuad(SoundBoosterEffect* e, float* samples, size_t frames) {
    float* stereo = e->scratch.data();
    while (frames > 0) {
        size_t n = frames < SB_SCRATCH_FRAMES ? frames : SB_SCRATCH_FRAMES;
        for (size_t i = 0; i < n; i++) {
            stereo[2 * i] = samples[4 * i] + samples[4 * i + 2];
            stereo[2 * i + 1] = samples[4 * i + 1] + samples[4 * i + 3];
        }
        SoundBooster_run(e, samples, stereo, n);
        samples += 4 * n;
        frames -= n;
    }
}

static int SoundBooster_process(effect_handle_t self, audio_buffer_t* in, audio_buffer_t* out) {
    SoundBoosterEffect* e = reinterpret_cast<SoundBoosterEffect*>(self);
    if (e == nullptr) {
        return -EINVAL;
    }
    if (e->state != EFFECT_STATE_ACTIVE) {
        return -ENODATA;
    }
    if (e->dsp == nullptr) {
        return -EINVAL;
    }
    if (in == nullptr || out == nullptr) {
        return -EINVAL;
    }
    if (in->raw == nullptr || out->raw == nullptr) {
        return -EINVAL;
    }
    if (in->frameCount == 0 || in->frameCount != out->frameCount) {
        return -EINVAL;
    }

    // Float or 8.24: 4 bytes per sample.
    const size_t frameSize = e->channels * 4;

    if (!e->enabled || e->channels != e->dspChannels) {
        // Passthrough: device not processed, just copy the input through.
        if (in->raw != out->raw) {
            memcpy(out->raw, in->raw, in->frameCount * frameSize);
        }
        return 0;
    }

    if (e->dspChannels == SB_CHANNELS_QUAD) {
        SoundBooster_processQuad(e, reinterpret_cast<float*>(in->raw), in->frameCount);
    } else if (e->dsp->isFloat()) {
        float* samples = reinterpret_cast<float*>(in->raw);
        SoundBooster_run(e, samples, samples, in->frameCount);
    } else {
        e->dsp->process(in->raw, in->raw, in->frameCount, e->logVolume);
    }

    if (in->raw != out->raw) {
        memcpy(out->raw, in->raw, in->frameCount * frameSize);
    }
    return 0;
}

static int SoundBooster_setDevice(SoundBoosterEffect* e, uint32_t device) {
    if (e == nullptr) {
        return -EINVAL;
    }
    if (e->state == EFFECT_STATE_UNINITIALIZED) {
        ALOGE("Not initialized");
        return -ENODATA;
    }
    bool wasEnabled = e->enabled;
    e->curDevice = device;
    bool enabled = e->dsp != nullptr ? e->dsp->isEnabledDevice(device) : false;
    e->enabled = enabled;
    if (e->dsp != nullptr) {
        e->dsp->setDevice(device);
    }
    if (!wasEnabled && enabled) {
        ALOGI("SB_reset SoundBooster sessionId(%d)", e->sessionId);
        if (e->dsp != nullptr) {
            e->dsp->clear();
        }
    }
    return 0;
}

static int SoundBooster_setVolume(SoundBoosterEffect* e, uint32_t* vol) {
    if (e == nullptr) {
        return -EINVAL;
    }
    if (e->state == EFFECT_STATE_UNINITIALIZED) {
        ALOGE("Not initialized");
        return -ENODATA;
    }
    float left = static_cast<float>(vol[0]) * 5.9604645e-08f;
    float right = static_cast<float>(vol[1]) * 5.9604645e-08f;
    if (e->leftVolume == left && e->rightVolume == right) {
        return 0;
    }
    e->leftVolume = left;
    e->rightVolume = right;
    float maxVol = left > right ? left : right;
    e->logVolume = logf(maxVol + 1e-05f) * 8.68589f;
    return 0;
}

static uint32_t SoundBooster_dspChannels() {
    int32_t channels = property_get_int32(SB_PROP_CHANNELS, SB_CHANNELS_STEREO);
    if (channels != static_cast<int32_t>(SB_CHANNELS_STEREO) &&
        channels != static_cast<int32_t>(SB_CHANNELS_QUAD)) {
        ALOGE("Invalid number of channels %d in %s", channels, SB_PROP_CHANNELS);
        return SB_CHANNELS_STEREO;
    }
    return channels;
}

static int SoundBooster_init(SoundBoosterEffect* e, effect_config_t* config) {
    uint32_t mode = SoundBooster_defaultMode();
    if (config != nullptr && config->inputCfg.samplingRate > SB_MODE_MAX) {
        mode = config->inputCfg.samplingRate;
        if (mode > SB_MODE_MAX) {
            ALOGE("Invalid SoundBooster mode");
            mode = SoundBooster_defaultMode();
        }
    }
    e->mode = mode;
    if (e->dsp == nullptr) {
        e->dspChannels = SoundBooster_dspChannels();
        e->dsp = new SoundBooster(mode, e->dspChannels);
        if (e->dspChannels == SB_CHANNELS_QUAD) {
            e->scratch.resize(SB_SCRATCH_FRAMES * SB_CHANNELS_STEREO);
        }
        ALOGI("Allocate SoundBooster mode:%d channels:%u", e->mode, e->dspChannels);
    }
    e->dsp->setSessionId(e->sessionId);
    e->rotation = 0;
    e->spkMode = 0;
    e->volumeTracking = property_get_bool(SB_PROP_VOLUME_TRACKING, false);
    e->trackGain = 1.0f;
    e->trackHold = 0;
    // EFFECT_CMD_ENABLE transitions state to active.
    e->state = EFFECT_STATE_INITIALIZED;
    return 0;
}

static int SoundBooster_setConfig(SoundBoosterEffect* e, effect_config_t* config) {
    if (e == nullptr || config == nullptr) {
        return -EINVAL;
    }
    if (config->inputCfg.samplingRate != config->outputCfg.samplingRate ||
        config->inputCfg.format != config->outputCfg.format || e->dsp == nullptr) {
        return -EINVAL;
    }
    if (e->dspChannels == SB_CHANNELS_QUAD) {
        // The framework offers the channels of the output and then stereo. Stereo is taken to
        // keep the chain of that output intact, but nothing can be done on it.
        uint32_t channels = audio_channel_count_from_out_mask(config->inputCfg.channels);
        if (config->inputCfg.channels != config->outputCfg.channels ||
            (channels != SB_CHANNELS_QUAD && channels != SB_CHANNELS_STEREO) ||
            config->inputCfg.format != AUDIO_FORMAT_PCM_FLOAT) {
            return -EINVAL;
        }
        if (channels != SB_CHANNELS_QUAD) {
            ALOGW("Output with %u channels, the library needs %u: not processing", channels,
                  SB_CHANNELS_QUAD);
        }
        e->channels = channels;
    }
    e->dsp->init(config->inputCfg.samplingRate,
                 static_cast<audio_format_t>(config->inputCfg.format));
    e->sampleRate = config->inputCfg.samplingRate;
    if (e->rotation != 0) {
        // The parameters were loaded again, as when the effect moves to another output.
        e->dsp->setRotation(e->rotation);
    }
    return 0;
}

static int SoundBooster_command(effect_handle_t self, uint32_t cmdCode, uint32_t cmdSize,
                                void* cmdData, uint32_t* replySize, void* replyData) {
    SoundBoosterEffect* e = reinterpret_cast<SoundBoosterEffect*>(self);
    if (e == nullptr) {
        return -EINVAL;
    }
    if (e->state == EFFECT_STATE_UNINITIALIZED) {
        return -EINVAL;
    }

    switch (cmdCode) {
        case EFFECT_CMD_INIT:
            if (replySize == nullptr || replyData == nullptr || *replySize != sizeof(int)) {
                ALOGE("EFFECT_CMD_INIT failed");
                return -EINVAL;
            }
            SoundBooster_init(e, reinterpret_cast<effect_config_t*>(cmdData));
            *reinterpret_cast<int*>(replyData) = 0;
            return 0;

        case EFFECT_CMD_SET_CONFIG:
            if (cmdData == nullptr || replySize == nullptr || replyData == nullptr ||
                cmdSize != sizeof(effect_config_t) || *replySize != sizeof(int)) {
                return -EINVAL;
            }
            *reinterpret_cast<int*>(replyData) =
                    SoundBooster_setConfig(e, reinterpret_cast<effect_config_t*>(cmdData));
            return 0;

        case EFFECT_CMD_RESET:
            ALOGI("SB_reset SoundBooster sessionId(%d)", e->sessionId);
            if (e->dsp != nullptr) {
                e->dsp->clear();
            }
            return 0;

        case EFFECT_CMD_ENABLE:
            if (replySize == nullptr || replyData == nullptr || *replySize != sizeof(int)) {
                return -EINVAL;
            }
            if (e->state != EFFECT_STATE_INITIALIZED) {
                return -ENODATA;
            }
            e->state = EFFECT_STATE_ACTIVE;
            *reinterpret_cast<int*>(replyData) = 0;
            return 0;

        case EFFECT_CMD_DISABLE:
            if (replySize == nullptr || replyData == nullptr || *replySize != sizeof(int)) {
                return -EINVAL;
            }
            if (e->state != EFFECT_STATE_ACTIVE) {
                return -ENODATA;
            }
            e->state = EFFECT_STATE_INITIALIZED;
            *reinterpret_cast<int*>(replyData) = 0;
            return 0;

        case EFFECT_CMD_SET_PARAM: {
            if (replySize == nullptr || replyData == nullptr || cmdData == nullptr ||
                cmdSize <= 0x13 || *replySize != sizeof(int)) {
                return -EINVAL;
            }
            effect_param_t* param = reinterpret_cast<effect_param_t*>(cmdData);
            *reinterpret_cast<int*>(replyData) = 0;
            if (param->psize - 4 < 5 && param->vsize > 3) {
                int32_t paramId = *reinterpret_cast<int32_t*>(param->data);
                switch (paramId) {
                    case PARAM_FLAT_MOTION: {
                        int32_t value = *reinterpret_cast<int32_t*>(param->data + 4);
                        e->flatMotion = value;
                        if (e->dsp != nullptr) {
                            e->dsp->setFlatMotion(value);
                        }
                        return 0;
                    }
                    case PARAM_ROTATION: {
                        int32_t value = *reinterpret_cast<int32_t*>(param->data + 4);
                        if (e->rotation != value) {
                            e->rotation = value;
                            if (e->dsp != nullptr) {
                                e->dsp->setRotation(value);
                            }
                        }
                        return 0;
                    }
                    case PARAM_STREAM_GAIN: {
                        int32_t value = *reinterpret_cast<int32_t*>(param->data + 4);
                        if (e->streamGain.exchange(value) != value) {
                            ALOGI("Stream gain %d mB", value);
                        }
                        return 0;
                    }
                    case PARAM_READ_PARAM: {
                        if (e->dsp != nullptr) {
                            e->dsp->readParam();
                        }
                        return 0;
                    }
                    default:
                        return 0;
                }
            }
            *reinterpret_cast<int*>(replyData) = -EINVAL;
            return 0;
        }

        case EFFECT_CMD_SET_DEVICE:
            if (cmdSize != sizeof(uint32_t) || cmdData == nullptr) {
                return -EINVAL;
            }
            return SoundBooster_setDevice(e, *reinterpret_cast<uint32_t*>(cmdData));

        case EFFECT_CMD_SET_VOLUME:
            if (cmdSize != 2 * sizeof(uint32_t) || cmdData == nullptr) {
                ALOGE("EFFECT_CMD_SET_VOLUME failed");
                return -EINVAL;
            }
            return SoundBooster_setVolume(e, reinterpret_cast<uint32_t*>(cmdData));

        case EFFECT_CMD_GET_PARAM:
        case EFFECT_CMD_SET_AUDIO_MODE:
            return 0;

        case EFFECT_CMD_GET_CONFIG:
            if (replyData == nullptr || replySize == nullptr || *replySize != 0x70) {
                return -EINVAL;
            }
            return 0;

        case EFFECT_CMD_DUMP:
            ALOGI("[context] mCurDevice: %d, mSpkmode: %d, rotation_info: %d, flatMotion_info: %d",
                  e->curDevice, e->spkMode, e->rotation, e->flatMotion);
            ALOGI("[volume] mode: %d, tracking: %d, stream gain: %d mB, volume: %.1f dB", e->mode,
                  e->volumeTracking, e->streamGain.load(),
                  e->logVolume - 20.0f * log10f(e->trackGain));
            return 0;

        default:
            ALOGW("SB_command invalid command %d", cmdCode);
            return -EINVAL;
    }
}

static int SoundBooster_getDescriptor(effect_handle_t self, effect_descriptor_t* descriptor) {
    if (self == nullptr || descriptor == nullptr) {
        return -EINVAL;
    }
    *descriptor = SOUNDBOOSTER_DESCRIPTOR;
    return 0;
}

static const struct effect_interface_s SOUNDBOOSTER_EFFECT_INTERFACE = {
        SoundBooster_process,
        SoundBooster_command,
        SoundBooster_getDescriptor,
        nullptr,
};

static int SoundBoosterLib_Create(const effect_uuid_t* uuid, int32_t sessionId, int32_t /* ioId */,
                                  effect_handle_t* handle) {
    if (handle == nullptr || uuid == nullptr) {
        return -EINVAL;
    }
    // The EffectsFactory passes the implementation UUID (audio_effects.xml).
    if (memcmp(uuid, &SOUNDBOOSTER_EFFECT_IMPL, sizeof(effect_uuid_t)) != 0) {
        return -EINVAL;
    }

    SoundBoosterEffect* e = new SoundBoosterEffect();
    if (e == nullptr) {
        return -ENOMEM;
    }
    e->itfe = &SOUNDBOOSTER_EFFECT_INTERFACE;
    e->sessionId = sessionId;
    e->state = EFFECT_STATE_INITIALIZED;
    e->mode = SB_MODE_DEFAULT;
    e->logVolume = -100.0f;
    e->leftVolume = -100.0f;
    e->rightVolume = 0.0f;
    e->curDevice = 0;
    e->enabled = true;
    e->rotation = 0;
    e->flatMotion = 0;
    e->spkMode = 0;
    e->dsp = nullptr;
    e->sampleRate = 0;
    e->channels = SB_CHANNELS_STEREO;
    e->dspChannels = SB_CHANNELS_STEREO;
    e->volumeTracking = false;
    e->streamGain = SB_STREAM_GAIN_UNKNOWN;
    e->trackGain = 1.0f;
    e->trackHold = 0;

    *handle = reinterpret_cast<effect_handle_t>(e);
    return 0;
}

static int SoundBoosterLib_Release(effect_handle_t handle) {
    SoundBoosterEffect* e = reinterpret_cast<SoundBoosterEffect*>(handle);
    if (e == nullptr) {
        return -EINVAL;
    }
    e->state = EFFECT_STATE_UNINITIALIZED;
    if (e->dsp != nullptr) {
        delete e->dsp;
        e->dsp = nullptr;
    }
    delete e;
    return 0;
}

static int SoundBoosterLib_GetDescriptor(const effect_uuid_t* uuid,
                                         effect_descriptor_t* descriptor) {
    if (descriptor == nullptr || uuid == nullptr) {
        return -EINVAL;
    }
    if (memcmp(uuid, &SOUNDBOOSTER_EFFECT_TYPE, sizeof(effect_uuid_t)) != 0 &&
        memcmp(uuid, &SOUNDBOOSTER_EFFECT_IMPL, sizeof(effect_uuid_t)) != 0) {
        return -EINVAL;
    }
    *descriptor = SOUNDBOOSTER_DESCRIPTOR;
    return 0;
}

#if defined(__arm__)
/*
 * Two assembly routines of the 32-bit libraries write the gain to d8 and only then save that
 * register, so they return with its low half changed, which AAPCS does not allow. The library
 * keeps a factor of its own float conversion there: once the routines run, as they do in modes
 * 1 and 2 of lib_SoundBooster_ver1000.so, it returns noise instead of the signal.
 *
 * The library reaches the routines through its PLT, and this library comes before it in the
 * lookup order, so the definitions below take their place. They do the same arithmetic:
 * a saturating doubling multiply by the gain, then a rounding shift right by 16, on blocks of
 * 16 values.
 */
static inline int32_t SoundBooster_normalize(int32_t value, int32_t gain) {
    int64_t product = (value == INT32_MIN && gain == INT32_MIN)
                              ? INT64_MAX
                              : 2 * static_cast<int64_t>(value) * gain;
    return static_cast<int32_t>((static_cast<uint64_t>(product) + 0x8000) >> 16);
}

extern "C" __attribute__((visibility("default"))) void SoundBooster_PADRC_NormalizeMono(
        int32_t* out, const int32_t* in, int32_t gain, int32_t count) {
    do {
        for (int i = 0; i < 16; i++) {
            out[i] = SoundBooster_normalize(in[i], gain);
        }
        out += 16;
        in += 16;
        count -= 16;
    } while (count > 0);
}

extern "C" __attribute__((visibility("default"))) void SoundBooster_PADRC_NormalizeStereo(
        int32_t* out, const int32_t* in, int32_t gainLeft, int32_t gainRight, int32_t frames) {
    do {
        for (int i = 0; i < 8; i++) {
            out[2 * i] = SoundBooster_normalize(in[2 * i], gainLeft);
            out[2 * i + 1] = SoundBooster_normalize(in[2 * i + 1], gainRight);
        }
        out += 16;
        in += 16;
        frames -= 8;
    } while (frames > 0);
}
#endif

static const audio_effect_library_t SOUNDBOOSTER_LIBRARY_INFO = {
        .tag = AUDIO_EFFECT_LIBRARY_TAG,
        .version = EFFECT_LIBRARY_API_VERSION,
        .name = "SoundBooster Plus Library",
        .implementor = "Samsung",
        .create_effect = SoundBoosterLib_Create,
        .release_effect = SoundBoosterLib_Release,
        .get_descriptor = SoundBoosterLib_GetDescriptor,
};

audio_effect_library_t AUDIO_EFFECT_LIBRARY_INFO_SYM = SOUNDBOOSTER_LIBRARY_INFO;
