/* FRAMESCOPE: per-draw GX state capture. Records the GX configuration calls
 * the game makes, tagged with the draw index, and dumps one frame as text.
 * dolphin_compat.h renames the intercepted calls to mp6_fs_* in decomp TUs;
 * each wrapper logs to a ring and forwards to Aurora. Draw indices count like
 * MP6_SKIP_DRAWS.
 *
 *   MP6_FRAMESCOPE=N         capture frame N into build/framescope.txt
 *                            (0/unset: off, one integer check per call)
 *   MP6_FRAMESCOPE_OUT=path  output path */
#include <dolphin/gx.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mp6_parse.h"
#include "mp6_path.h"
#include "mp6_utf8_file.h"
#include "mp6_ambient_occlusion.h"
#include "mp6_console.h" /* the MP6_FRAMESCOPE runtime lever + two free counters */
#include "mp6_raytracing.h"

/* SAVESTATE CARVE-OUT: host-owned statics (RmlUi document
 * sources, UI framework state, debug-tool latches) must not be captured or
 * restored. Must sit AFTER this TU's own includes and at preprocessor TOP
 * LEVEL (build.py rejects a conditionally-nested include -- a platform
 * branch would silently uncarve the TU). See mp6_host_section.h. */
#include "mp6_host_section.h"

/* ---- texgen/texmtx probes: day/night sheet-region selection ----
 * Texture anims pick a sheet region only through a 2x4 texture matrix
 * (hsfdraw.c ANIM2D); logging the matrix and texcoord wiring tells a wrong
 * matrix from an unused one. Intercepting GXSetTexCoordGen2 catches the inline
 * GXSetTexCoordGen too. */
void mp6_fs_GXLoadTexMtxImm(const void *mtx, u32 id, GXTexMtxType type)
{
#ifdef _WIN32
    mp6_fi_rt_note_texture_load(mtx, id, type == GX_MTX2x4);
#endif
    GXLoadTexMtxImm(mtx, id, type);
}

void mp6_fs_GXSetTexCoordGen2(GXTexCoordID dst, GXTexGenType fn, GXTexGenSrc src, u32 mtx, GXBool normalize, u32 postMtx)
{
#ifdef _WIN32
    if (dst == GX_TEXCOORD0)
        mp6_fi_rt_note_texture_select(mtx, fn == GX_TG_MTX2x4 && src == GX_TG_TEX0 &&
                                    !normalize && postMtx == GX_PTIDENTITY);
#endif
    GXSetTexCoordGen2(dst, fn, src, mtx, normalize, postMtx);
}


static void fs_copy_tex(void *dest, GXBool clear, int shadeProjection)
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    if (clear && mp6_ao_rt_copy_texture_clear(dest, shadeProjection)) return;
#else
    (void)shadeProjection;
#endif
    mp6_rt_flush(); /* the copy reads the cameras drawn so far */
    GXCopyTex(dest, clear);
}

void mp6_fs_GXCopyTex(void *dest, GXBool clear)
{
    fs_copy_tex(dest, clear, 0);
}

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
/* The HSF adapter sees GXCopyTex renamed to mp6_fs_GXCopyTex. Issue the
 * recorded copy here so it cannot re-enter the clear hook. */
void mp6_fs_record_copy_clear(void *destination)
{
    GXCopyTex(destination, GX_TRUE);
}
#endif

#ifdef _WIN32
void mp6_fs_GXCopyProjectedScene(void *destination)
{
    fs_copy_tex(destination, GX_TRUE, 1);
}
#endif


void mp6_fs_GXSetZMode(GXBool en, GXCompare fn, GXBool upd)
{
    /* Inside a model hook this is an overlay being laid over the scene. */
    if (!en && fn == GX_ALWAYS && !upd) mp6_ao_overlay_draw();
    GXSetZMode(en, fn, upd);
}
