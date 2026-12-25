package org.libsdl.app;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

public final class AndroidLifecycleTest {
    public static void main(String[] args) throws Exception {
        SDLActivity first = new SDLActivity();
        AudioManager routes = first.routes;
        SDLAudioManager.registerAudioDeviceCallback();
        SDLAudioManager.registerAudioDeviceCallback();
        assert routes.listeners == 1;
        assert AudioEvents.events.equals(Arrays.asList("output 1", "input 2"));
        AudioDeviceCallback stale = routes.listener;
        stale.onAudioDevicesRemoved(routes.getDevices(AudioManager.GET_DEVICES_OUTPUTS));
        assert AudioEvents.events.get(2).equals("removed 1");

        SDLClipboardHandler oldClipboard = first.mClipboardHandler;
        oldClipboard.clipboardSetText("one");
        assert "one".equals(oldClipboard.clipboardGetText());
        oldClipboard.clipboardSetText("");
        assert !oldClipboard.clipboardHasText() && first.clipboard.listeners == 1;
        oldClipboard.onPrimaryClipChanged();
        assert SDLActivity.changes == 1;

        CountDownLatch stop = new CountDownLatch(1);
        Thread game = new Thread(() -> {
            try {
                if (!stop.await(8, TimeUnit.SECONDS)) throw new AssertionError("shutdown watchdog");
            } catch (InterruptedException e) {
                throw new AssertionError(e);
            }
        });
        first.mSDLThread = game;
        game.start();
        try {
            first.onDestroy();
            assert first.systemDestroyed && first.quitRequested == 1 && first.quit == 0;
            assert game.isAlive() && SDL.getContext() == first && first.mSurface.paused;
            assert routes.listeners == 0 && first.clipboard.listeners == 0;
            first.mainFinished(Thread.currentThread());
            assert first.quit == 0;
        } finally {
            stop.countDown();
            game.join(2000);
        }
        assert !game.isAlive();
        first.mainFinished(game);
        first.mainFinished(game);
        assert first.quit == 1 && SDL.getContext() == null && first.mSurface == null;
        SDLAudioManager.registerAudioDeviceCallback();
        assert routes.listeners == 0;

        SDLActivity second = new SDLActivity();
        SDLAudioManager.registerAudioDeviceCallback();
        assert second.routes.listeners == 1;
        int prior = AudioEvents.events.size();
        stale.onAudioDevicesAdded(routes.getDevices(AudioManager.GET_DEVICES_INPUTS));
        stale.onAudioDevicesRemoved(routes.getDevices(AudioManager.GET_DEVICES_OUTPUTS));
        oldClipboard.onPrimaryClipChanged();
        oldClipboard.clipboardSetText("stale");
        oldClipboard.close();
        first.mainFinished(game);
        assert SDL.getContext() == second && first.clipboard.listeners == 0;
        assert AudioEvents.events.size() == prior && SDLActivity.changes == 1;
        second.mSDLThread = game;
        second.mainFinished(game);
        assert second.finishing;
        second.onDestroy();
        assert second.quit == 1 && second.routes.listeners == 0 && second.clipboard.listeners == 0;

        SDLActivity failed = new SDLActivity();
        failed.mBrokenLibraries = true;
        failed.onDestroy();
        assert failed.quit == 0 && failed.quitRequested == 0 && SDL.getContext() == null;
    }
}

class Context {
    final AudioManager routes = new AudioManager();
    final ClipboardManager clipboard = new ClipboardManager();
    Context getApplicationContext() { return this; }
    <T> T getSystemService(Class<T> type) {
        return type.cast(type == AudioManager.class ? routes : clipboard);
    }
    boolean systemDestroyed;
    protected void onDestroy() { systemDestroyed = true; }
}

class SDL {
    private static Context context;
    static void setContext(Context c) { context = c; SDLAudioManager.unregisterAudioDeviceCallback(); }
    static Context getContext() { return context; }
}

