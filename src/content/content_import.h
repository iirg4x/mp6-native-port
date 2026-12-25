/* First-run content import: the C interface between the launcher UI
 * (content_setup.cpp) and the worker (content_import.cpp). Extracts only the
 * files the port needs (local visual data, sys/fst.bin, opening.bnr, MP6_SND.msm,
 * MP6_Str.pdt, files/data, mess, mic; movie/ is optional) from:
 *   - a disc image (.iso/.gcm/.ciso/.gcz/.rvz/.wia), read with nod v2 (the
 *     version Aurora pins; MIT/Apache-2.0) through an SDL_IOStream, so Android
 *     content:// URIs work;
 *   - an extracted GP6E01 folder (Windows only; Android trees are imported by
 *     Mp6Activity.java).
 * Runs on its own thread before boot (never a coroutine stack); the UI polls
 * mp6_import_poll() each frame.
 *
 * Writes go to a sibling `.incoming` tree, validated, then swapped in while the
 * old root is kept as `.previous`; startup recovery repairs an interrupted
 * swap, so a partial tree is never bootable. */
#ifndef MP6_CONTENT_IMPORT_H
#define MP6_CONTENT_IMPORT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MP6_IMPORT_IDLE = 0,
    MP6_IMPORT_RUNNING = 1,
    MP6_IMPORT_DONE = 2,
    MP6_IMPORT_FAILED = 3,
    MP6_IMPORT_CANCELLED = 4,
};

typedef struct Mp6ImportStatus {
    int state;              /* MP6_IMPORT_* */
    uint64_t bytesDone;
    uint64_t bytesTotal;    /* 0 while the file list is still being sized */
    int filesDone;
    int filesTotal;
    char currentFile[260];  /* files-root-relative path being copied */
    char error[512];        /* valid when state == MP6_IMPORT_FAILED */
} Mp6ImportStatus;

/* Starts an import from a disc image (nod-backed). `source` is a plain
 * path on Windows or a content:// URI on Android (both open through
 * SDL_IOFromFile). `destDiscRoot` will directly contain sys/ + files/.
 * Returns 0 on thread start, -1 if an import is already running. */
int mp6_import_start_image(const char *source, const char *destDiscRoot);

/* Starts an import from an extracted GameCube tree at a plain filesystem
 * path. Accepts either the disc root itself (sys/ + files/ children), a
 * directory containing GP6E01/, or a Dolphin-style dump root. Same
 * threading/destination contract as mp6_import_start_image. */
int mp6_import_start_folder(const char *sourceRoot, const char *destDiscRoot);

/* Snapshot of the current import state (thread-safe; UI polls per frame). */
void mp6_import_poll(Mp6ImportStatus *out);

/* Requests cancellation; the worker stops at the next chunk boundary and
 * transitions to MP6_IMPORT_CANCELLED. */
void mp6_import_cancel(void);

/* Cancels if necessary, reaps the worker thread, and resets state to IDLE.
 * Safe during UI/process teardown. */
void mp6_import_reset(void);

/* Repairs an interrupted transactional directory publish for this root.
 * Returns nonzero when a usable destination root exists afterward. */
int mp6_import_recover_disc_root(const char *destDiscRoot);

#ifdef __cplusplus
}
#endif

#endif /* MP6_CONTENT_IMPORT_H */
