#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "mp6_enhancements.h"

static const char *preset, *ao, *shadow, *wide, *rtShadows, *rtAo, *rtGi, *rtPbr;
static int queries;
char *mp6_test_getenv(const char *name)
{
    ++queries;
    if (!strcmp(name,"MP6_ENH_PRESET")) return (char *)preset;
    if (!strcmp(name,"MP6_ENH_AMBIENT_OCCLUSION")) return (char *)ao;
    if (!strcmp(name,"MP6_ENH_SHADOW_QUALITY")) return (char *)shadow;
    if (!strcmp(name,"MP6_ENH_WIDESCREEN")) return (char *)wide;
    if (!strcmp(name,"MP6_RT_SHADOWS")) return (char *)rtShadows;
    if (!strcmp(name,"MP6_RT_GI")) return (char *)rtGi;
    if (!strcmp(name,"MP6_RT_PBR")) return (char *)rtPbr;
    if (!strcmp(name,"MP6_RT_AO")) return (char *)rtAo;
    return NULL;
}

static void check(const Mp6EnhValues *v)
{
    assert(mp6_enh_widescreen()==v->widescreen);
    assert(mp6_enh_unlocked_fps()==v->unlockedFps);
    assert(mp6_enh_shadow_quality()==v->shadowQuality);
    assert(mp6_enh_aa_mode()==v->aa);
    assert(mp6_enh_sfx_voices()==v->sfxVoices);
    assert(mp6_enh_heap_scale()==v->heapScale);
    assert(mp6_enh_ambient_occlusion()==v->ambientOcclusion);
}

static void check_ray_tracing(void)
{
    Mp6EnhValues settings;
    mp6_enh_get_values(&settings);
    settings.ambientOcclusion = 2;
    mp6_enh_set_values(&settings);
    assert(mp6_rt_shadows_enabled() == 0 && mp6_rt_ao_enabled() == 0);
    assert(mp6_enh_ambient_occlusion() == 2);
    assert(!mp6_rt_gi_enabled());
    mp6_rt_gi_set_enabled(1);
    assert(!mp6_rt_gi_enabled()); /* Lighting is still Off. */
    mp6_rt_shadows_set_enabled(1);
#ifdef _WIN32
    assert(mp6_rt_shadows_enabled() == 1 && mp6_rt_ao_enabled() == 0);
    assert(mp6_rt_gi_enabled() && mp6_rt_gi_launch_override() == -1);
    assert(!mp6_rt_pbr_enabled() && mp6_rt_pbr_launch_override() == -1);
    mp6_rt_pbr_set_enabled(1);
    assert(mp6_rt_pbr_enabled());
    rtPbr = "0";
    mp6_enh_cache_environment();
    assert(!mp6_rt_pbr_enabled() && mp6_rt_pbr_launch_override() == 0);
    rtPbr = "1";
    rtGi = "0";
    mp6_enh_cache_environment();
    assert(!mp6_rt_gi_enabled() && mp6_rt_gi_launch_override() == 0);
    assert(!mp6_rt_pbr_enabled());
    rtGi = "1";
    mp6_rt_gi_set_enabled(0);
    mp6_enh_cache_environment();
    assert(mp6_rt_gi_enabled() && mp6_rt_gi_launch_override() == 1);
    assert(mp6_rt_pbr_enabled() && mp6_rt_pbr_launch_override() == 1);
    mp6_rt_ao_set_enabled(1);
    assert(mp6_rt_shadows_enabled() == 1 && mp6_rt_ao_enabled() == 1);
    assert(mp6_enh_ambient_occlusion() == 2);
    rtShadows = "0";
    mp6_enh_cache_environment();
    queries = 0;
    assert(mp6_rt_shadows_launch_override() == 0 && mp6_rt_ao_launch_override() == -1);
    assert(mp6_rt_shadows_enabled() == 0 && mp6_rt_ao_enabled() == 1);
    assert(!mp6_rt_gi_enabled());
    assert(queries == 0);
    rtShadows = NULL;
    rtAo = "0";
    mp6_enh_cache_environment();
    assert(mp6_rt_shadows_launch_override() == -1 && mp6_rt_ao_launch_override() == 0);
    assert(mp6_rt_shadows_enabled() == 1 && mp6_rt_ao_enabled() == 0);
    assert(mp6_enh_ambient_occlusion() == 2);
    mp6_rt_shadows_set_enabled(0);
    mp6_rt_ao_set_enabled(0);
    rtShadows = "1";
    rtAo = "1";
    mp6_enh_cache_environment();
    assert(mp6_rt_shadows_launch_override() == 1 && mp6_rt_ao_launch_override() == 1);
    assert(mp6_rt_shadows_enabled() == 1 && mp6_rt_ao_enabled() == 1);
    rtGi = "invalid";
    rtShadows = "invalid";
    rtAo = "";
    mp6_enh_cache_environment();
    assert(mp6_rt_shadows_launch_override() == -1 && mp6_rt_ao_launch_override() == -1);
    assert(mp6_rt_shadows_enabled() == 0 && mp6_rt_ao_enabled() == 0);
    assert(!mp6_rt_gi_enabled() && mp6_rt_gi_launch_override() == -1);
#else
    assert(!mp6_rt_gi_enabled() && mp6_rt_gi_launch_override() == -1);
    mp6_rt_ao_set_enabled(1);
    rtShadows = "1";
    rtAo = "1";
    mp6_enh_cache_environment();
    assert(mp6_rt_shadows_launch_override() == -1 && mp6_rt_ao_launch_override() == -1);
    assert(mp6_rt_shadows_enabled() == 0 && mp6_rt_ao_enabled() == 0);
#endif
}

int main(void)
{
    Mp6EnhValues v={0,0,1,0,32,1,0}, published;
    check(&v); /* Bootstrap remains usable before any host initialization. */
    mp6_enh_preset_values(MP6_ENH_PRESET_VANILLA,&published);
    assert(published.sfxVoices==32);
    published.sfxVoices=17;
    mp6_enh_values_sanitize(&published);
    assert(published.sfxVoices==32);
    published.sfxVoices=16;
    mp6_enh_values_sanitize(&published);
    assert(published.sfxVoices==16);
    ao="2"; assert(mp6_enh_ambient_occlusion()==2);
    ao=""; assert(mp6_enh_ambient_occlusion()==0);
    mp6_enh_cache_environment();
    queries=0;
    for (int i=0;i<10000;i++) check(&v);
    assert(queries==0); /* No environment scanning/parsing in drawing paths. */
    v=(Mp6EnhValues){1,1,8,2,32,4,2};
    mp6_enh_set_values(&v);
    queries=0; check(&v); assert(queries==0); /* Live preference changes. */
    ao="1"; shadow="7"; preset="vanilla-plus"; wide="0";
    mp6_enh_cache_environment();
    Mp6EnhValues resolved={0,1,1,2,32,4,1};
    check(&resolved); /* Per-switch override > preset > published value. */
    mp6_enh_get_values(&published);
    assert(!memcmp(&published,&v,sizeof(v))); /* UI still sees user's config. */
    v=(Mp6EnhValues){0,0,16,1,16,1,0};
    mp6_enh_set_values(&v); check(&resolved); /* Overrides survive live edits. */
    ao="bad"; shadow=""; preset="unknown"; wide=NULL;
    mp6_enh_cache_environment(); check(&v);
    mp6_enh_set_values(NULL); queries=0; check(&v); assert(queries==0);
    check_ray_tracing();
    puts("enhancement cache: live settings, overrides, bootstrap, and zero hot-path getenv calls PASS");
    return 0;
}
