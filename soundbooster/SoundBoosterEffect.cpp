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
#include <time.h>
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
constexpr uint32_t SB_MODE_LITE = 0;
constexpr uint32_t SB_MODE_MUSIC = 1;
constexpr uint32_t SB_MODE_LEGACY = 2;
constexpr uint32_t SB_MODE_DEFAULT = SB_MODE_LEGACY;
constexpr uint32_t SB_MODE_MAX = 2;

// Optional configuration of the device.
// Engine to use instead of SB_MODE_DEFAULT, and on every endpoint instead of the engine of its
// output, see SoundBooster_endpointMode().
static const char* const SB_PROP_MODE = "ro.vendor.audio.soundbooster.mode";
// Volume in dB at each of the sixteen steps, rising and separated by commas. The stock effect
// carries this table and hands it to the library together with the parameter file. Without
// it the library spaces the steps 3 dB apart.
static const char* const SB_PROP_VOLUME_TABLE = "ro.vendor.audio.soundbooster.volume_table";
// Follow the stream volume that PARAM_STREAM_GAIN reports, see SoundBooster_trackVolume().
static const char* const SB_PROP_VOLUME_TRACKING = "ro.vendor.audio.soundbooster.volume_tracking";
// Channels the library returns: 2, or 4 for the libraries that drive four speakers
// (lib_SoundBooster_ver_Quad_*.so). Those take stereo and give every speaker its own tuning.
// The framework cannot hand an output four channels when it mixes two, so the audio HAL runs
// them behind the mix, see SoundBooster_endpointProcess(), and the effect only controls them.
static const char* const SB_PROP_CHANNELS = "ro.vendor.audio.soundbooster.channels";

constexpr size_t SB_VOLUME_STEPS = 16;

constexpr uint32_t SB_CHANNELS_STEREO = 2;
constexpr uint32_t SB_CHANNELS_QUAD = 4;
// Frames the library takes per call when it runs behind the mix.
constexpr size_t SB_ENDPOINT_FRAMES = 1024;

constexpr int32_t SB_STREAM_GAIN_UNKNOWN = INT32_MIN;
// Largest gain that undoes the stream volume. A volume below -50 dB switches the library off.
constexpr float SB_TRACK_MAX_DB = 48.0f;
// An effect that moves to another output is disabled and enabled again: time the endpoints
// keep running without an enabled effect.
constexpr int64_t SB_ENDPOINT_GRACE_NS = 500000000;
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
    void setOn(bool on);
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
    return device == AUDIO_DEVICE_OUT_SPEAKER;
}

void SoundBooster::setOn(bool on) {
    if (mInterface == nullptr || mChannels != SB_CHANNELS_QUAD) {
        return;
    }
    // As the stock effect: the tuning is for the speakers alone. Switched off, the library
    // copies left and right to the two speakers of each side.
    compatOnOff(mInterface, on);
}

void SoundBooster::setSessionId(int32_t sessionId) {
    mSessionId = sessionId;
}

// State of the volume tracking, see SoundBooster_trackVolume().
struct SoundBoosterTracking {
    bool enabled;
    uint32_t sampleRate;
    float gain;
    uint32_t hold;
};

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
    // Channels of the buffers of the framework and of the library. With a library for four
    // speakers the effect passes the signal through and only controls the endpoints.
    uint32_t channels;
    uint32_t dspChannels;
    SoundBoosterTracking tracking;
    std::atomic<int32_t> streamGain;
};

/*
 * With a library for four speakers the audio HAL runs one instance of it per output, behind
 * the mix (an endpoint), as the stock framework does. The effect that SoundBoosterStage
 * attaches says whether they run and with what settings; the effect and the audio HAL live in
 * the same process.
 */
struct SoundBoosterControl {
    // Enabled effects: the endpoints run while there is one.
    std::atomic<int32_t> active{0};
    // When the last one was disabled (CLOCK_MONOTONIC).
    std::atomic<int64_t> inactiveSinceNs{0};
    std::atomic<int32_t> rotation{0};
    std::atomic<int32_t> flatMotion{0};
    std::atomic<int32_t> streamGain{SB_STREAM_GAIN_UNKNOWN};
    std::atomic<float> logVolume{-100.0f};
    // From the audio HAL, see SoundBooster_endpointSetAudioMode().
    std::atomic<int32_t> audioMode{AUDIO_MODE_NORMAL};
    // Raised when the parameter file is to be read again.
    std::atomic<uint32_t> paramGeneration{0};
};