class SDLActivity extends Context {
    static SDLActivity mSingleton;
    static int changes;
    boolean shuttingDown, mBrokenLibraries, mSDLMainFinished, finishing;
    Object rehideSystemUi, mLayout, mTextEdit, mCursors, mMotionListener, mFileDialogState;
    int quit, quitRequested;
    Thread mSDLThread;
    View commandHandler = new View(), mSurface = new View();
    HIDDeviceManager mHIDDeviceManager = new HIDDeviceManager();
    SDLClipboardHandler mClipboardHandler;
    SDLActivity() {
        mSingleton = this;
        SDL.setContext(this);
        mClipboardHandler = new SDLClipboardHandler();
    }
    View getWindow() { return commandHandler; }
    static void onNativeClipboardChanged() { changes++; }
    void nativeSendQuit() { quitRequested++; }
    void nativeQuit() { quit++; }
    boolean isFinishing() { return finishing; }
    void finish() { finishing = true; }

    /* activity shutdown */
}

class View {
    boolean paused;
    View getDecorView() { return this; }
    View getHolder() { return this; }
    void removeCallback(View other) { assert other == this; }
    void removeCallbacks(Object runnable) {}
    void removeCallbacksAndMessages(Object token) {}
    void setOnSystemUiVisibilityChangeListener(Object listener) {}
    void handlePause() { paused = true; }
}
class HIDDeviceManager { static void release(HIDDeviceManager m) {} }
class Log { static void w(String tag, String text, Throwable e) { throw new AssertionError(e); } }
class ClipboardManager {
    interface OnPrimaryClipChangedListener { void onPrimaryClipChanged(); }
    int listeners;
    ClipData clip;
    void addPrimaryClipChangedListener(OnPrimaryClipChangedListener listener) { assert ++listeners == 1; }
    void removePrimaryClipChangedListener(OnPrimaryClipChangedListener listener) { assert --listeners == 0; }
    void setPrimaryClip(ClipData value) { clip = value; }
    void clearPrimaryClip() { clip = null; }
    boolean hasPrimaryClip() { return clip != null; }
    ClipData getPrimaryClip() { return clip; }
}
class ClipData {
    static class Item {
        String text;
        CharSequence getText() { return text; }
    }
    final Item item = new Item();
    static ClipData newPlainText(Object label, String text) {
        ClipData clip = new ClipData();
        clip.item.text = text;
        return clip;
    }
    int getItemCount() { return 1; }
    Item getItemAt(int index) { return item; }
}
class AudioManager {
    static final int GET_DEVICES_INPUTS = 1, GET_DEVICES_OUTPUTS = 2;
    AudioDeviceCallback listener;
    int listeners;
    AudioDeviceInfo[] getDevices(int flag) {
        if (flag == GET_DEVICES_INPUTS) return new AudioDeviceInfo[]{new AudioDeviceInfo(2)};
        return new AudioDeviceInfo[]{new AudioDeviceInfo(1), new AudioDeviceInfo(3)};
    }
    void registerAudioDeviceCallback(AudioDeviceCallback l, Object h) {
        listener = l;
        assert ++listeners == 1;
    }
    void unregisterAudioDeviceCallback(AudioDeviceCallback l) {
        assert l == listener && --listeners == 0;
        listener = null;
    }
}
class AudioDeviceInfo {
    static final int TYPE_TELEPHONY = 3;
    final int id;
    AudioDeviceInfo(int device) { id = device; }
    boolean isSource() { return id == 2; }
    int getId() { return id; }
    int getType() { return id; }
    String getProductName() { return "device"; }
}
abstract class AudioDeviceCallback {
    public abstract void onAudioDevicesAdded(AudioDeviceInfo[] devices);
    public abstract void onAudioDevicesRemoved(AudioDeviceInfo[] devices);
}
class AudioEvents {
    static final List<String> events = new ArrayList<>();
    static void nativeAddAudioDevice(boolean recording, String name, int id) {
        events.add((recording ? "input " : "output ") + id);
    }
    static void nativeRemoveAudioDevice(boolean recording, int id) { events.add("removed " + id); }
}
