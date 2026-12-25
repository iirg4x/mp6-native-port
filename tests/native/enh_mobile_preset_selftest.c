/* The phone preset table (built with -DMP6_ENH_MOBILE_PRESETS=1). */
#include <stdio.h>

#include "mp6_enhancements.h"

#if !MP6_ENH_MOBILE_PRESETS
#error build with -DMP6_ENH_MOBILE_PRESETS=1
#endif

static int fail(const char *what)
{
    printf("FAIL: %s\n", what);
    return 1;
}

int main(void)
{
    Mp6EnhValues v;
    Mp6EnhPresetExtras x;
    int p;
    for (p = MP6_ENH_PRESET_VANILLA; p <= MP6_ENH_PRESET_MODERN_PLUS; ++p) {
        mp6_enh_preset_values(p, &v);
        if (mp6_enh_preset_derive(&v) != p) return fail("every tier derives to itself");
        mp6_enh_preset_extras(p, &x);
        if (x.bestNativeAa) return fail("phones have no temporal AA to pick");
        if (v.cameraEffects != MP6_ENH_CAMERA_OFF) return fail("no camera effects on phones");
        if (v.ambientOcclusion != 0) return fail("AO stays opt-in");
        if (v.aa != MP6_ENH_AA_OFF && v.aa != MP6_ENH_AA_FXAA) return fail("FXAA or off");
    }
    mp6_enh_preset_values(MP6_ENH_PRESET_VANILLA, &v);
    if (v.widescreen || v.unlockedFps || v.shadowQuality != 1 || v.aa || v.bloom) return fail("Original is retail");
    mp6_enh_preset_values(MP6_ENH_PRESET_MODERN, &v);
    if (!v.widescreen || !v.unlockedFps || v.bloom != 0) return fail("Modern: wide, smooth, no bloom");
    mp6_enh_defaults(&v);
    if (mp6_enh_preset_derive(&v) != MP6_ENH_PRESET_MODERN) return fail("default is Modern");
    mp6_enh_preset_extras(MP6_ENH_PRESET_MODERN_PLUS, &x);
    if (!x.perPixelLighting || x.anisotropy != 4 || x.textureUpscale != 2) return fail("Modern Plus extras");
    mp6_enh_preset_extras(MP6_ENH_PRESET_CUSTOM, &x);
    if (x.perPixelLighting || x.anisotropy != 1) return fail("Custom extras = default tier");
    /* A config from the PC Modern tier (bloom on) is Custom on a phone. */
    mp6_enh_preset_values(MP6_ENH_PRESET_MODERN, &v);
    v.bloom = 1;
    if (mp6_enh_preset_derive(&v) != MP6_ENH_PRESET_CUSTOM) return fail("Modern with bloom is Custom");
    printf("ok\n");
    return 0;
}
