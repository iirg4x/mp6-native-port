/* MP6 native port -- the one activity.
 *
 * SDL uses a common game activity and a build-specific parent. The native
 * loader chain starts in src/android/mp6shell.c.
 *
 *   System.loadLibrary("main")           -- libmain.so JNI_OnLoad reserves
 *                                           the low region, android_dlopen_ext
 *                                           loads libmp6game.so INTO it, and
 *                                           chains SDL3-static's JNI_OnLoad
 *                                           (RegisterNatives).
 *   nativeRunMain(getMainSharedObject(), -- dlopens libmp6game.so AGAIN
 *                 getMainFunction(), ...)   (bionic dedupes to the low
 *                                           module) and runs
 *                                           mp6_android_main on the SDL
 *                                           thread.
 *
 * Launch and update hooks belong to the selected build variant.
 *
 *   - SAF folder onboarding (the mp6* statics below): the launcher's
 *     "Select Folder" action fires ACTION_OPEN_DOCUMENT_TREE here (SAF
 *     trees have no filesystem path, so both the pick AND the copy-import
 *     live on this side; the disc-image path never touches this -- SDL3's
 *     own ACTION_OPEN_DOCUMENT dialog + content:// fd bridge serve the
 *     native nod importer). src/android/saf_bridge.c polls these
 *     statics from the SDL thread once per launcher frame. Mp6TreeImport handles
 *     the copy on a worker that can outlive the window.
 *     Contract mirror of src/content/content_import.cpp: same wanted
 *     file set, same GP6E01 validation, sys/fst.bin written LAST so a torn
 *     import never presents as bootable content.
 */
package com.mp6.game;

import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;

public class Mp6Activity extends Mp6BuildActivity {

    @Override
    protected String[] getLibraries() {
        // Only the bootstrap. libmp6game.so must NOT be listed here: a
        // System.loadLibrary would place it at a loader-chosen HIGH address,
        // violating the low-image invariant the bootstrap exists to enforce.
        return new String[] { "main" };
    }

    @Override
    protected String getMainSharedObject() {
        // SDL_RunApp + SDL3 itself live inside the game image; nativeRunMain's
        // dlopen of this exact path dedupes onto the already-low-loaded module.
        return getContext().getApplicationInfo().nativeLibraryDir + "/libmp6game.so";
    }

    @Override
    protected String getMainFunction() {
        return "mp6_android_main"; // src/main_native.c's android entry
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        hideSystemBars();
    }

    @Override
    protected void onResume() {
        super.onResume();
        Mp6Speech.resume();
        getWindow().getDecorView().post(this::hideSystemBars);
    }

    @Override
    protected void onPause() {
        Mp6Speech.pause();
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        Mp6Speech.destroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            hideSystemBars();
        }
    }

    private void hideSystemBars() {
        if (Build.VERSION.SDK_INT >= 30) {
            getWindow().setDecorFitsSystemWindows(false);
            final WindowInsetsController controller = getWindow().getInsetsController();
            if (controller != null) {
                controller.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                // Do not hide the IME: console typing still needs the keyboard.
                controller.hide(WindowInsets.Type.systemBars());
            }
            return;
        }
        // Immersive-sticky fullscreen (pre-androidx API so the app needs no
        // library dependencies at all).
        final View decor = getWindow().getDecorView();
        decor.setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                        | View.SYSTEM_UI_FLAG_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    /* ===================================================================
     * A4: SAF folder onboarding (see file header). Everything below is the
     * Java half of src/android/saf_bridge.c.
     * =================================================================== */

    private static final int MP6_REQUEST_FOLDER = 0x4D36; // 'M''6'; clear of SDL's dialog codes

    private static final Object sSafLock = new Object();
    private static String sPickedTree = null;      // tree URI, "" pending, "!cancelled"

    /** Native (saf_bridge.c): fire the ACTION_OPEN_DOCUMENT_TREE picker. */
    public static void mp6OpenFolderPicker() {
        final Mp6Activity activity = (Mp6Activity) mSingleton;
        synchronized (sSafLock) {
            sPickedTree = activity == null ? "!cancelled" : null;
        }
        if (activity == null) return;
        activity.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    if (mSingleton != activity || activity.isFinishing() || activity.isDestroyed()) {
                        synchronized (sSafLock) {
                            sPickedTree = "!cancelled";
                        }
                        return;
                    }
                    Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
                    activity.startActivityForResult(intent, MP6_REQUEST_FOLDER);
                } catch (Exception e) {
                    synchronized (sSafLock) {
                        sPickedTree = "!cancelled";
                    }
                }
            }
        });
    }

    /** Native: one-shot poll of the picker result ("" = still pending). */
    public static String mp6PollFolderPick() {
        synchronized (sSafLock) {
            if (sPickedTree == null) {
                return "";
            }
            String result = sPickedTree;
            sPickedTree = null;
            return result;
        }
    }

    @Override
    public void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode == MP6_REQUEST_FOLDER) {
            synchronized (sSafLock) {
                if (resultCode == RESULT_OK && data != null && data.getData() != null) {
                    sPickedTree = data.getData().toString();
                } else {
                    sPickedTree = "!cancelled";
                }
            }
            return;
        }
        super.onActivityResult(requestCode, resultCode, data); // SDL's own file dialog
    }

    /** Native: start the tree import worker. */
    public static boolean mp6TreeImportStart(final String treeUri, final String destRoot) {
        Mp6Activity activity = (Mp6Activity) mSingleton;
        if (activity == null) return false;
        return Mp6TreeImport.start(activity.getApplicationContext().getContentResolver(), treeUri, destRoot);
    }

    /** Native progress snapshot [state, bytesDone, bytesTotal, filesDone, filesTotal]. */
    public static long[] mp6TreeImportPoll() {
        return Mp6TreeImport.progress();
    }

    public static String mp6TreeImportCurrent() {
        return Mp6TreeImport.currentFile();
    }

    public static String mp6TreeImportError() {
        return Mp6TreeImport.error();
    }

    public static void mp6TreeImportCancel() {
        Mp6TreeImport.cancel();
    }

    /** Native: keep read access to a picked disc image or folder across launches. */
    public static boolean mp6PersistUri(String uri) {
        final Mp6Activity activity = (Mp6Activity) mSingleton;
        if (activity == null || uri == null) return false;
        try {
            activity.getContentResolver().takePersistableUriPermission(
                    Uri.parse(uri), Intent.FLAG_GRANT_READ_URI_PERMISSION);
            return true;
        } catch (RuntimeException e) {
            return false;
        }
    }
}
