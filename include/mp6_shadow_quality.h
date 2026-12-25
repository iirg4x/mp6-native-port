/* Shadow Quality: a larger projected shadow map, same projection and shapes.
 * Receivers sample by projected [0,1] coordinates with clamp, so only the map
 * resolution changes.
 *
 * mp6_shadow_quality_scale(baseSize) is applied where the game creates shadows
 * (Hu3DShadowMultiCreate and Hu3DShadowMultiSizeSet in the hsfman.c patch).
 * Consumers use each shadow buffer's latched size. The windowed
 * build asks the enhancements seam (MP6_ENH_SHADOW_QUALITY, preset, config
 * enhancements.shadow_quality 1/2/4/8/16, retail) and clamps to what HEAP_MODEL
 * can hold; headless has no shadow renderer and always returns 1.
 * MP6_SHADOW_QUALITY=1|2|4|8|16 wins over the seam. Returns the effective scale
 * (>= 1); 1 leaves the decomp's size untouched. */
#ifndef MP6_SHADOW_QUALITY_H
#define MP6_SHADOW_QUALITY_H

#ifdef __cplusplus
extern "C" {
#endif

int mp6_shadow_quality_scale(int baseSize);

/* The shadow map's copy-destination size. 1x is unchanged. A destination
 * larger than the authored EFB source uses a dedicated offscreen pass.
 * Maps up to 240 pixels have an authored 2x source. Headless stays at 1x. */
int mp6_shadow_effective_size(int size);

/* Nonzero when a shadow buffer already holds the map this native size asks
 * for, so a same-size reset can keep it (no free, no heap walk). */
int mp6_shadow_keep_buffer(const void *buf, int size);

/* A per-camera shadow cannot be sampled through an empty camera scissor.
 * The single shared shadow-map path is deliberately not subject to this. */
static inline int mp6_shadow_camera_contributes(float fov, int width, int height)
{
    return fov != -1.0f && width > 0 && height > 0;
}

/* Begin a sidePx square target and set the blur radius from the ratio of
 * output texels to authored map texels. End restores the EFB pass. */
void mp6_shadow_offscreen_begin(int sidePx, int mapScale);
void mp6_shadow_offscreen_end(void);

/* Resolve the Soft edge preference for ray-traced and offscreen raster shadows. MP6_SHADOW_SOFT=<0|1> wins over video.shadow_soft.
 * The default is Soft. Headless returns 0. */
int mp6_shadow_soft_edges(void);

/* The stock shadow map is rendered (casters drawn, map copied and bound). With RT Lighting active
 * it is drawn only on receivers the lighting cannot reach (mp6_shadow_draw_raster). */
int mp6_shadow_native_active(void);
/* MP6_RT_STOCK_MAP=0 (A/B): no stock map under RT Lighting; late receivers then reject the frame. */
int mp6_rt_stock_map(void);
void mp6_shadow_clear_efb(void);
struct HsfConstData_s;
int mp6_shadow_receives_raster(const struct HsfConstData_s *surface);
/* Original projected-shadow draw site. Unlike the query, records RT suppression. */
int mp6_shadow_draw_raster(const struct HsfConstData_s *surface);

/* Offscreen scissor in physical pixels via the render scissor: GXSetScissor
 * packs 11-bit fields (max 2047 with the +342 offset), so the 8x box truncated
 * to a corner and the 16x box wrapped to nothing. In-EFB passes use GXSetScissor. */
void mp6_shadow_offscreen_scissor(int x, int y, int w, int h);

/* Per-shadow size latch: create sites record the size each buffer was
 * allocated for, and the render and bind sites read it back, so sizes always
 * match the allocation while settings change between frames. The table is game
 * state (restored with HEAP_MODEL) and also fingerprints capacity, so a reused
 * pointer falls back to the current allocation. Call
 * mp6_shadow_release_buffer() right before freeing a shadow buffer (Aurora
 * builds also retire its copy textures and offscreen targets). */
void mp6_shadow_latch_size(const void *buf, int effSize);
int mp6_shadow_latched_size(const void *buf, int nativeSize);
void mp6_shadow_release_buffer(const void *buf);

/* The shadow pass's size read, which also records that the pass copies into
 * buf. The bind site then asks for the map to sample: buf at its latched size,
 * except an unused raster map or a scaled map no pass has copied into yet,
 * which samples an empty 8x8 map. */
int mp6_shadow_exec_size(const void *buf, int nativeSize);
struct _GXTexObj;
void mp6_shadow_sample_texture(struct _GXTexObj *texture, const void *buf, int nativeSize);

#ifdef __cplusplus
}
#endif

#endif /* MP6_SHADOW_QUALITY_H */
