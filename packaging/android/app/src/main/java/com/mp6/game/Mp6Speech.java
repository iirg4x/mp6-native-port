/* MP6 native port -- Android half of the GameCube Microphone's speech
 * backend (include/mp6_mic.h, src/mic/speech_android.c).
 *
 * Wraps android.speech.SpeechRecognizer, the device's own recognizer
 * service (Google's on most phones, Samsung's on some), which captures the
 * microphone itself. The game's word list is passed as biasing strings on
 * Android 13+, and every hypothesis goes back to native code as text, where
 * the shared matcher maps it onto the minigame's words.
 *
 * SpeechRecognizer must be created and driven on the main thread; native
 * code calls these static methods from the game thread, so every call posts
 * to the main looper. The record permission is requested natively through
 * SDL before start() is ever called. Natives are registered by
 * speech_android.c (the game library is not loaded through
 * System.loadLibrary, so JNI's name lookup cannot find them on its own). */
package com.mp6.game;

import android.content.Context;
import android.content.Intent;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.speech.RecognitionListener;
import android.speech.RecognizerIntent;
import android.speech.SpeechRecognizer;

import java.util.ArrayList;
import java.util.Arrays;

import org.libsdl.app.SDL;

public final class Mp6Speech {
    static native void nativeResult(String[] alternatives, float[] confidences, boolean isFinal);
    static native void nativeStopped(String reason);
    static native void nativeError(String message);

    private static final Handler sMain = new Handler(Looper.getMainLooper());
    private static SpeechRecognizer sRecognizer;
    // The game thread invalidates callbacks immediately, before the posted
    // stop reaches the UI thread. All other state belongs to the UI thread.
    private static volatile Request sRequested;
    private static Request sActive;
    private static Listener sListener;
    private static boolean sResumed;

    private static final class Request {
        final String[] phrases;
        final boolean continuous;
        boolean finishing;

        Request(String[] phrases, boolean continuous) {
            this.phrases = phrases != null ? phrases : new String[0];
            this.continuous = continuous;
        }
    }

    private Mp6Speech() {}

    public static boolean available() {
        Context ctx = SDL.getContext();
        return ctx != null && SpeechRecognizer.isRecognitionAvailable(ctx);
    }

    public static void start(String[] phrases, boolean continuous) {
        Request request = new Request(phrases, continuous);
        sRequested = request;
        sMain.post(() -> {
            if (request != sRequested) return;
            releaseRecognizer();
            sActive = request;
            listen(request);
        });
    }

    /** Talk button released: end this utterance and deliver its result. */
    public static void finish() {
        Request request = sRequested;
        if (request == null) return;
        sMain.post(() -> {
            if (!current(request) || request.finishing) return;
            request.finishing = true;
            if (sListener == null) {
                noAnswer(request);
                return;
            }
            try {
                sRecognizer.stopListening();
            } catch (RuntimeException e) {
                noAnswer(request);
            }
        });
    }

    public static void stop() {
        sRequested = null;
        sMain.post(() -> {
            sActive = null;
            releaseRecognizer();
        });
    }

    // Activity callbacks already run on the UI thread. Never bind a service
    // just because the game resumed, or restart a completed one-shot answer.
    static void resume() {
        sResumed = true;
        if (sActive != null) listen(sActive);
    }

    static void pause() {
        sResumed = false;
        releaseRecognizer();
        if (sActive != null && sActive.finishing) noAnswer(sActive);
    }

    static void destroy() {
        sResumed = false;
        sRequested = sActive = null;
        releaseRecognizer();
    }

    private static boolean current(Request request) {
        return request == sActive && request == sRequested;
    }

    private static void releaseRecognizer() {
        // Detach first. Some services post a last callback during cancellation.
        sListener = null;
        SpeechRecognizer recognizer = sRecognizer;
        sRecognizer = null;
        if (recognizer == null) return;
        try {
            recognizer.cancel();
        } catch (RuntimeException ignored) {
            // A service that already disconnected still needs destroy().
        }
        try {
            recognizer.destroy();
        } catch (RuntimeException ignored) {
            // There is no live handle to reuse after a service disconnect.
        }
    }

