#ifndef MP6_BOARD_COMPAT_H
#define MP6_BOARD_COMPAT_H

/* Exact declarations that the original REL/DOL build obtained through the
 * kernel jump table or translation-unit ordering.  Native clang must see the
 * real host ABI before each call; an implicit declaration is not compatible
 * with 64-bit hosts or float return values. */
#ifdef __cplusplus
extern "C" {
#endif

double __fabs(double value);
float __fabsf(float value);

/* The native force-include prelude has already supplied Dolphin scalar types.
 * Spell ID aliases by their exact underlying ABI here so this header does not
 * pull host <math.h> in before board/player.c and board/camera.c establish
 * their original MSL include guards. */
void Hu3DModelShadowMapReset(s16 modelId);
s16 GWPlayerStarGet(s32 playerNo);
void mbObjectSetup(s32 boardNo, void (*init)(void), void (*close)(void));
void mbWipeFadeOut(void);
BOOL mbWipeSpecialCheck(void);
BOOL mbWipeSpecialStatGet(void);
void mbWipeDissolveFadeIn(void);
void mbWipeDissolveFadeOutTime(int durationFrames);
int mbSNpcMasuGet(void);
void mbev_Scroll(int playerNo, BOOL mapF);

void mbCapMasuObjInit(void);
BOOL mbDiceNumStopCheck(int playerNo);
void mbPauseEnableReset(void);
void mbPauseDisableSet(BOOL disableF);
void mbStatusDispForceSetAll(BOOL dispF);
BOOL mbStatusDispGet(int playerNo);
int mbGuideSpeakerNoGet(void);
void mbEffFadeCreate(s16 maxTime, u8 alpha);
void mbEffFadeOutSet(s16 maxTime);
int mbStarDispPlayerCreate(int playerNo, int num);
BOOL mbStarDispCheck(int playerNo);
int mbCoinAddDispExec(int playerNo, int coinNum, BOOL dispF, BOOL fastF);
void mp6_board_coin_set_ui(s16 objId);
void mp6_board_star_set_ui(int objNo, BOOL enabled);
s16 mbMasuFind_AttrIdGet(s16 id, u16 attr);

/* Board functions src/board/capevent.c, capselect.c and config.c call with
 * no declaration in scope (found by abi_warning_audit). Signatures are copied
 * from the definitions:
 *   mbWipeWait              src/board/wipe.c:154
 *   mbCapValidCheck         src/board/capsule.c:2472
 *   mbCapEffUseCreate       src/board/capsule.c:1105
 *   mbCapEffUseModeGet      src/board/capsule.c:1127
 *   mbCapSelectMasuInit     src/board/capsule.c:2299
 *   mbCapListRead           src/board/capsule.c:1754
 *   mbCapThrowColCreate     src/board/capsule.c:880
 *   mbCapThrowHookSet       src/board/capsule.c:1533
 *   mbev_CapBonusCoinCheck  src/board/capevent.c:1793 (used at :1768)
 *   mbev_ShopEnableSet      src/board/shopevent.c:103
 *   mbev_CapTeresaStealSet  src/board/capspecial.c:53
 *   mbBGReadWait            src/board/board.c:702
 * The decomp has no header for them; the private externs some board files
 * carry agree with these. An implicit declaration returns int, which hid a
 * float bug in config.c. The hook typedefs are file-local to their TUs, so
 * the parameters are spelled as function-pointer types. */
void mbWipeWait(void);
BOOL mbCapValidCheck(int capsuleNo);
BOOL mbCapEffUseCreate(int playerNo, int capsuleNo);
int mbCapEffUseModeGet(int playerNo);
void mbCapSelectMasuInit(void);
void mbCapListRead(void);
int mbCapThrowColCreate(int dataNum);
void mbCapThrowHookSet(void (*hook)(BOOL startF));
BOOL mbev_CapBonusCoinCheck(int playerNo);
void mbev_ShopEnableSet(BOOL enableF);
void mbev_CapTeresaStealSet(int mesId, int coinNum,
                            int (*beginHook)(int, int), int (*hook)(int));
void mbBGReadWait(s32 statId);

/* mbSinDeg/mbCosDeg return float. game/board/guide.h declares them but can't
 * be included in config.c (it conflicts with object.h over
 * mbObjMotionShiftIDGet), and the implicit int declaration read the cosine
 * from the integer register. */
float mbSinDeg(float deg);
float mbCosDeg(float deg);

/* More undeclared calls found once the audit covered unpatched TUs:
 *   mbCapSelectMasuFrontNum    src/board/capsule.c:2524 (used at :2520)
 *   mbCapSelectMasuBackNum     src/board/capsule.c:2546 (used at :1976, :2521)
 *   mbWipeSpecialFadeOutCreate src/board/wipe.c:1170
 *   mbSingleStepGet            src/board/single.c:812 (used at :793)
 * mbWipeFadeIn is only declared in a REL header no board file includes. */
void mbWipeFadeIn(void);
int mbCapSelectMasuFrontNum(int masuId);
int mbCapSelectMasuBackNum(int masuId);
void mbWipeSpecialFadeOutCreate(int type, int time);
int mbSingleStepGet(void);

/* last5.c can't include object.h (it disagrees with guide.h over mbObjKill),
 * so mbObjHookReset is spelled with MBMODELID's underlying s16, as in the
 * last5 patch. */
void mbObjHookReset(s16 modelId);

#ifdef __cplusplus
}
#endif

#endif /* MP6_BOARD_COMPAT_H */
