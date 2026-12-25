#pragma once

/* Shared by game, platform, and UI translation units. The build system
 * supplies the player setting. Standalone development tests use tools. */

/* Headless runners use scripted input even without the developer UI. */
#ifdef MP6_HEADLESS_BUILD
#define MP6_INPUT_SCRIPTS 1
#else
#define MP6_INPUT_SCRIPTS 0
#endif
