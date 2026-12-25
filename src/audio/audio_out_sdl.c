/* Real-time SDL3 playback for the msm mixer (msm_bridge.c). Windowed builds
 * only, compiled with Aurora's flags (SDL3 headers, no decomp includes);
 * headless renders through mp6_msm_render directly for MP6_AUDIO_WAV_DUMP.
 *
 * SDL_OpenAudioDeviceStream opens the device and a pull-callback stream in one
 * call. The stream is MP6_MSM_OUT_RATE Hz stereo S16 (the .pdt's rate); SDL
 * resamples to whatever the device wants. */
#include "mp6_build.h"
#include <SDL3/SDL.h>
#include "msm_mixer.h"
#include "mp6_audio_out.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

/* Savestate carve-out (see mp6_host_section.h). Must come after this TU's
 * includes: as a -include it also captured the decomp headers' tentative
 * definitions and broke the link with duplicates. */
#include "mp6_host_section.h"

static SDL_AudioStream *g_stream;

/* Launcher master gain, applied by SDL_SetAudioStreamGain so the mixer output
 * is untouched. Only the launcher calls the setter (automation never does).
 * Stored so a change made before audio init applies when the stream opens. */
static float g_mp6MasterGain = 1.0f;
static int g_menuMusicOverride;

void mp6_audio_set_menu_override(int active)
{
    active = active != 0;
    if (g_menuMusicOverride == active) return;
    g_menuMusicOverride = active;
    if (g_stream) SDL_SetAudioStreamGain(g_stream, active ? 0.0f : g_mp6MasterGain);
}

void mp6_audio_set_master_gain(float gain)
{
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.0f) gain = 1.0f;
    g_mp6MasterGain = gain;
    if (g_stream != NULL) {
        SDL_SetAudioStreamGain(g_stream, g_menuMusicOverride ? 0.0f : g_mp6MasterGain);
    }
}

/* additional_amount is in bytes of the stream format. */
static void SDLCALL mp6_audio_callback(void *userdata, SDL_AudioStream *stream, int additional_amount, int total_amount)
{
    int16_t scratch[2048];
    uint32_t remaining;

    (void)userdata;
    (void)total_amount;
    if (additional_amount <= 0) return;

    remaining = (uint32_t)additional_amount / (MP6_MSM_OUT_CHANNELS * (int)sizeof(int16_t));
    while (remaining > 0) {
        uint32_t chunk = remaining;
        uint32_t maxChunk = (uint32_t)(sizeof(scratch) / sizeof(scratch[0])) / MP6_MSM_OUT_CHANNELS;
        if (chunk > maxChunk) chunk = maxChunk;
        mp6_msm_render(scratch, chunk);
        if (!SDL_PutAudioStreamData(stream, scratch,
                                    (int)(chunk * MP6_MSM_OUT_CHANNELS * sizeof(int16_t)))) {
            /* The stream rejected this chunk; the next callback may recover. */
            return;
        }
        remaining -= chunk;
    }
}

/* The device buffer is fixed by the first stream to open it, so every opener
 * comes through here. On Android SDL's AAudio defaults to 20 ms callbacks;
 * 10 ms halves the latency. Role "Game" requests AAUDIO_USAGE_GAME.
 * MP6_AUDIO_SAMPLE_FRAMES overrides the size on any platform. */
int mp6_audio_sdl_init(void)
{
    const char *frames = getenv("MP6_AUDIO_SAMPLE_FRAMES");

    if (SDL_WasInit(SDL_INIT_AUDIO)) return 1;
    if (frames != NULL && frames[0] != '\0') {
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, frames);
    }
#ifdef __ANDROID__
    else {
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "480");
    }
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "Game");
#endif
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        printf("[AUDIO] SDL_InitSubSystem(SDL_INIT_AUDIO) failed: %s\n", SDL_GetError());
        return 0;
    }
    return 1;
}

void mp6_audio_out_init(void)
{
    SDL_AudioSpec spec;

    if (!mp6_audio_sdl_init()) {
        printf("[AUDIO] no audio device -- no music will play\n");
        return;
    }

    spec.format = SDL_AUDIO_S16;
    spec.channels = MP6_MSM_OUT_CHANNELS;
    spec.freq = MP6_MSM_OUT_RATE;

    g_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, mp6_audio_callback, NULL);
    if (!g_stream) {
        printf("[AUDIO] SDL_OpenAudioDeviceStream failed: %s -- no music will play\n", SDL_GetError());
        return;
    }
    /* A launcher-configured volume set before this init (see
     * g_mp6MasterGain's comment). Guarded so the default (1.0 -- every
     * automation run, and the launcher default) never issues the call. */
    if (g_mp6MasterGain != 1.0f || g_menuMusicOverride) {
        SDL_SetAudioStreamGain(g_stream, g_menuMusicOverride ? 0.0f : g_mp6MasterGain);
    }
    if (!SDL_ResumeAudioStreamDevice(g_stream)) {
        printf("[AUDIO] SDL_ResumeAudioStreamDevice failed: %s -- no music will play\n",
               SDL_GetError());
        SDL_DestroyAudioStream(g_stream);
        g_stream = NULL;
        return;
    }
}
