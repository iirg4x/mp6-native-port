"""No speech service or device is needed to test the game side of a response."""
import unittest

from tests.native_gameplay import function, run_c, source
from tests.test_native_modes import function_body


COMMON = '@include/REL/micquiz/quiz_common.h'


class QuizInputs(unittest.TestCase):
    def test_all_response_modes_voice_and_selection_window(self):
        shared = source(COMMON)
        tables = []
        for name in ('Number', 'NumberAnswerAlt', 'Chara', 'Npc', 'Compare', 'Fruit'):
            suffix = 'Mes' if name.endswith('Alt') else 'AnswerMes'
            start = shared.index(f'u32 micQuiz{name}{suffix}[')
            tables.append(shared[start:shared.index(';', start) + 1])
        code = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
typedef int32_t s32;
typedef uint32_t u32;
typedef uint8_t u8;
typedef int16_t s16;
typedef struct { s32 result, recognizedWord; } MicquizResponse;
typedef int HUPROCESS;
static MicquizResponse data, *response, *micQuizResponse, *lbl_1_bss_1C00;
static struct { MicquizResponse *response; } lbl_1_bss_1C;
static int micQuizCountdownState, micQuizMicContext, micQuizRecognizedAnswer,
    micQuizAnswerPageOffset, micQuizExpectedAnswer, micQuizParentProc;
static int selection, contexts, alternate, correction, message, paused, hud, kills;
static int lbl_1_bss_1C16, lbl_1_bss_114[1], lbl_1_bss_580, lbl_1_bss_540;
#define MESSNUM(group,message) (message)
#define OSReport(...) ((void)0)
#define fn_8000DAC0(...) NULL
#define HuPrcKill(p) ((void)(p))
#define HuMCSelWinItemRandSet(...) ((void)0)
#define HuMCSelWinMaxTimeSet(x) ((void)0)
static int HuMCSelWinCheck(void) { return selection; }
static void HuMCSelWinContextSet(int ctx, int offset, int player) { ++contexts; }
static void HuMCSelWinContextKill(void) { data.recognizedWord = -1; ++kills; }
static void HuMCSelWinChoiceGet(void) {}
static MicquizResponse *HuMCCurResponseGet(void) { return response; }
static int HuMCUnkResponseCheck(void) { return alternate; }
static void MicQuizPauseAllowSet(int flag) { paused = !flag; }
static void MicQuizMicHudStateSet(int state) { hud = state; }
static void HuPrcVSleep(void) {}
static void MicQuizTempMesKill(int p) {}
static void MicQuizTempMesStart(void) {}
static int HuMCNewResponseGet(int m) { message = m; return correction; }
''' + '\n'.join(tables) + '\n' + '\n'.join([
            function_body(shared, 'MicQuizAnswerCount'),
            function_body(shared, 'MicQuizResponseCompare'),
            function_body(shared, 'MicQuizResponseRead'),
            function('REL/micquizishidll/quiz_mix.c', 'fn_1_3232C'),
            function('REL/micquizohdedll/main.c', 'fn_1_760'),
            function('REL/micquizohdedll/quiz_scene.c', 'fn_1_2086C'),
        ]) + r'''
int main(void) {
    int sizes[] = {20, 20, 17, 17, 17, 2, 8};
    int prompts[] = {44, 65, 5, 5, 23, 41, 24};
    assert(MicQuizResponseRead(0,-1) == -2 && MicQuizResponseRead(0,7) == -2);
    assert(contexts == 0);
    for (int m = 0; m <= 6; ++m) {
        response = NULL;
        assert(MicQuizResponseRead(0,m) == -2);
        response = &data;
        micQuizCountdownState = 2;
        assert(MicQuizResponseRead(0,m) == -1);
        micQuizCountdownState = 0;
        for (int status=-5; status<=1; ++status) {
            if (!status) continue;
            data.result = status;
            assert(MicQuizResponseRead(0,m) == (status == -4 ? -3 : -2));
        }
        data.result = 0;
        for (selection=0; selection<2; ++selection) {
            for (int i=1; i<=sizes[m]; ++i) {
                micQuizAnswerPageOffset = selection && m <= 1 && i > 10 ? 10 : 0;
                data.recognizedWord = i - micQuizAnswerPageOffset + selection;
                micQuizExpectedAnswer = i - (m > 1);
                assert(MicQuizResponseRead(0,m) == 1);
                ++micQuizExpectedAnswer;
                assert(MicQuizResponseRead(0,m) == 2);
                assert(micQuizRecognizedAnswer == i - micQuizAnswerPageOffset);
            }
            data.recognizedWord = selection;
            assert(MicQuizResponseRead(0,m) == 0);
            data.recognizedWord = INT32_MIN;
            assert(MicQuizResponseRead(0,m) == -2);
            data.recognizedWord = sizes[m] + selection + 1;
            assert(MicQuizResponseRead(0,m) == -2);
            if (selection && m <= 1) {
                data.recognizedWord = 12;
                assert(MicQuizResponseRead(0,m) == -2);
            }
            micQuizAnswerPageOffset = 0;
            data.recognizedWord = 1;
            alternate = 1;
            correction = -1;
            assert(MicQuizResponseRead(0,m) == -4 && !paused && !hud && message == prompts[m]);
            correction = selection + 2;
            micQuizExpectedAnswer = 2 - (m > 1);
            assert(MicQuizResponseRead(0,m) == 1 && !paused && !hud);
            alternate = 0;
        }
    }
    response = NULL;
    assert(fn_1_3232C() == -2);
    assert(fn_1_2086C(3) == -1 && !hud && kills == 1);
    response = &data;
    for (int status=-5; status<0; ++status) {
        data.result = status;
        assert(fn_1_3232C() == (status == -4 ? -3 : -2));
        assert(fn_1_2086C(3) == -1 && !hud);
    }
    data.result = 0;
    data.recognizedWord = 3;
    assert(fn_1_3232C() == 3);
    lbl_1_bss_540 = 2;
    assert(fn_1_2086C(3) == 1);
    data.recognizedWord = 1;
    assert(fn_1_2086C(3) == 2);
    data.recognizedWord = 0;
    assert(fn_1_2086C(3) == -1);
    assert(kills == 9);
    return 0;
}
'''
        run_c(self, code)

    def test_memory_shuffle_round_choice_and_tied_results(self):
        round_update = function('REL/micquizishidll/main.c', 'fn_1_234')
        selection = round_update[round_update.index('switch (MicQuizQuestionColumnGet()'):]
        selection = selection[:selection.index('lbl_1_bss_104 =')]
        run_c(self, r'''
