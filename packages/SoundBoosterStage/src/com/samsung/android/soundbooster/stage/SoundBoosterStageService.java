/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.samsung.android.soundbooster.stage;

import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.display.DisplayManager;
import android.media.AudioAttributes;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.media.AudioPlaybackConfiguration;
import android.media.audiofx.AudioEffect;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.os.SystemProperties;
import android.telephony.PhoneStateListener;
import android.telephony.TelephonyManager;
import android.util.Log;
import android.view.Display;

import java.util.List;
import java.util.UUID;
import java.util.concurrent.Executor;

public class SoundBoosterStageService extends Service {
    private static final String TAG = "SoundBoosterStage";

    private static final UUID EFFECT_TYPE_SOUNDBOOSTER =
            UUID.fromString("ee8aeac0-5d4b-11e5-a837-0800200c9a66");
    private static final UUID EFFECT_IMPL_SOUNDBOOSTER =
            UUID.fromString("50de45f0-5d4c-11e5-a837-0800200c9a66");

    private static final AudioAttributes MEDIA_ATTRIBUTES =
            new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).build();

    private static final int SB_PRIORITY = 100;
    private static final int SB_SESSION = 0;

    // Gain in millibels that the stream volume applies to the loudest stream playing. The
    // effect uses it when the device asks for volume tracking.
    private static final int SB_PARAM_STREAM_GAIN = 0x100;
    private static final float SB_MIN_STREAM_GAIN_DB = -96.0f;

    // Rotation of the display as Surface.ROTATION_*, for devices whose library places the
    // channels on the speakers itself.
    private static final int SB_PARAM_ROTATION = 1;
    private static final String SB_PROP_ROTATION = "ro.vendor.audio.soundbooster.rotation";

    private AudioManager mAudioManager;
    private DisplayManager mDisplayManager;
    private TelephonyManager mTelephonyManager;
    private AudioEffect mSbEffect;
    private Handler mHandler;
    private PhoneStateListener mPhoneStateListener;
    private AudioManager.AudioPlaybackCallback mPlaybackCallback;
    private AudioDeviceCallback mAudioDeviceCallback;
    private BroadcastReceiver mVolumeReceiver;
    private DisplayManager.DisplayListener mDisplayListener;
    private AudioManager.AudioServerStateCallback mAudioServerStateCallback;

    private boolean mLastShouldEnable = false;
    private long mLastUpdateMs = 0;
    private String mBypassReason = "";
    private int mLastStreamGain = Integer.MIN_VALUE;
    private boolean mReportRotation;
    private int mLastRotation = -1;
    private final Runnable mUpdateRunnable = this::updateStageDebounced;

    @Override
    public void onCreate() {
        super.onCreate();
        Log.i(TAG, "onCreate");

        mHandler = new Handler(Looper.getMainLooper());
        mAudioManager = getSystemService(AudioManager.class);
        mTelephonyManager = getSystemService(TelephonyManager.class);
        mDisplayManager = getSystemService(DisplayManager.class);
        mReportRotation = SystemProperties.getBoolean(SB_PROP_ROTATION, false);

        registerListeners();
        mHandler.postDelayed(mUpdateRunnable, 2000);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        mHandler.post(mUpdateRunnable);
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        unregisterListeners();
        setSbEnabled(false);
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private void registerListeners() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                Executor exec = getMainExecutor();
                mAudioManager.addOnModeChangedListener(
                        exec, mode -> mHandler.post(mUpdateRunnable));
            } catch (Exception e) {
                Log.w(TAG, "addOnModeChangedListener failed", e);
            }
        }

        try {
            mPhoneStateListener =
                    new PhoneStateListener() {
                        @Override
                        public void onCallStateChanged(int state, String phoneNumber) {
                            mHandler.post(mUpdateRunnable);
                        }
                    };
            mTelephonyManager.listen(mPhoneStateListener, PhoneStateListener.LISTEN_CALL_STATE);
        } catch (Exception e) {
            Log.w(TAG, "listen failed", e);
        }

        mPlaybackCallback =
                new AudioManager.AudioPlaybackCallback() {
                    @Override
                    public void onPlaybackConfigChanged(List<AudioPlaybackConfiguration> configs) {
                        mHandler.post(mUpdateRunnable);
                    }
                };
        try {
            mAudioManager.registerAudioPlaybackCallback(mPlaybackCallback, mHandler);
        } catch (Exception e) {
            Log.w(TAG, "registerAudioPlaybackCallback failed", e);
        }

        mAudioDeviceCallback =
                new AudioDeviceCallback() {
                    @Override
                    public void onAudioDevicesAdded(AudioDeviceInfo[] addedDevices) {
                        mHandler.post(mUpdateRunnable);
                    }

                    @Override
                    public void onAudioDevicesRemoved(AudioDeviceInfo[] removedDevices) {
                        mHandler.post(mUpdateRunnable);
                    }
                };
        try {
            mAudioManager.registerAudioDeviceCallback(mAudioDeviceCallback, mHandler);
        } catch (Exception e) {
            Log.w(TAG, "registerAudioDeviceCallback failed", e);
        }

        // A change of the volume must reach the effect without the delay of updateStage().
        mVolumeReceiver =
                new BroadcastReceiver() {
                    @Override
                    public void onReceive(Context context, Intent intent) {
                        updateStreamGain();
                    }
                };
        IntentFilter volumeFilter = new IntentFilter();
        volumeFilter.addAction(AudioManager.VOLUME_CHANGED_ACTION);
        volumeFilter.addAction(AudioManager.STREAM_MUTE_CHANGED_ACTION);
        volumeFilter.addAction(AudioManager.MASTER_MUTE_CHANGED_ACTION);
        registerReceiver(mVolumeReceiver, volumeFilter, null, mHandler, Context.RECEIVER_EXPORTED);

        // The effect does not survive a restart of the audio server.
        mAudioServerStateCallback =
                new AudioManager.AudioServerStateCallback() {
                    @Override
                    public void onAudioServerUp() {
                        Log.i(TAG, "audio server restarted");
                        setSbEnabled(false);
                        mHandler.post(mUpdateRunnable);
                    }
                };
        try {
            mAudioManager.setAudioServerStateCallback(
                    getMainExecutor(), mAudioServerStateCallback);
        } catch (Exception e) {
            Log.w(TAG, "setAudioServerStateCallback failed", e);
        }

        if (mReportRotation) {
            mDisplayListener =
                    new DisplayManager.DisplayListener() {
                        @Override
                        public void onDisplayAdded(int displayId) {}

                        @Override
                        public void onDisplayRemoved(int displayId) {}

                        @Override
                        public void onDisplayChanged(int displayId) {
                            if (displayId == Display.DEFAULT_DISPLAY) {
                                updateRotation();
                            }
                        }
                    };
            mDisplayManager.registerDisplayListener(mDisplayListener, mHandler);
        }
    }

    private void unregisterListeners() {
        try {
            if (mPhoneStateListener != null) {
                mTelephonyManager.listen(mPhoneStateListener, PhoneStateListener.LISTEN_NONE);
            }
        } catch (Exception ignored) {
        }
        try {
            if (mPlaybackCallback != null) {
                mAudioManager.unregisterAudioPlaybackCallback(mPlaybackCallback);
            }
        } catch (Exception ignored) {
        }
        try {
            if (mAudioDeviceCallback != null) {
                mAudioManager.unregisterAudioDeviceCallback(mAudioDeviceCallback);
            }
        } catch (Exception ignored) {
        }
        try {
            if (mVolumeReceiver != null) {
                unregisterReceiver(mVolumeReceiver);
            }
        } catch (Exception ignored) {
        }
        try {
            if (mAudioServerStateCallback != null) {
                mAudioManager.clearAudioServerStateCallback();
            }
        } catch (Exception ignored) {
        }
        if (mDisplayListener != null) {
            mDisplayManager.unregisterDisplayListener(mDisplayListener);
        }
    }

    private void updateStageDebounced() {
        // The playback callback leads here too. A stream that starts may be louder than the
        // ones playing, so do not hold its volume back.
        updateStreamGain();

        long now = SystemClock.elapsedRealtime();
        if (now - mLastUpdateMs < 300) {
            mHandler.removeCallbacks(mUpdateRunnable);
            mHandler.postDelayed(this::updateStageDebounced, 300 - (now - mLastUpdateMs));
            return;
        }
        mLastUpdateMs = now;
        updateStage();
    }

    private void updateStage() {
        boolean shouldEnable = shouldEnableSb();
        if (shouldEnable != mLastShouldEnable) {
            String reason = shouldEnable ? "Speaker" : mBypassReason;
            Log.i(TAG, "shouldEnable=" + shouldEnable + " (" + reason + ")");
            mLastShouldEnable = shouldEnable;
        }

        setSbEnabled(shouldEnable);
        updateStreamGain();
    }

    /**
     * Gain of the stream volume on the speaker for the loudest stream that plays, or for media
     * when nothing plays. It comes from the volume index and the volume curve, so it only
     * changes when the volume or the set of playing streams does.
     */
    private int getStreamGain() {
        float gainDb = Float.NEGATIVE_INFINITY;
        boolean playing = false;
        try {
            for (AudioPlaybackConfiguration cfg : mAudioManager.getActivePlaybackConfigurations()) {
                AudioAttributes attr = cfg.getAudioAttributes();
                if (!cfg.isActive() || attr == null) {
                    continue;
                }
                playing = true;
                gainDb = Math.max(gainDb, getStreamGainDb(attr.getVolumeControlStream()));
            }
        } catch (Exception e) {
            Log.w(TAG, "getActivePlaybackConfigurations failed", e);
        }
        if (!playing) {
            gainDb = getStreamGainDb(AudioManager.STREAM_MUSIC);
        }
        gainDb = Math.max(SB_MIN_STREAM_GAIN_DB, Math.min(0.0f, gainDb));
        return Math.round(gainDb * 100.0f);
    }

    private float getStreamGainDb(int stream) {
        if (stream == AudioManager.USE_DEFAULT_STREAM_TYPE) {
            stream = AudioManager.STREAM_MUSIC;
        }
        try {
            if (mAudioManager.isStreamMute(stream)) {
                return Float.NEGATIVE_INFINITY;
            }
            float gainDb =
                    mAudioManager.getStreamVolumeDb(
                            stream,
                            mAudioManager.getStreamVolume(stream),
                            AudioDeviceInfo.TYPE_BUILTIN_SPEAKER);
            return Float.isNaN(gainDb) ? 0.0f : gainDb;
        } catch (Exception e) {
            // Full volume is the safe assumption: it selects the most protective tuning.
            return 0.0f;
        }
    }

    private synchronized void updateStreamGain() {
        if (mSbEffect == null) {
            return;
        }
        int streamGain = getStreamGain();
        if (streamGain == mLastStreamGain) {
            return;
        }
        try {
            mSbEffect.setParameter(SB_PARAM_STREAM_GAIN, streamGain);
            mLastStreamGain = streamGain;
        } catch (Exception e) {
            Log.w(TAG, "setParameter failed", e);
        }
    }

    private synchronized void updateRotation() {
        if (mSbEffect == null || !mReportRotation) {
            return;
        }
        Display display = mDisplayManager.getDisplay(Display.DEFAULT_DISPLAY);
        if (display == null) {
            return;
        }
        int rotation = display.getRotation();
        if (rotation == mLastRotation) {
            return;
        }
        try {
            mSbEffect.setParameter(SB_PARAM_ROTATION, rotation);
            mLastRotation = rotation;
        } catch (Exception e) {
            Log.w(TAG, "setParameter failed", e);
        }
    }

    private boolean shouldEnableSb() {
        int mode = mAudioManager.getMode();
        if (mode == AudioManager.MODE_IN_COMMUNICATION || mode == AudioManager.MODE_IN_CALL) {
            mBypassReason = "VoIP";
            return false;
        }

        try {
            if (mTelephonyManager.getCallState() == TelephonyManager.CALL_STATE_OFFHOOK) {
                mBypassReason = "call in progress";
                return false;
            }
        } catch (SecurityException ignored) {
        }

        // Only the device that media plays on matters: a headset that is connected while media
        // has been moved to the speaker must not turn the effect off.
        int mediaDevice = getMediaDeviceType();
        if (mediaDevice != AudioDeviceInfo.TYPE_UNKNOWN && isExternalDevice(mediaDevice)) {
            mBypassReason = "media on " + deviceTypeName(mediaDevice);
            return false;
        }

        return true;
    }

    /**
     * Type of the device that media plays on: that of a media or game stream that plays, else
     * the device the audio policy routes media to, else TYPE_UNKNOWN.
     */
    private int getMediaDeviceType() {
        try {
            for (AudioPlaybackConfiguration cfg : mAudioManager.getActivePlaybackConfigurations()) {
                AudioAttributes attr = cfg.getAudioAttributes();
                AudioDeviceInfo outDevice = cfg.getAudioDeviceInfo();
                if (!cfg.isActive() || attr == null || outDevice == null) {
                    continue;
                }
                if (attr.getUsage() == AudioAttributes.USAGE_MEDIA
                        || attr.getUsage() == AudioAttributes.USAGE_GAME) {
                    return outDevice.getType();
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "getActivePlaybackConfigurations failed", e);
        }

        try {
            List<AudioDeviceInfo> devices =
                    mAudioManager.getAudioDevicesForAttributes(MEDIA_ATTRIBUTES);
            if (devices != null && !devices.isEmpty()) {
                return devices.get(0).getType();
            }
        } catch (Exception e) {
            Log.w(TAG, "getAudioDevicesForAttributes failed", e);
        }
        return AudioDeviceInfo.TYPE_UNKNOWN;
    }

    private static boolean isExternalDevice(int type) {
        switch (type) {
            case AudioDeviceInfo.TYPE_BUILTIN_SPEAKER:
            case AudioDeviceInfo.TYPE_BUILTIN_SPEAKER_SAFE:
            case AudioDeviceInfo.TYPE_BUILTIN_EARPIECE:
            case AudioDeviceInfo.TYPE_TELEPHONY:
                return false;
            default:
                return true;
        }
    }

    private static String deviceTypeName(int type) {
        switch (type) {
            case AudioDeviceInfo.TYPE_BUILTIN_EARPIECE:
                return "Earpiece";
            case AudioDeviceInfo.TYPE_BUILTIN_SPEAKER:
                return "Speaker";
            case AudioDeviceInfo.TYPE_BUILTIN_SPEAKER_SAFE:
                return "Speaker Safe";
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
                return "Wired Headset";
            case AudioDeviceInfo.TYPE_WIRED_HEADPHONES:
                return "Wired Headphones";
            case AudioDeviceInfo.TYPE_BLUETOOTH_SCO:
                return "Bluetooth SCO";
            case AudioDeviceInfo.TYPE_BLUETOOTH_A2DP:
                return "A2DP";
            case AudioDeviceInfo.TYPE_USB_DEVICE:
                return "USB Device";
            case AudioDeviceInfo.TYPE_USB_HEADSET:
                return "USB Headset";
            case AudioDeviceInfo.TYPE_HDMI:
                return "HDMI";
            case AudioDeviceInfo.TYPE_HDMI_ARC:
                return "HDMI ARC";
            case AudioDeviceInfo.TYPE_HDMI_EARC:
                return "HDMI eARC";
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
                return "BLE Headset";
            case AudioDeviceInfo.TYPE_BLE_SPEAKER:
                return "BLE Speaker";
            case AudioDeviceInfo.TYPE_BLE_BROADCAST:
                return "BLE Broadcast";
            case AudioDeviceInfo.TYPE_HEARING_AID:
                return "Hearing Aid";
            case AudioDeviceInfo.TYPE_LINE_ANALOG:
                return "Line Analog";
            case AudioDeviceInfo.TYPE_LINE_DIGITAL:
                return "Line Digital";
            case AudioDeviceInfo.TYPE_DOCK:
                return "Dock";
            case AudioDeviceInfo.TYPE_DOCK_ANALOG:
                return "Dock Analog";
            case AudioDeviceInfo.TYPE_TELEPHONY:
                return "Telephony";
            default:
                return "Unknown (" + type + ")";
        }
    }

    private synchronized void setSbEnabled(boolean enable) {
        if (enable) {
            if (mSbEffect != null) {
                try {
                    if (!mSbEffect.getEnabled()) {
                        mSbEffect.setEnabled(true);
                    }
                } catch (Exception e) {
                    releaseSb();
                    createSb();
                }
                return;
            }
            createSb();
        } else {
            releaseSb();
        }
    }

    private void createSb() {
        if (mSbEffect != null) return;
        try {
            if (!isEffectTypeAvailable(EFFECT_TYPE_SOUNDBOOSTER)) {
                Log.w(TAG, "effect type not available");
                return;
            }
            mSbEffect =
                    new AudioEffect(
                            EFFECT_TYPE_SOUNDBOOSTER,
                            EFFECT_IMPL_SOUNDBOOSTER,
                            SB_PRIORITY,
                            SB_SESSION);
            mSbEffect.setEnabled(true);
            mLastStreamGain = Integer.MIN_VALUE;
            updateStreamGain();
            mLastRotation = -1;
            updateRotation();
            Log.i(TAG, "effect created");
        } catch (Exception e) {
            Log.e(TAG, "create failed", e);
            releaseSb();
        }
    }

    private static boolean isEffectTypeAvailable(UUID type) {
        try {
            return AudioEffect.isEffectTypeAvailable(type);
        } catch (Exception ignored) {
            try {
                for (AudioEffect.Descriptor d : AudioEffect.queryEffects()) {
                    if (d.type.equals(type)) return true;
                }
            } catch (Exception ignored2) {
            }
        }
        return false;
    }

    private void releaseSb() {
        if (mSbEffect == null) return;
        Log.i(TAG, "effect released");
        try {
            mSbEffect.setEnabled(false);
        } catch (Exception ignored) {
        }
        try {
            mSbEffect.release();
        } catch (Exception ignored) {
        }
        mSbEffect = null;
    }
}
