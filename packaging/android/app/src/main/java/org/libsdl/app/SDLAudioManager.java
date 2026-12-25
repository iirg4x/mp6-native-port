package org.libsdl.app;

import android.content.Context;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.util.Log;

class SDLAudioManager {
    private static final String TAG = "SDLAudio";
    private static volatile Devices devices;

    private static final class Devices extends AudioDeviceCallback {
        private final AudioManager manager;

        Devices(AudioManager manager) {
            this.manager = manager;
        }

        @Override
        public void onAudioDevicesAdded(AudioDeviceInfo[] added) {
            for (AudioDeviceInfo device : added) {
                if (devices != this) return;
                if (device.getType() == AudioDeviceInfo.TYPE_TELEPHONY) continue;
                nativeAddAudioDevice(device.isSource(), device.getProductName().toString(), device.getId());
            }
        }

        @Override
        public void onAudioDevicesRemoved(AudioDeviceInfo[] removed) {
            for (AudioDeviceInfo device : removed) {
                if (devices != this) return;
                if (device.getType() != AudioDeviceInfo.TYPE_TELEPHONY) {
                    nativeRemoveAudioDevice(device.isSource(), device.getId());
                }
            }
        }
    }

    // The default SDL driver follows the system route. Only subscribe when
    // the native driver explicitly requests device enumeration.
    static synchronized void registerAudioDeviceCallback() {
        Context context = SDL.getContext();
        if (context == null || devices != null) return;
        AudioManager audioManager = context.getApplicationContext().getSystemService(AudioManager.class);
        if (audioManager == null) return;
        Devices listener = new Devices(audioManager);
        devices = listener;
        try {
            // SDL expects its initial device list before this method returns.
            listener.onAudioDevicesAdded(audioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS));
            listener.onAudioDevicesAdded(audioManager.getDevices(AudioManager.GET_DEVICES_INPUTS));
            audioManager.registerAudioDeviceCallback(listener, null);
        } catch (RuntimeException e) {
            devices = null;
            Log.w(TAG, "Audio route changes unavailable", e);
        }
    }

    static synchronized void unregisterAudioDeviceCallback() {
        Devices listener = devices;
        devices = null;
        if (listener != null) {
            listener.manager.unregisterAudioDeviceCallback(listener);
        }
    }

    /** This method is called by SDL using JNI. */
    static void audioSetThreadPriority(boolean recording, int device_id) {
        try {

            /* Set thread name */
            if (recording) {
                Thread.currentThread().setName("SDLAudioC" + device_id);
            } else {
                Thread.currentThread().setName("SDLAudioP" + device_id);
            }

            /* Set thread priority */
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_AUDIO);

        } catch (Exception e) {
            Log.v(TAG, "modify thread properties failed " + e.toString());
        }
    }

    static native void nativeSetupJNI();

    static native void nativeRemoveAudioDevice(boolean recording, int deviceId);

    static native void nativeAddAudioDevice(boolean recording, String name, int deviceId);

}