static SoundBoosterControl gControl;

static int64_t SoundBooster_nowNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

static void SoundBooster_controlDisabled() {
    if (gControl.active.fetch_sub(1) == 1) {
        gControl.inactiveSinceNs.store(SoundBooster_nowNs());
    }
}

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
static float SoundBooster_trackVolume(SoundBoosterTracking* t, int32_t streamGain,
                                      const float* samples, size_t frames, float* gainStart,
                                      float* gainEnd) {
    float want = 1.0f;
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
    float seconds = static_cast<float>(frames) / static_cast<float>(t->sampleRate);
    float slew = powf(10.0f, SB_TRACK_SLEW_DB_PER_S * seconds / 20.0f);
    float start = t->gain;
    float end = start;
    if (want <= start) {
        end = fmaxf(want, start / slew);
    } else if (t->hold > frames) {
        t->hold -= frames;
    } else {
        t->hold = 0;
        end = fminf(want, start * slew);
    }

    if (peak * fmaxf(start, end) > SB_TRACK_OVER) {
        float limit = fmaxf(1.0f / peak, 1.0f);
        start = fminf(start, limit);
        end = fminf(end, limit);
        t->hold = static_cast<uint32_t>(SB_TRACK_HOLD_S * static_cast<float>(t->sampleRate));
    }

    t->gain = end;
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
 * by the gain of the volume tracking. out and in may be the same buffer for a stereo library;
 * in is changed.
 */
static void SoundBooster_run(SoundBooster* dsp, uint32_t dspChannels, SoundBoosterTracking* t,
                             int32_t streamGain, float logVolume, float* out, float* in,
                             size_t frames) {
    if (t->enabled && t->sampleRate != 0) {
        float start, end;
        float volume = SoundBooster_trackVolume(t, streamGain, in, frames, &start, &end);
        SoundBooster_applyGain(in, frames, SB_CHANNELS_STEREO, start, end, false);
        dsp->process(out, in, frames, fmaxf(logVolume + volume, -100.0f));
        SoundBooster_applyGain(out, frames, dspChannels, start, end, true);
    } else {
        dsp->process(out, in, frames, logVolume);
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
    if (in == nullptr || out == nullptr) {
        return -EINVAL;
    }
    if (in->raw == nullptr || out->raw == nullptr) {
        return -EINVAL;
    }
    if (in->frameCount == 0 || in->frameCount != out->frameCount) {
        return -EINVAL;
    }
    if (e->dspChannels == SB_CHANNELS_QUAD) {
        // The endpoints do the work.
        if (in->raw != out->raw) {
            memcpy(out->raw, in->raw, in->frameCount * e->channels * sizeof(float));
        }
        return 0;
    }
    if (e->dsp == nullptr) {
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

    if (e->dsp->isFloat()) {
        float* samples = reinterpret_cast<float*>(in->raw);
        SoundBooster_run(e->dsp, e->dspChannels, &e->tracking,
                         e->streamGain.load(std::memory_order_relaxed), e->logVolume, samples,
                         samples, in->frameCount);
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
    if (e->dspChannels == SB_CHANNELS_QUAD) {
        // Every endpoint follows the device of its own output.
        return 0;
    }
    bool enabled = e->dsp != nullptr ? e->dsp->isEnabledDevice(device) : false;
    e->enabled = enabled;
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
    if (e->dspChannels == SB_CHANNELS_QUAD) {
        gControl.logVolume.store(e->logVolume, std::memory_order_relaxed);
    }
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
    if (e->dsp == nullptr && e->dspChannels != SB_CHANNELS_QUAD) {
        e->dsp = new SoundBooster(mode, e->dspChannels);
        ALOGI("Allocate SoundBooster mode:%d channels:%u", e->mode, e->dspChannels);
    }
    if (e->dsp != nullptr) {
        e->dsp->setSessionId(e->sessionId);
    }
    e->rotation = 0;
    e->spkMode = 0;
    e->tracking.enabled = property_get_bool(SB_PROP_VOLUME_TRACKING, false);
    e->tracking.gain = 1.0f;
    e->tracking.hold = 0;
    // EFFECT_CMD_ENABLE transitions state to active.
    if (e->state == EFFECT_STATE_ACTIVE && e->dspChannels == SB_CHANNELS_QUAD) {
        SoundBooster_controlDisabled();
    }
    e->state = EFFECT_STATE_INITIALIZED;
    return 0;
}

static int SoundBooster_setConfig(SoundBoosterEffect* e, effect_config_t* config) {
    if (e == nullptr || config == nullptr) {
        return -EINVAL;
    }
    if (config->inputCfg.samplingRate != config->outputCfg.samplingRate ||
        config->inputCfg.format != config->outputCfg.format) {
        return -EINVAL;
    }
    if (e->dspChannels == SB_CHANNELS_QUAD) {
        // The effect passes any output through, the endpoints process the speakers.
        if (config->inputCfg.channels != config->outputCfg.channels ||
            config->inputCfg.format != AUDIO_FORMAT_PCM_FLOAT) {
            return -EINVAL;
        }
        e->channels = audio_channel_count_from_out_mask(config->inputCfg.channels);
        e->tracking.sampleRate = config->inputCfg.samplingRate;
        return 0;
    }
    if (e->dsp == nullptr) {
        return -EINVAL;
    }
    e->dsp->init(config->inputCfg.samplingRate,
                 static_cast<audio_format_t>(config->inputCfg.format));
    e->tracking.sampleRate = config->inputCfg.samplingRate;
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
            if (e->dspChannels == SB_CHANNELS_QUAD) {
                gControl.active.fetch_add(1);
            }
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
            if (e->dspChannels == SB_CHANNELS_QUAD) {
                SoundBooster_controlDisabled();
            }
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
                        gControl.flatMotion.store(value);
                        if (e->dsp != nullptr) {
                            e->dsp->setFlatMotion(value);
                        }
                        return 0;
                    }
                    case PARAM_ROTATION: {
                        int32_t value = *reinterpret_cast<int32_t*>(param->data + 4);
                        gControl.rotation.store(value);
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
                        gControl.streamGain.store(value);
                        if (e->streamGain.exchange(value) != value) {
                            ALOGI("Stream gain %d mB", value);
                        }
                        return 0;
                    }
                    case PARAM_READ_PARAM: {
                        gControl.paramGeneration.fetch_add(1);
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
                  e->tracking.enabled, e->streamGain.load(),
                  e->logVolume - 20.0f * log10f(e->tracking.gain));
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
    e->channels = SB_CHANNELS_STEREO;
    e->dspChannels = SoundBooster_dspChannels();
    e->tracking = {false, 0, 1.0f, 0};
    e->streamGain = SB_STREAM_GAIN_UNKNOWN;

    *handle = reinterpret_cast<effect_handle_t>(e);
    return 0;
}

static int SoundBoosterLib_Release(effect_handle_t handle) {
    SoundBoosterEffect* e = reinterpret_cast<SoundBoosterEffect*>(handle);
    if (e == nullptr) {
        return -EINVAL;
    }
    if (e->state == EFFECT_STATE_ACTIVE && e->dspChannels == SB_CHANNELS_QUAD) {
        SoundBooster_controlDisabled();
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

/*
 * Endpoints: the library for four speakers behind the mix of one output, run by the audio HAL
 * (the stock framework runs it there too). Each output has its own instance; the settings come
 * from the effect, see SoundBoosterControl. An endpoint is used by one thread at a time.
 */
struct SoundBoosterEndpoint {
    SoundBooster* dsp;
    uint32_t mode;
    SoundBoosterTracking tracking;
    bool active;
    int on;
    int32_t rotation;
    int32_t flatMotion;
    uint32_t paramGeneration;
};

/*
 * The engine the stock framework gives the output: the light one for the fast and raw outputs,
 * the music one for the deep buffer output and the legacy one for the primary output.
 */
static uint32_t SoundBooster_endpointMode(audio_output_flags_t flags) {
    if (property_get_int32(SB_PROP_MODE, -1) != -1) {
        return SoundBooster_defaultMode();
    }
    if ((flags & (AUDIO_OUTPUT_FLAG_FAST | AUDIO_OUTPUT_FLAG_RAW)) != 0) {
        return SB_MODE_LITE;
    }
    if (flags == AUDIO_OUTPUT_FLAG_DEEP_BUFFER) {
        return SB_MODE_MUSIC;
    }
    return SB_MODE_LEGACY;
}

/* flags are those the output was opened with. */
extern "C" __attribute__((visibility("default"))) SoundBoosterEndpoint*
SoundBooster_endpointCreate(uint32_t sampleRate, audio_output_flags_t flags) {
    if (SoundBooster_dspChannels() != SB_CHANNELS_QUAD) {
        return nullptr;
    }

    auto ep = new SoundBoosterEndpoint();
    ep->mode = SoundBooster_endpointMode(flags);
    ep->dsp = new SoundBooster(ep->mode, SB_CHANNELS_QUAD);
    if (ep->dsp->init(sampleRate, AUDIO_FORMAT_PCM_FLOAT) != 0) {
        delete ep->dsp;
        delete ep;
        return nullptr;
    }
    // The stock framework reports the volume to the music engine only; the others always run
    // at full volume, on the signal as the mixer hands it over.
    ep->tracking = {ep->mode == SB_MODE_MUSIC && property_get_bool(SB_PROP_VOLUME_TRACKING, false),
                    sampleRate, 1.0f, 0};
    ep->active = false;
    ep->on = -1;
    // What the library starts with.
    ep->rotation = 0;
    ep->flatMotion = 0;
    ep->paramGeneration = gControl.paramGeneration.load();
    ALOGI("Endpoint at %u Hz, flags %#x, mode %u", sampleRate, flags, ep->mode);
    return ep;
}

extern "C" __attribute__((visibility("default"))) void SoundBooster_endpointRelease(
        SoundBoosterEndpoint* ep) {
    if (ep == nullptr) {
        return;
    }
    delete ep->dsp;
    delete ep;
}

/* The audio mode of the device, for all endpoints. */
extern "C" __attribute__((visibility("default"))) void SoundBooster_endpointSetAudioMode(
        audio_mode_t mode) {
    gControl.audioMode.store(mode);
}

/*
 * Stereo in (changed by the call), four channels out, one per speaker, as float. speaker is
 * false while the output plays on another device besides the speakers: the library then copies
 * left and right to the speakers of each side without its tuning, as the stock effect does. It
 * would do the same with the legacy engine in MODE_IN_COMMUNICATION, but SoundBoosterStage
 * disables the effect in that mode, which stops every endpoint first: the check below only
 * matters to a client that keeps the effect enabled during a VoIP call.
 * Returns -ENODATA, and leaves out alone, while no effect is enabled.
 */
extern "C" __attribute__((visibility("default"))) int SoundBooster_endpointProcess(
        SoundBoosterEndpoint* ep, float* out, float* in, size_t frames, bool speaker) {
    if (ep == nullptr) {
        return -EINVAL;
    }
    if (gControl.active.load() <= 0 &&
        (!ep->active ||
         SoundBooster_nowNs() - gControl.inactiveSinceNs.load() > SB_ENDPOINT_GRACE_NS)) {
        ep->active = false;
        return -ENODATA;
    }
    if (!ep->active) {
        ep->dsp->clear();
        ep->tracking.gain = 1.0f;
        ep->tracking.hold = 0;
        ep->active = true;
    }

    const uint32_t generation = gControl.paramGeneration.load();
    if (generation != ep->paramGeneration) {
        ep->paramGeneration = generation;
        ep->dsp->readParam();
        ep->rotation = 0;
    }
    const int32_t rotation = gControl.rotation.load();
    if (rotation != ep->rotation) {
        ep->rotation = rotation;
        ep->dsp->setRotation(rotation);
    }
    const int32_t flatMotion = gControl.flatMotion.load();
    if (flatMotion != ep->flatMotion) {
        ep->flatMotion = flatMotion;
        ep->dsp->setFlatMotion(flatMotion);
    }
    const bool on = speaker && (ep->mode != SB_MODE_LEGACY ||
                                gControl.audioMode.load() != AUDIO_MODE_IN_COMMUNICATION);
    if (ep->on != static_cast<int>(on)) {
        ep->on = on;
        ep->dsp->setOn(on);
    }

    const int32_t streamGain = gControl.streamGain.load(std::memory_order_relaxed);
    const float logVolume =
            ep->mode == SB_MODE_MUSIC ? gControl.logVolume.load(std::memory_order_relaxed) : 0.0f;
    while (frames > 0) {
        size_t n = frames < SB_ENDPOINT_FRAMES ? frames : SB_ENDPOINT_FRAMES;
        SoundBooster_run(ep->dsp, SB_CHANNELS_QUAD, &ep->tracking, streamGain, logVolume, out, in,
                         n);
        in += SB_CHANNELS_STEREO * n;
        out += SB_CHANNELS_QUAD * n;
        frames -= n;
    }
    return 0;
}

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
