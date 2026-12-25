"""Boundary tests for the window message reader and English number insertions."""
import unittest

from tests.native_gameplay import function, run_c, source
from tests.test_native_modes import function_body


class MessageBounds(unittest.TestCase):
    def test_directory_and_entry_limits(self):
        names = ('HuWinMesMaxDirGet', 'HuWinMesMaxNumGet', 'HuWinMesDataPtrGet', 'HuWinMesPtrGet')
        run_c(self, r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef uint32_t u32;
static u32 *messDataPtr;
enum { WIN_MESSAGE_INDEX_MASK=65535 };
#define OSReport(...) ((void)0)
static u32 be32(const u32 *p) { return __builtin_bswap32(*p); }
''' + '\n'.join(function('game/window.c', name) for name in names) + r'''
int main(void) {
    assert(!HuWinMesMaxDirGet() && !HuWinMesMaxNumGet(0));
    assert(!HuWinMesDataPtrGet(NULL,0) && !*HuWinMesPtrGet(0));
    /* One directory, two messages. Offsets start just after each count. */
    u32 words[]={1,4,2,8,16,0,0,0,0};
    for(int i=0;i<9;++i) words[i]=__builtin_bswap32(words[i]);
    memcpy(&words[6],"one",4);
    memcpy(&words[8],"two",4);
    messDataPtr=words;
    assert(HuWinMesMaxDirGet()==1 && HuWinMesMaxNumGet(0)==2);
    assert(!strcmp(HuWinMesPtrGet(0),"one") && !strcmp(HuWinMesPtrGet(1),"two"));
    assert(HuWinMesMaxNumGet(1u<<16)==0);
    for(u32 i=2;i<=65535;++i) {
        assert(!HuWinMesDataPtrGet(words,i) && !*HuWinMesPtrGet(i));
        assert(!HuWinMesDataPtrGet(words,i<<16));
    }
    assert(!*HuWinMesPtrGet(65536));
}
''')

    def test_counts_and_terminal_substitutions(self):
        path = 'game/window.c'
        game = source(path)
        start = game.index('static char *mesWordTblEng[10]')
        table = game[start:game.index('};', game.index('static char *mesWordTblEngPlural', start))+2]
        names = ('HuWinAtoi', 'HuWinPluralGet', 'HuWinMesCopy', 'HuWinMesCopyCheck')
        run_c(self, r'''
#include <assert.h>
#include <stdint.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
typedef int s16,s32,HUWINID,BOOL;
typedef unsigned char u8;
enum { HUWIN_INSERTMES_MAX=16, TRUE=1, FALSE=0, HEAP_HEAP=0 };
typedef struct { char *mesCopy, *messDataInsert[16]; } HUWIN;
static HUWIN winData[1];
static int fail,allocations;
static void *HuMemDirectMalloc(int heap,int bytes) {
    assert(bytes>0);
    if(fail) return NULL;
    ++allocations;
    return malloc(bytes);
}
static void HuMemDirectFree(void *ptr) { assert(ptr); free(ptr); --allocations; }
''' + table + '\n' + '\n'.join(function_body(game[start:], name) for name in names) + r'''
int main(void) {
    char count[]={'1',14,'2',25,'3',26,'4',28,'5',30,'6',31,'7','8',0};
    char terminal[]={25,1,' ','c','o','i','n',0,'B','A','D',0};
    char multiple[]={25,1,' ','c','o','i','n',25,2,' ','o','r','b',0};
    char invalid[]={25,17,' ','c','o','i','n',0};
    char digits[1000];
    memset(digits,'9',sizeof digits-1); digits[999]=0;
    assert(HuWinAtoi(NULL)==0 && HuWinAtoi(count)==18);
    assert(HuWinAtoi("000000000000000000000000001")==1);
    assert(HuWinAtoi("a123b456")==123456 && HuWinAtoi("2147483646")==INT_MAX-1);
    assert(HuWinAtoi("2147483647")==INT_MAX && HuWinAtoi("2147483648")==INT_MAX);
    assert(HuWinAtoi(digits)==INT_MAX && HuWinAtoi("3\037")==3);
    winData[0].messDataInsert[0]="2";
    winData[0].messDataInsert[1]="3";
    assert(HuWinMesCopyCheck(terminal) && !HuWinMesCopyCheck("X\037"));
    assert(!strcmp(HuWinMesCopy(0,terminal),"\031\001 coins"));
    assert(!strcmp(HuWinMesCopy(0,multiple),"\031\001 coins\031\002 orbs"));
    winData[0].messDataInsert[0]="1";
    assert(!strcmp(HuWinMesCopy(0,terminal),"\031\001 coin"));
    assert(!strcmp(HuWinMesCopy(0,winData[0].mesCopy),"\031\001 coin"));
    assert(!strcmp(HuWinMesCopy(0,invalid),invalid));
    assert(!strcmp(HuWinMesCopy(0,"X\031"),"X"));
    assert(!strcmp(HuWinMesCopy(0,""),""));
    fail=1;
    assert(HuWinMesCopy(0,terminal)==terminal && allocations==1);
    HuMemDirectFree(winData[0].mesCopy);
    assert(!allocations);
}
''')
