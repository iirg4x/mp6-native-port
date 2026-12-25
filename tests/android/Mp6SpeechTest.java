package com.mp6.game;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;

/** Test-only Android and JNI doubles. Nothing here belongs to the APK. */
class SpeechCallbacks {
    static int partial, answers, empty, stopped, errors;
    static String last;

    static void nativeResult(String[] words, float[] scores, boolean complete) {
        if (complete) ++answers;
        else ++partial;
        if (words.length == 0) ++empty;
        else last = words[0];
    }
    static void nativeStopped(String message) { ++stopped; }
    static void nativeError(String message) { ++errors; }
}

class Looper {
    static Looper getMainLooper() { return new Looper(); }
}

class Handler {
    private static final ArrayDeque<Runnable> queue = new ArrayDeque<>();
    Handler(Looper looper) {}
    boolean post(Runnable task) { return queue.add(task); }
    static void drain() {
        int budget = 64;
        while (!queue.isEmpty()) {
            if (--budget == 0) throw new AssertionError("unbounded restart");
            queue.remove().run();
        }
    }
}

class SDL { static Context getContext() { return new Context(); } }
class Context { String getPackageName() { return "com.mp6.game"; } }
class Build { static class VERSION { static final int SDK_INT = 36; } }
class Intent {
    Intent(String action) {}
    void putExtra(String name, Object value) {}
    void putStringArrayListExtra(String name, ArrayList<String> value) {}
}

class Bundle {
    final String text;
    Bundle(String text) { this.text = text; }
    ArrayList<String> getStringArrayList(String name) {
        return new ArrayList<>(Collections.singletonList(text));
    }
    float[] getFloatArray(String name) { return new float[] {1.0f}; }
}

class RecognizerIntent {
    static final String ACTION_RECOGNIZE_SPEECH = "", EXTRA_LANGUAGE_MODEL = "",
        LANGUAGE_MODEL_FREE_FORM = "", EXTRA_LANGUAGE = "", EXTRA_MAX_RESULTS = "",
        EXTRA_PARTIAL_RESULTS = "", EXTRA_PREFER_OFFLINE = "", EXTRA_CALLING_PACKAGE = "",
        EXTRA_BIASING_STRINGS = "";
}

interface RecognitionListener {
    void onReadyForSpeech(Bundle params);
    void onBeginningOfSpeech();
    void onRmsChanged(float value);
    void onBufferReceived(byte[] buffer);
    void onEndOfSpeech();
    void onEvent(int event, Bundle params);
    void onPartialResults(Bundle results);
    void onResults(Bundle results);
    void onError(int error);
}

class SpeechRecognizer {
    static final String RESULTS_RECOGNITION = "words", CONFIDENCE_SCORES = "scores";
    static final int ERROR_NO_MATCH = 7, ERROR_SPEECH_TIMEOUT = 6, ERROR_INSUFFICIENT_PERMISSIONS = 9;
    static SpeechRecognizer live;
    static boolean failStart, failFinish, failCancel;
    static int starts, destroys, finishes;
    RecognitionListener listener;

    static boolean isRecognitionAvailable(Context context) { return true; }
    static SpeechRecognizer createSpeechRecognizer(Context context) {
        assert live == null;
        return live = new SpeechRecognizer();
    }
    void setRecognitionListener(RecognitionListener value) { listener = value; }
    void startListening(Intent intent) {
        if (failStart) throw new IllegalStateException();
        ++starts;
    }
    void stopListening() {
        if (failFinish) throw new IllegalStateException();
        ++finishes;
    }
    void cancel() {
        if (failCancel) throw new IllegalStateException();
        listener.onError(5);
    }
    void destroy() {
        assert live == this;
        ++destroys;
        live = null;
    }
}

public final class Mp6SpeechTest extends SpeechCallbacks {
    private static RecognitionListener start(boolean continuous) {
        Mp6Speech.start(new String[] {"left", "right"}, continuous);
        Handler.drain();
        return SpeechRecognizer.live.listener;
    }

    public static void main(String[] args) {
        Mp6Speech.resume();
        assert SpeechRecognizer.live == null;
        RecognitionListener first = start(true);
        first.onPartialResults(new Bundle("left"));
        assert partial == 1;
        Mp6Speech.pause();
        assert SpeechRecognizer.live == null && SpeechRecognizer.destroys == 1;
        first.onResults(new Bundle("stale"));
        assert answers == 0 && stopped == 0;

        Mp6Speech.resume();
        Mp6Speech.resume();
        assert SpeechRecognizer.starts == 2;
        RecognitionListener resumed = SpeechRecognizer.live.listener;
        first.onError(9);
        first.onPartialResults(new Bundle("late"));
        assert errors == 0 && partial == 1;
        resumed.onResults(new Bundle("right"));
        resumed.onResults(new Bundle("duplicate"));
        Handler.drain();
        assert answers == 1 && "right".equals(last) && SpeechRecognizer.starts == 3;
        RecognitionListener next = SpeechRecognizer.live.listener;
        resumed.onResults(new Bundle("old utterance"));
        assert answers == 1 && next != resumed;
        Mp6Speech.stop();
        next.onResults(new Bundle("racing stop"));
        Handler.drain();
        assert answers == 1 && SpeechRecognizer.live == null;

        // Results posted by an old service cannot affect a replacement.
        RecognitionListener old = start(true);
        old.onError(7);
        Mp6Speech.start(null, false);
        Handler.drain();
        old.onResults(new Bundle("old session"));
        assert answers == 2 && empty == 1 && SpeechRecognizer.starts == 5;
        Mp6Speech.finish();
        Mp6Speech.finish();
        Handler.drain();
        assert SpeechRecognizer.finishes == 1;
        SpeechRecognizer.live.listener.onResults(new Bundle("left"));
        Mp6Speech.pause();
        Mp6Speech.resume();
        assert answers == 3 && "left".equals(last) && SpeechRecognizer.live == null;

        // A request can arrive while Android is still showing a dialog.
        Mp6Speech.pause();
        Mp6Speech.start(null, false);
        Handler.drain();
        assert SpeechRecognizer.live == null;
        Mp6Speech.finish();
        Handler.drain();
        Mp6Speech.resume();
        assert empty == 2 && SpeechRecognizer.live == null;
        start(false);
        Mp6Speech.finish();
        Handler.drain();
        Mp6Speech.pause();
        Mp6Speech.resume();
        assert empty == 3 && SpeechRecognizer.live == null;

        start(true).onError(9);
        assert empty == 4 && errors == 1 && SpeechRecognizer.live == null;
        SpeechRecognizer.failStart = true;
        Mp6Speech.start(null, false);
        Handler.drain();
        SpeechRecognizer.failStart = false;
        assert empty == 5 && errors == 2 && SpeechRecognizer.live == null;
        start(false);
        SpeechRecognizer.failFinish = SpeechRecognizer.failCancel = true;
        Mp6Speech.finish();
        Handler.drain();
        SpeechRecognizer.failFinish = SpeechRecognizer.failCancel = false;
        assert empty == 6 && SpeechRecognizer.live == null;
        start(false).onError(8);
        assert stopped == 1 && SpeechRecognizer.live == null;

        // Destruction must invalidate queued restarts and queued new requests.
        start(true).onError(6);
        Mp6Speech.start(null, false);
        Mp6Speech.destroy();
        Handler.drain();
        Mp6Speech.resume();
        assert empty == 7 && SpeechRecognizer.live == null;
    }
}
