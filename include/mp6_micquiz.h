/* Shared microphone-quiz API, matching quiz_common.h's definitions.
 * Each consuming REL namespaces these symbols independently. */
#ifndef MP6_MICQUIZ_H
#define MP6_MICQUIZ_H
#include <stdint.h>
#include "dolphin/types.h"
#include "game/process.h"
#include "game/window.h"
#include "game/mic.h"
#include "mp6_widescreen.h"
int HuMCSelModeGet(void);
void MicQuizAcceptExchange(s32 primaryMessageIndex, s32 secondaryMessageIndex);
void MicQuizAnswerFeedback(s32 success, s32 choice);
void MicQuizAnswerMesPresent(s32 messageType, s32 alternate);
void MicQuizAnswerPresent(u32 message);
void MicQuizChoiceExchange(s32 primaryMessageIndex, s32 secondaryMessageIndex);
void MicQuizCompactHudCreate(void);
void MicQuizCompactHudDrawNormal(void);
void MicQuizCompactHudDrawPause(void);
void MicQuizCountdownInit(void);
s32 MicQuizCountdownUpdate(void);
s32 MicQuizCurrentPlayerGet(void);
void MicQuizEffectParentSet(void);
void MicQuizEffectParentSetAlt(void);
void MicQuizEventIconBreak(void);
void MicQuizEventIconEffect(s32 accepted, s32 questionType);
void MicQuizEventIconExpand(void);
void MicQuizEventIconShrink(void);
void MicQuizEventSpark(void);
void MicQuizExpectedAnswerSet(s32 expectedAnswer);
void MicQuizFeedbackFlash(void);
void MicQuizFlaggedChoiceExchange(s32 primaryMessageIndex, s32 secondaryMessageIndex);
void MicQuizFollowupPresent(void);
void MicQuizHudCreate(void);
void MicQuizHudDrawNormal(void);
void MicQuizHudDrawPause(void);
void MicQuizIndicatorSet(s32 action);
void MicQuizInstructionSet(u32 messageType);
void MicQuizListenStart(void);
void MicQuizListenWatch(void);
void MicQuizMarkerHide(void);
void MicQuizMarkerShow(void);
void MicQuizMicContextSet(s32 questionType);
void MicQuizMicGlowFlash(void);
void MicQuizMicHudMotionSet(s32 motionState);
void MicQuizMicHudStateSet(s32 displayState);
void MicQuizMicInit(char *path, s32 questionType);
void MicQuizNextPromptPresent(void);
void MicQuizNumberAnswerAltPresent(s32 messageIndex);
void MicQuizNumberAnswerPresent(s32 messageIndex);
void MicQuizPauseAllowSet(s32 pauseAllowed);
void MicQuizPauseClose(void);
void MicQuizPauseDispCreate(void);
void MicQuizPauseDispOff(void);
void MicQuizPauseDispOn(void);
void MicQuizPauseDispUpdate(void);
void MicQuizPauseInit(HUPROCESS *parentProcess);
void MicQuizPauseOpen(void);
void MicQuizPauseWatch(void);
s32 MicQuizPlayerActiveCheck(s32 playerNo);
void MicQuizPlayerCallPresent(s32 messageIndex);
void MicQuizPlayerResponsePresent(s32 playerIndex);
void MicQuizPortraitHide(int playerIndex);
void MicQuizPortraitShow(s32 playerIndex);
void MicQuizPresentationDone(void);
void MicQuizPresenterCreate(void);
s32 MicQuizPresenterLayoutGet(void);
void MicQuizPresenterMotionSet(s32 motionNo, f32 blendFrames, u32 attr);
void MicQuizQuestionIntroPresent(void);
u8 MicQuizQuestionLevelGet(void);
void MicQuizQuestionReadySet(void);
s32 MicQuizRandRange(s32 minimum, s32 maximum);
void MicQuizReactionLeadIn(void);
s32 MicQuizRecognizedAnswerGet(void);
void MicQuizResponseFollowupPresent(void);
s32 MicQuizResponseRead(s32 playerIndex, s32 responseMode);
void MicQuizResponseRun(s32 quizMode);
void MicQuizResponseRunAlt(s32 mode);
s32 MicQuizResponseStateGet(void);
void MicQuizRingsStart(void);
void MicQuizRingsStop(void);
void MicQuizRoundFollowupNextPresent(void);
void MicQuizRoundFollowupPresent(void);
void MicQuizScoreDigitsCreate(void);
void MicQuizSelectionItemsSet(s32 select, s32 padNo);
void MicQuizSparkExpand(void);
void MicQuizSparkFadeSmall(void);
void MicQuizSparkFadeWide(void);
void MicQuizSparksExpand(void);
void MicQuizSparksFade(void);
void MicQuizSparksSmall(void);
void MicQuizTempMesStart(void);
f32 MicQuizTimeLeftGet(void);
void MicQuizTimeoutFollowupPresent(void);
void MicQuizTimeoutWatch(void);
void MicQuizTimeoutWatchAlt(void);
void MicQuizWaitTwoSeconds(void);
void MicQuizWinInsertMesSet(s32 windowNo, u32 messageId, s16 insertNo);
void MicQuizWinMesSet(u32 messageId, s16 messageSpeed, u8 windowIndex);
void MicQuizWinMesWait(void);
void MicQuizWinOpen(s32 windowNo);
void MicQuizWinSoundCallback(HUWINID windowId, u32 answerId, s16 soundIndex);

/* Widescreen: the curtained quiz stage is as wide as the 4:3 frame. Carry it on sideways as the
 * view widens: the stage front continues its planks, and the valance and each curtain repeat
 * their outermost swag and pleat tile (nothing shows at 4:3). scale: the stage's size against
 * Picture Quiz's 2000-unit one; curtainWidth: one curtain's width. */
static inline void mp6_micquiz_stage_widen(int16_t frontModel, const char *frontName,
                                           int16_t valanceModel, const int16_t *curtainModels,
                                           float scale, float curtainWidth)
{
    const float pleatMin[3] = {-curtainWidth, -1.0e6f, -1.0e6f};
    const float pleatMax[3] = {250.0f * scale - curtainWidth, 1.0e6f, 1.0e6f};
    const float swagMin[3] = {375.0f * scale, -1.0e6f, -1.0e6f};
    const float swagMax[3] = {750.0f * scale, 1.0e6f, 1.0e6f};
    const float swagLeftMin[3] = {-swagMax[0], -1.0e6f, -1.0e6f};
    const float swagLeftMax[3] = {-swagMin[0], 1.0e6f, 1.0e6f};

    mp6_widescreen_extend_outer_x(frontModel, frontName, 0, 0, 1200.0f, 0.0f, 0);
    mp6_widescreen_repeat_faces_x(valanceModel, "obj1", swagLeftMin, swagLeftMax, -375.0f * scale, 4);
    mp6_widescreen_repeat_faces_x(valanceModel, "obj1", swagMin, swagMax, 375.0f * scale, 4);
    /* The right curtain is the left one turned around, so both grow toward local -X. */
    mp6_widescreen_repeat_faces_x(curtainModels[0], "makuL", pleatMin, pleatMax, -250.0f * scale, 8);
    mp6_widescreen_repeat_faces_x(curtainModels[1], "makuR", pleatMin, pleatMax, -250.0f * scale, 8);
}
#endif
