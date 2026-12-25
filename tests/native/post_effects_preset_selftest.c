/* Bloom and camera-effects fields of the enhancements presets. */
#include <stdio.h>
#include "mp6_enhancements.h"

static int fail(const char *what)
{
    printf("FAIL: %s\n", what);
    return 1;
}

int main(void)
{
    Mp6EnhValues v;
    mp6_enh_preset_values(MP6_ENH_PRESET_MODERN, &v);
    if (v.bloom != 1 || v.cameraEffects != MP6_ENH_CAMERA_OFF) return fail("Modern: Subtle bloom, no camera effects");
    if (mp6_enh_preset_derive(&v) != MP6_ENH_PRESET_MODERN) return fail("Modern derives to Modern");
    v.bloom = 0;
    if (mp6_enh_preset_derive(&v) != MP6_ENH_PRESET_CUSTOM) return fail("Modern without bloom is Custom");
    mp6_enh_preset_values(MP6_ENH_PRESET_VANILLA, &v);
    if (v.bloom != 0) return fail("Vanilla has no bloom");
    v.cameraEffects = MP6_ENH_CAMERA_BOTH;
    if (mp6_enh_preset_derive(&v) != MP6_ENH_PRESET_CUSTOM) return fail("camera effects make it Custom");
    v.bloom = 7;
    v.cameraEffects = 9;
    mp6_enh_values_sanitize(&v);
    if (v.bloom != 0 || v.cameraEffects != 0) return fail("off-ladder values degrade to retail");
    mp6_enh_preset_values(MP6_ENH_PRESET_MODERN_PLUS, &v);
    if (v.shadowQuality != 16 || v.bloom != 1 || v.cameraEffects != MP6_ENH_CAMERA_DEPTH_OF_FIELD)
        return fail("Modern Plus: 16x shadows, Subtle bloom, depth of field");
    if (mp6_enh_preset_derive(&v) != MP6_ENH_PRESET_MODERN_PLUS) return fail("Modern Plus derives");
    v.aa = MP6_ENH_AA_DLAA;
    if (mp6_enh_preset_derive(&v) != MP6_ENH_PRESET_MODERN_PLUS) return fail("Modern Plus with DLAA");
    v.aa = MP6_ENH_AA_FSR_NATIVE;
    if (mp6_enh_preset_derive(&v) != MP6_ENH_PRESET_MODERN_PLUS) return fail("Modern Plus with FSR Native AA");
    v.aa = MP6_ENH_AA_DLSS_QUALITY;
    if (mp6_enh_preset_derive(&v) != MP6_ENH_PRESET_CUSTOM) return fail("an upscaling mode is Custom");
    if (mp6_enh_preset_from_name("modern-plus") != MP6_ENH_PRESET_MODERN_PLUS) return fail("name");
    /* Automation: nothing published, no levers -> retail. */
    if (mp6_enh_bloom() != 0 || mp6_enh_camera_effects() != 0) return fail("retail store");
    mp6_enh_preset_values(MP6_ENH_PRESET_MODERN, &v);
    v.cameraEffects = MP6_ENH_CAMERA_MOTION_BLUR;
    mp6_enh_set_values(&v);
    if (mp6_enh_bloom() != 1 || mp6_enh_depth_of_field() || !mp6_enh_motion_blur()) return fail("published values");
    printf("ok\n");
    return 0;
}
