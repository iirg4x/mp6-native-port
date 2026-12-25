"""Run the actual winning banner layout and animation with checked sprite groups."""
import unittest

from tests.native_gameplay import function, run_c, source


class ResultLayoutTest(unittest.TestCase):
    def test_winner_slots_and_localized_name_sprites(self):
        path = 'game/mggamemes.c'
        src = source(path)
        storage = src[src.index('static float WinnerMesNameY'):src.index('static float DrawMesY')]
        tables = src[src.index('#define WINNER_NAME_REPEAT'):src.index('static void FixWinnerNameOfs')]
        run_c(self, r'''
#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>
typedef int BOOL, GAMEMESID, s16;
typedef unsigned u32;
typedef struct {
    int time, timeMax, mesMode, grpId[5], stat, charNum;
    float angle, winScale;
    struct { float x, y; } scale;
} GAMEMES;
enum { TRUE=1, FALSE=0, GAMEMES_MESS_WINNER=0, GAMEMES_STAT_TIMEEND=2, GAMEMES_STAT_KILL=4 };
static int WinnerMesCharNum, WinnerMesOffset, WinnerMesLanguageNo, GameMesLanguageNo;
static int omcurovl, lbl_802C0278, GameMesVWait=1, GameMesCloseF;
static float GameMesTPLvl;
#define sind(x) sin((x)*M_PI/180.0)
''' + storage + tables + r'''
static int groups, count[5], priorities[5];
static float coords[5][2];
static int group(GAMEMES *m, int letters) {
    assert(letters > 0 && groups < 5);
    m->grpId[groups]=groups;
    count[groups]=m->charNum=letters;
    priorities[groups]=0;
    return groups++;
}
static int GameMesStrWinCreate(GAMEMES *m,int id) { return group(m,6); }
static int GameMesStrCreate(GAMEMES *m, char *name,int flags) {
    int letters=0;
    for (;*name;++name) letters+=*name!=' ';
    return group(m,letters);
}
static void FixWinnerNameOfs(int id,int no,float scale,int width) {
    assert(id>0 && id<groups && no>=0 && no<16);
    assert(scale>0 && scale<=1 && (width==count[id] || width==count[id]+1));
}
static void HuSprGrpPosSet(int id,float x,float y) {
    assert(id>=0 && id<groups && isfinite(x) && isfinite(y));
    coords[id][0]=x; coords[id][1]=y;
}
static void HuSprPriSet(int id, int i, int p) {
    assert(id>=0 && id<groups);
    assert(i>=0 && i<count[id] && i==priorities[id] && p==2);
    ++priorities[id];
}
static void HuSprGrpZRotSet(int id, float a) {}
static void HuSprGrpScaleSet(int id, float x, float y) {}
static void HuSprGrpTPLvlSet(int id, float a) {}
static void GameMesSprKill(GAMEMES *m) {}
''' + function(path, 'GameMesMgWinInit') + '\n' + function(path, 'GameMesMgWinExec') + r'''
static int make(GAMEMES *m,...) {
    groups=0;
    *m=(GAMEMES){0};
    va_list ap;
    va_start(ap,m);
    int created=GameMesMgWinInit(m,ap);
    va_end(ap);
    return created;
}
int main(void) {
    GAMEMES m;
    assert(sizeof WinnerMesNameX / sizeof WinnerMesNameX[0] >= 5);
    assert(sizeof WinnerMesNameY / sizeof WinnerMesNameY[0] >= 5);
    for (GameMesLanguageNo=0;GameMesLanguageNo<6;++GameMesLanguageNo) {
        for (int first=0;first<16;++first) for(int n=1;n<=4;++n) {
            assert(make(&m,0,first,n>1?(first+1)%16:-1,n>2?(first+2)%16:-1,n>3?(first+3)%16:-1));
            assert(m.charNum==n+1 && groups==n+1);
            for(int i=0;i<groups;++i) assert(priorities[i]==count[i]);
            for(int tick=0;tick<20;++tick) assert(GameMesMgWinExec(&m));
            for(int i=1;i<groups;++i) {
                assert(coords[i][0]==WinnerMesNameX[i] && coords[i][1]==WinnerMesNameY[i]);
                assert(coords[i][0]>0 && coords[i][0]<576 && coords[i][1]>0 && coords[i][1]<480);
            }
        }
    }
    assert(!make(&m,0,-1,-1,-1,-1) && groups==0);
    assert(!make(&m,0,16,999,0x7fffffff,-1) && groups==0);
    assert(make(&m,0,16,1,-1,0x7fffffff) && groups==2 && WinnerMesCharNo[0]==1);
}
''')
