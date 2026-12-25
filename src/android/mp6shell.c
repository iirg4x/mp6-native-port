/* libmain.so, the bootstrap the APK's SDL activity loads. SDL3 is linked
 * statically into libmp6game.so, so the game image must be loaded low before
 * any SDL JNI binding exists. From JNI_OnLoad:
 *   0. in a tools build only, send stdout/stderr to logcat;
 *   1. reserve the low image region (bases as in mp6launcher.c);
 *   2. android_dlopen_ext(libmp6game.so, ANDROID_DLEXT_RESERVED_ADDRESS), with
 *      no fallback: an image above 4 GB must not run;
 *   3. call the game image's JNI_OnLoad (SDL3's), which registers SDL's
 *      natives against the low-loaded image.
 * Mp6Activity names libmp6game.so as the main object; SDL's second dlopen is
 * deduped by bionic, and mp6_android_main (main_native.c) is the entry. Path
 * and env policy live there; this file only loads. */
#include <android/dlext.h>
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "mp6_build.h"
#include "mp6_path.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

/* In an app process ART's heap already occupies parts of the low 4 GB, so a
 * 256 MB reservation fails. Reserve 64 MB (the image maps ~25 MB) and walk
 * more bases inside ART's gaps, avoiding src/os/arena.c's candidates. ART's
 * placement varies, so this is a probe loop, not a fixed address. */
#define MP6_SO_RESERVE (64ull * 1024 * 1024)

static const uint64_t kSoBases[] = {
    0x10000000ull, /* the symbolic Windows --image-base; free in exec'd
                    * processes, usually EEXIST in-app (dalvik space) */
    0x14000000ull, 0x18000000ull, 0x1C000000ull, /* 0x12000000-0x22000000 gap */
    0x34000000ull, 0x38000000ull, 0x3C000000ull, /* 0x32000000-0x42000000 gap */
    0x4C000000ull, 0x54000000ull, 0x64000000ull, 0x6C000000ull, /* 0x4a-0x705 gap */
    0xC0000000ull, 0xD0000000ull, 0xE0000000ull, /* high free window, above every
                                                  * arena candidate, still <4GB */
};
#define N_SO_BASES (sizeof(kSoBases) / sizeof(kSoBases[0]))

#define LOG_TAG "mp6"
#define SHELL_ERROR(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define SHELL_LOG(...) ((void)0)

/* =======================================================================
 * Low image reservation -- VERBATIM from src/android/mp6launcher.c
 * (see that file's own comments).
 * ======================================================================= */