#include <assert.h>
#include <stddef.h>
typedef int s32;
typedef unsigned int u32;
typedef struct { int targetIndex, sourceSequence; } MicquizModelWork;
typedef struct { MicquizModelWork *data; int work[1]; } OMOBJ;
static struct { int randomEnabled, modeOption[4], playerActive[4], playerRank[4],
                    playerCharacter[4]; } mode, *micQuizModeWork = &mode;
static OMOBJ obj[8], *lbl_1_bss_DFC[8];
static MicquizModelWork model[8];
static int lbl_1_bss_D50, lbl_1_bss_D64, lbl_1_bss_D60, lbl_1_bss_D5C, lbl_1_bss_D88[8];
static int chosen, draws, expected, column, displayed, inserted, opened;
static int micQuizCharaNameMes[4] = {10, 11, 12, 13};
static int fn_1_6478(void) { return 3; }
static void MicQuizWinOpen(int w) { assert(w == 3); ++opened; }
static void MicQuizWinInsertMesSet(int w, int text, int index) {
    assert(w == 3 && text == 10 + index && inserted == index);
    ++inserted;
}
static void MicQuizWinMesSet(int id, int wait, int w) { displayed = id; }
static void MicQuizWinMesWait(void) {}
static int frandmod(int n) {
    assert(n >= 2 && ++draws <= 3);
    return draws <= 2 ? chosen : (chosen + 1) % n;
}
static void MicQuizExpectedAnswerSet(int answer) { expected = answer; }
static int MicQuizQuestionColumnGet(void) { return column; }
#define MESSNUM(g,n) (n)
#define OSReport(...) ((void)0)
static int choose(OMOBJ *object) {
    s32 selectedValue;
''' + selection + r'''
    return object->work[0];
}
''' + function('REL/micquizishidll/memory.c', 'fn_1_1C010') + '\n' + function(
            'REL/micquizdll/quiz.c', 'fn_1_18800') + r'''
int main(void) {
    for (column=0; column<=1; ++column) {
        for (chosen=0; chosen<=1; ++chosen) {
            draws = 0;
            mode.randomEnabled = 0;
            mode.modeOption[0] = !chosen;
            assert(choose(obj) == (chosen ? 2 : 4) && !draws);
            mode.randomEnabled = 1;
            assert(choose(obj) == (chosen ? 4 : 2) && draws == 1);
        }
    }
    for (int n=0; n<=9; ++n) {
        lbl_1_bss_D50 = n;
        expected = lbl_1_bss_D60 = lbl_1_bss_D64 = -1;
        draws = chosen = 0;
        if (n<2 || n>8) {
            fn_1_1C010();
            assert(!draws && expected == -1);
            continue;
        }
        for (int i=0; i<n; ++i) {
            lbl_1_bss_DFC[i] = &obj[i];
            obj[i].data = &model[i];
            model[i].targetIndex = n-i-1;
            lbl_1_bss_D88[i] = 10+i;
        }
        for (chosen=0; chosen<n; ++chosen) {
            draws = 0;
            fn_1_1C010();
            assert(draws == 3 && expected == 10+n-chosen-1 && lbl_1_bss_D60 == n-chosen-1);
            assert(lbl_1_bss_D64 == chosen && lbl_1_bss_D5C == (chosen+1)%n);
        }
        obj[0].data = NULL;
        expected = lbl_1_bss_D60 = lbl_1_bss_D64 = -1;
        chosen = n-1; draws = 0;
        fn_1_1C010();
        assert(draws == 1 && expected == -1 && lbl_1_bss_D60 == -1 && lbl_1_bss_D64 == -1);
    }
    for (int n=0; n<=4; ++n) {
        for (int i=0; i<4; ++i) {
            mode.playerCharacter[i] = i;
            mode.playerRank[i] = i<n ? 3 : 1;
            mode.playerActive[i] = 1;
        }
        inserted = opened = displayed = 0;
        fn_1_18800();
        if (n == 0 || n == 4) assert(!inserted && !opened && !displayed);
        else assert(inserted == n && opened == 1 && displayed == 109+n);
    }
    return 0;
}
''')


if __name__ == '__main__':
    unittest.main()
