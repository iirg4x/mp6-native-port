#ifndef MP6_MODS_H
#define MP6_MODS_H

/* Player mods: Unlock All and Quick Party (src/mods/). */

#ifdef __cplusplus
extern "C" {
#endif

/* Unlock All (Settings > Extras): the game behaves as if every unlock were
 * owned (minigames, Star Bank items, Solo prizes), like GWSaveDebugSet without
 * the star grant. The override is only in game/gamework.c's queries, so the
 * save keeps its real bits and turning it off relocks at once. While on, the
 * unlock setters leave the bits alone, because the Star Bank's exit writes
 * back every item it showed as owned. Bank flag 60 is a player option, not an
 * unlock, and keeps its real value.
 *
 * The launcher publishes game.unlock_all; MP6_UNLOCK_ALL=0|1 overrides it and
 * disables the row. The store is carved out of savestates. */

/* Bank flag 60 is the bank's on/off minigame-mode option, not an unlock. */
#define MP6_UNLOCK_ALL_BANK_OPTION_FLAG 60

/* 1 when the override is active (MP6_UNLOCK_ALL when set, else the
 * published setting). Safe to call every frame. */
int mp6_unlock_all_enabled(void);

/* The launcher's published setting (0/1). */
void mp6_unlock_all_set_enabled(int enabled);

/* 1 when MP6_UNLOCK_ALL is set, so the Settings row cannot change it. */
int mp6_unlock_all_env_override(void);

/* Quick Party (Settings > Mods > Game Speed): Off / 2x .. 10x. Boards and
 * results speed up; minigames, instructions and menus don't. A tick runs at
 * normal speed while the board waits on a person (dice, paths, menus,
 * roulettes, choices, pause) and for a board event's timed challenge, and on a
 * person's event from the challenge to the event's end. Text prints at once
 * and "press A" pauses move on, except questions, help panels and lines
 * stating what's at stake. The turn banner and solo guide pass without a
 * press, and boot goes straight to file select. Nothing reaches the save.
 *
 * Speed comes from two layers: the tick throttle runs extra ticks (shown one
 * per refresh) where the device keeps up, and the shortfall shortens board
 * sleeps, player moves and camera moves in-game.
 *
 * The launcher publishes game.quick_play (1 = off, 2..10); MP6_QUICK_PLAY=0..10
 * overrides it and disables the row. The store is carved out of savestates. */

#define MP6_QUICK_PLAY_OFF 1
#define MP6_QUICK_PLAY_MAX 10

/* The selected speed: 1 (off) .. MP6_QUICK_PLAY_MAX (MP6_QUICK_PLAY when
 * set, else the published setting). */
int mp6_quick_play_speed(void);

/* The launcher's published setting (clamped to 1..MP6_QUICK_PLAY_MAX). */
void mp6_quick_play_set_speed(int speed);

/* 1 when MP6_QUICK_PLAY is set, so the Settings row cannot change it. */
int mp6_quick_play_env_override(void);

/* 1 when the mod is on and the current overlay is a sped-up scene (a board or
 * a results screen). Text-window shortcuts apply only here. */
int mp6_quick_play_scene(void);

/* 1 when the mod is on: boot skips the intro and goes to file select. */
int mp6_quick_play_skip_intro(void);

/* Game code calls this while it polls a person for a decision or timed press:
 * this tick and the next run at normal speed. `what` names the wait for the
 * MP6_QUICK_PLAY_TRACE=1 log. */
void mp6_quick_play_hold(const char *what);

/* board/masu.c brackets each board event hook with these (playerNo = the
 * event's player). */
void mp6_quick_play_event_begin(int playerNo);
void mp6_quick_play_event_end(void);

/* From here to the event's end the board runs at normal speed when the
 * event's player is a person (a shell game's shuffle, a pick's reveal). */
void mp6_quick_play_event_watch(const char *what);

/* Every tick a countdown is on screen (game/gamemes.c): a timed challenge,
 * so normal speed whenever any player is a person, and for the rest of a
 * person's event. */
void mp6_quick_play_countdown(void);

/* Once per tick (VIWaitForRetrace): settles and returns this tick's board time
 * scale (1 = normal speed). Consumes the hold window above. */
int mp6_quick_play_tick_factor(void);

/* A board-script duration in ticks, shortened by the time scale (never below
 * one tick; 0 and negative values, which mean "now" and "forever", pass). */
int mp6_quick_play_scale_ticks(int ticks);

/* The same, for process sleeps (src/os/process_native.c). */
int mp6_quick_play_scale_sleep(int ticks);

/* MP6_QUICK_PLAY_PARTS mask (default 5): 1 process sleeps, 4 player and
 * camera moves. Animation is never scaled: board scripts poll its frames. */
int mp6_quick_play_parts(void);

/* The tick multiple the device actually reaches; the in-game scale makes up
 * the rest. */
void mp6_quick_play_set_achieved(double multiple);

/* The in-game speed-up applied to board sleeps and moves: chosen speed /
 * achieved tick multiple, between 1 and the chosen speed (1 when held). */
double mp6_quick_play_game_scale(void);

/* 1 on sped-up boards. Results screens time animations by their pages, so
 * their text keeps the game's pace. */
int mp6_quick_play_instant_text(void);

/* 1 when board message messNum states a penalty or prize: it prints at once
 * but waits for a person's A press, even on a computer's turn. */
int mp6_quick_play_must_read(unsigned int messNum);

/* 1 when help panel messNum tells players what to do in an event (not general
 * controls); game/window.c calls action_prompt() each tick one is shown. */
int mp6_quick_play_action_help(unsigned int messNum);
void mp6_quick_play_action_prompt(void);

/* 1 when a sped-up board shouldn't wait for a jingle to finish (the star
 * fanfare). */
int mp6_quick_play_skip_jingle_wait(void);

/* 1 when any player is a person. */
int mp6_quick_play_human_present(void);

/* Ticks a printed "press A to continue" page stays up before the mod moves
 * on: 1 on boards, as long as a prompt player elsewhere. */
int mp6_quick_play_keywait_ticks(void);

#ifdef __cplusplus
}
#endif

#endif