static void *try_reserve_exact(uint64_t base, uint64_t size, const char **how)
{
    void *want = (void *)(uintptr_t)base;
    void *got = mmap(want, (size_t)size, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == want) { *how = "MAP_FIXED_NOREPLACE"; return got; }
    if (got == MAP_FAILED) {
        if (errno == EEXIST) { *how = "occupied (EEXIST)"; return MAP_FAILED; }
    } else {
        munmap(got, (size_t)size);
        *how = "hint diverted (old kernel, base unavailable)";
        return MAP_FAILED;
    }
    got = mmap(want, (size_t)size, PROT_NONE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (got == want) { *how = "plain hint (kernel lacks FIXED_NOREPLACE)"; return got; }
    if (got != MAP_FAILED) {
        munmap(got, (size_t)size);
        *how = "hint diverted (base unavailable)";
    } else {
        *how = "mmap failed";
    }
    return MAP_FAILED;
}

/* =======================================================================
 * JNI_OnLoad -- System.loadLibrary("main") invokes this on the app's
 * class-loader context; everything happens here (see file header).
 * ======================================================================= */
typedef jint (*Mp6JniOnLoadFn)(JavaVM *, void *);

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
    char libPath[1200];
    void *soRegion = MAP_FAILED;
    uint64_t soBase = 0;
    void *handle = NULL;
    Mp6JniOnLoadFn gameOnLoad = NULL;


    /* ---- libmp6game.so sits next to this .so (the APK's nativeLibraryDir) */
    {
        Dl_info info;
        char shellPath[1200];
        char *slash;
        if (dladdr((void *)&JNI_OnLoad, &info) && info.dli_fname) {
            if (mp6_path_copy_checked(shellPath, sizeof(shellPath), info.dli_fname) != 0) {
                SHELL_ERROR("[SHELL] FATAL: nativeLibraryDir path is too long");
                return JNI_ERR;
            }
            slash = strrchr(shellPath, '/');
            if (slash) *slash = 0;
            if (slash == NULL ||
                mp6_path_join_checked(libPath, sizeof(libPath), shellPath,
                                      "libmp6game.so") != 0) {
                SHELL_ERROR("[SHELL] FATAL: libmp6game.so path is too long or invalid");
                return JNI_ERR;
            }
        } else {
            /* Loader-namespace fallback: a bare soname resolves in the
             * app's own nativeLibraryDir. */
            mp6_path_copy_checked(libPath, sizeof(libPath), "libmp6game.so");
        }
    }
    SHELL_LOG("[SHELL]   lib=%s", libPath);

    /* ---- (1) reserve the low image region (mp6launcher.c verbatim) ----- */
    {
        size_t b;
        for (b = 0; b < N_SO_BASES; b++) {
            const char *how = "?";
            soRegion = try_reserve_exact(kSoBases[b], MP6_SO_RESERVE, &how);
            SHELL_LOG("[SHELL]   image region base 0x%09llx: %s (%s)",
                      (unsigned long long)kSoBases[b],
                      soRegion != MAP_FAILED ? "RESERVED" : "unavailable", how);
            if (soRegion != MAP_FAILED) { soBase = kSoBases[b]; break; }
        }
    }
    if (soRegion == MAP_FAILED) {
        SHELL_ERROR("[SHELL] FATAL: no low image region reservable (all %d candidate bases) -- "
                  "the whole-image-below-4GB loader shape is unavailable in this process",
                  (int)N_SO_BASES);
        return JNI_ERR;
    }

    /* ---- (2) load the game image INTO the reservation ------------------ */
    {
        android_dlextinfo info;
        memset(&info, 0, sizeof(info));
        info.flags = ANDROID_DLEXT_RESERVED_ADDRESS; /* strict -- see file header */
        info.reserved_addr = soRegion;
        info.reserved_size = (size_t)MP6_SO_RESERVE;
        handle = android_dlopen_ext(libPath, RTLD_NOW, &info);
    }
    if (!handle) {
        SHELL_ERROR("[SHELL] FATAL: android_dlopen_ext(RESERVED_ADDRESS @0x%09llx, %lluMB) failed: %s",
                  (unsigned long long)soBase, (unsigned long long)(MP6_SO_RESERVE >> 20), dlerror());
        return JNI_ERR;
    }
    SHELL_LOG("[SHELL]   android_dlopen_ext(RESERVED_ADDRESS @0x%09llx): OK",
              (unsigned long long)soBase);

    /* ---- (3) chain the game image's JNI_OnLoad (SDL3's RegisterNatives) - */
    gameOnLoad = (Mp6JniOnLoadFn)dlsym(handle, "JNI_OnLoad");
    if (!gameOnLoad) {
        SHELL_ERROR("[SHELL] FATAL: dlsym(JNI_OnLoad in libmp6game.so): %s", dlerror());
        return JNI_ERR;
    }
    {
        uint64_t addr = (uint64_t)(uintptr_t)gameOnLoad;
        int inRegion = addr >= soBase && addr < soBase + MP6_SO_RESERVE;
        SHELL_LOG("[SHELL]   game JNI_OnLoad = 0x%09llx (below4G=%s, inside reservation=%s)",
                  (unsigned long long)addr,
                  addr < 0x100000000ull ? "yes" : "NO", inRegion ? "yes" : "NO");
        if (!inRegion) {
            /* Should be impossible under the strict flag -- refuse rather
             * than run with a high image (see mp6launcher.c's header). */
            SHELL_ERROR("[SHELL] FATAL: game image landed outside the low reservation");
            return JNI_ERR;
        }
    }
    SHELL_LOG("[SHELL] chaining libmp6game.so JNI_OnLoad (SDL3 RegisterNatives)");
    {
        jint rc = gameOnLoad(vm, reserved);
        int surfaceHookRegistered = 0;

        if (rc == JNI_ERR) {
            SHELL_ERROR("[SHELL] FATAL: libmp6game.so JNI_OnLoad failed");
            return JNI_ERR;
        }

        /* Aurora's surface-ready hook (lib/window.cpp) gates every frame, and
                 * SDLSurface.java calls it, but ART only looks up natives in
                 * System.loadLibrary'd libraries. Register it explicitly, as SDL does
                 * for its own; otherwise surfaceCreated() throws UnsatisfiedLinkError. */
        JNIEnv *env = NULL;
        if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_4) == JNI_OK && env) {
            void *fn = dlsym(handle, "Java_org_libsdl_app_SDLSurface_auroraNativeSetSurfaceReady");
            jclass cls = (*env)->FindClass(env, "org/libsdl/app/SDLSurface");
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            if (fn && cls) {
                JNINativeMethod m;
                m.name = "auroraNativeSetSurfaceReady";
                m.signature = "(Z)V";
                m.fnPtr = fn;
                if ((*env)->RegisterNatives(env, cls, &m, 1) == 0) {
                    SHELL_LOG("[SHELL] registered SDLSurface.auroraNativeSetSurfaceReady -> low game image");
                    surfaceHookRegistered = 1;
                } else {
                    SHELL_ERROR("[SHELL] FATAL: RegisterNatives(auroraNativeSetSurfaceReady) failed");
                    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                }
            } else {
                SHELL_ERROR("[SHELL] FATAL: aurora surface-ready hook unavailable (fn=%p cls=%p)",
                          fn, (void *)cls);
            }
            if (cls) (*env)->DeleteLocalRef(env, cls);
        }
        /* This hook gates every Android frame. Continuing after registration
         * failure guarantees an UnsatisfiedLinkError on surfaceCreated, so
         * fail library load here with the real cause still in the log. */
        if (!surfaceHookRegistered) {
            return JNI_ERR;
        }
        return rc;
    }
}