    private static void noAnswer(Request request) {
        if (!current(request)) return;
        sActive = null;
        releaseRecognizer();
        nativeResult(new String[0], null, true);
    }

    private static void listen(Request request) {
        if (!sResumed || !current(request) || request.finishing || sListener != null) return;
        Context ctx = SDL.getContext();
        if (ctx == null) {
            noAnswer(request);
            return;
        }
        Intent intent = new Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH);
        intent.putExtra(RecognizerIntent.EXTRA_LANGUAGE_MODEL, RecognizerIntent.LANGUAGE_MODEL_FREE_FORM);
        intent.putExtra(RecognizerIntent.EXTRA_LANGUAGE, "en-US");
        intent.putExtra(RecognizerIntent.EXTRA_MAX_RESULTS, 5);
        intent.putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, true);
        intent.putExtra(RecognizerIntent.EXTRA_PREFER_OFFLINE, true);
        intent.putExtra(RecognizerIntent.EXTRA_CALLING_PACKAGE, ctx.getPackageName());
        if (Build.VERSION.SDK_INT >= 33 && request.phrases.length > 0) {
            intent.putStringArrayListExtra(RecognizerIntent.EXTRA_BIASING_STRINGS,
                    new ArrayList<>(Arrays.asList(request.phrases)));
        }
        try {
            if (sRecognizer == null) sRecognizer = SpeechRecognizer.createSpeechRecognizer(ctx);
            sListener = new Listener(request);
            sRecognizer.setRecognitionListener(sListener);
            sRecognizer.startListening(intent);
        } catch (RuntimeException e) {
            if (!current(request)) return;
            nativeError("Speech recognition is not available on this device");
            noAnswer(request);
        }
    }

    private static void deliver(Bundle bundle, boolean isFinal) {
        ArrayList<String> texts = bundle != null
                ? bundle.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION) : null;
        float[] scores = bundle != null ? bundle.getFloatArray(SpeechRecognizer.CONFIDENCE_SCORES) : null;
        String[] alternatives = texts != null ? texts.toArray(new String[0]) : new String[0];
        if (!isFinal && alternatives.length == 0) return;
        nativeResult(alternatives, scores != null && scores.length == alternatives.length ? scores : null, isFinal);
    }

    private static final class Listener implements RecognitionListener {
        private final Request request;

        Listener(Request request) {
            this.request = request;
        }

        private boolean listening() {
            return this == sListener && current(request) && sResumed;
        }

        private void complete(Bundle results) {
            if (!listening()) return;
            sListener = null;
            deliver(results, true);
            if (request.continuous && !request.finishing) {
                sMain.post(() -> listen(request));
            } else {
                sActive = null;
                releaseRecognizer();
            }
        }

        @Override public void onReadyForSpeech(Bundle params) {}
        @Override public void onBeginningOfSpeech() {}
        @Override public void onRmsChanged(float rmsdB) {}
        @Override public void onBufferReceived(byte[] buffer) {}
        @Override public void onEndOfSpeech() {}
        @Override public void onEvent(int eventType, Bundle params) {}

        @Override public void onPartialResults(Bundle partialResults) {
            if (listening()) deliver(partialResults, false);
        }

        @Override public void onResults(Bundle results) {
            complete(results);
        }

        @Override public void onError(int error) {
            if (!listening()) return;
            switch (error) {
                case SpeechRecognizer.ERROR_NO_MATCH:
                case SpeechRecognizer.ERROR_SPEECH_TIMEOUT:
                    complete(null);
                    return;
                case SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS:
                    nativeError("Microphone permission is off for Starlit Party");
                    noAnswer(request);
                    return;
                default:
                    sActive = null;
                    releaseRecognizer();
                    nativeStopped("Speech recognition stopped");
            }
        }
    }
}
