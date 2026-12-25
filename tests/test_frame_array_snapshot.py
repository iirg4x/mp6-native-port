"""Replay the live array collector against a fresh per-address size map."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build
from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]


def snapshot_source():
    src = (ROOT / 'src/gx/frame_interp.c').read_text()
    start = src.rindex('typedef struct {', 0, src.index('} FiArr;'))
    return '\n'.join([
        src[start:src.index('static int fi_arr_enabled', start)],
        *(function(src, name) for name in (
            'fi_grow', 'rd_be32', 'fi_rd_be64', 'fi_arr_cmp', 'fi_arr_hint',
            'fi_arr_index', 'fi_arr_bind', 'fi_arr_source', 'fi_arr_snapshot')),
    ])


class ArraySnapshot(unittest.TestCase):
    def test_sizes_contents_and_lookups(self):
        code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <stdio.h>
#define MP6_AURORA_RETAINED_REPLAY
#define GX_AURORA_LOAD_ARRAYBASE 0x40
typedef struct { uint32_t offset, auroraSub; } FiCmd;
typedef struct {
    int walkOk;
    uint32_t commandCount;
    const uint8_t *data;
    const FiCmd *commands;
} FiStream;
static int enabled = 1, invalidated, t_arrBeside;
static uint64_t s_arrVerifyOk, s_arrVerifyBad;
static _Atomic unsigned long long s_arrBesideMisses;
static int fi_diag(void) { return 0; }
static int fi_arr_enabled(void) { return enabled; }
static void aurora_gx_replay_invalidate(void) { ++invalidated; }
enum { K = 2049, R = 4096 };
static uint8_t values[K][64], encoded[R * 15];
static FiCmd cmds[R];
static uint32_t expected[K], carry;
static uint32_t aurora_gx_bound_arrays(const void **p, uint32_t *sizes, uint32_t max) {
    if (!carry) return 0;
    assert(max);
    *p = values[7]; *sizes = carry;
    return 1;
}
''' + snapshot_source() + r'''
static uint32_t next(void) {
    static uint32_t x = 42;
    x = x*1664525u + 1013904223u;
    return x >> 8;
}
static void bind(uint32_t i, uint32_t idx, uint32_t size) {
    uint64_t address = (uintptr_t)values[idx];
    cmds[i] = (FiCmd){15*i, GX_AURORA_LOAD_ARRAYBASE | (i&15)};
    for (int b=0;b<8;++b) encoded[15*i+3+b]=(uint8_t)(address>>(56-8*b));
    for (int b=0;b<4;++b) encoded[15*i+11+b]=(uint8_t)(size>>(24-8*b));
    if (size>expected[idx]) expected[idx]=size;
}
static void check(uint32_t n) {
    FiStream s={1,n,encoded,cmds};
    uint32_t k=0,offset=0;
    if(carry>expected[7]) expected[7]=carry;
    fi_arr_snapshot(&s);
    for(uint32_t i=0;i<K;++i) {
        if (expected[i]) {
            assert(k<s_arrCount && s_arr[k].address==(uintptr_t)values[i]);
            assert(s_arr[k].size==expected[i] && s_arr[k].offset==offset);
            assert(fi_arr_source(values[i],expected[i],NULL)==s_arrArena+offset);
            assert(!memcmp(values[i],s_arrArena+offset,expected[i]));
            offset+=(expected[i]+15u)&~15u;
            ++k;
        }
        assert(!fi_arr_source(values[i],expected[i]+1,NULL));
    }
    assert(s_arrCount==k && !!s_arrValid==!!k);
    memset(expected,0,sizeof(expected));
}
int main(void) {
    /* Find an actual collision, including when the linker moves values. */
    uint32_t first=0, other=0;
    for(uint32_t i=0;i<K && !other;++i)
        for(uint32_t j=i+1;j<K;++j)
            if(fi_arr_hint((uintptr_t)values[i])==fi_arr_hint((uintptr_t)values[j])) {
                first=i; other=j; break;
            }
    assert(other);
    bind(0,first,7); bind(1,other,40); bind(2,first,45); bind(3,first,18);
    check(4);
    assert(invalidated);
    /* Reorder, shrink, and write the same memory again. */
    memset(values,0x53,sizeof(values));
    bind(0,other,4); bind(1,first,3); carry=25; check(2);
    carry=13; check(0);
    carry=0; check(0);
    for(uint32_t t=1;t<=300;++t) {
        uint32_t n=next()%R;
        memset(values,(int)t,sizeof(values));
        for(uint32_t i=0;i<n;++i) bind(i,next()%K,next()%65);
        carry=next()%65; check(n);
    }
    FiStream s={1,1,encoded,cmds};
    enabled=0; fi_arr_snapshot(&s);
    assert(!s_arrCount && !s_arrValid);
    enabled=1; carry=0;
    bind(0,0,UINT32_MAX-16u); bind(1,1,17);
    s.commandCount=2;
    fi_arr_snapshot(&s);
    assert(!s_arrCount && !s_arrValid);
    memset(expected,0,sizeof(expected));
    bind(0,0,16); check(1);
    free(s_arr); free(s_arrArena);
}
'''
        with tempfile.TemporaryDirectory(prefix='snapshot-', dir=ROOT / 'build') as folder:
            source = Path(folder) / 'snapshot.c'
            exe = source.with_suffix('.exe')
            source.write_text(code)
            subprocess.run([build.ZIG, 'cc', '-std=c11', '-O2', '-UNDEBUG',
                            str(source), '-o', str(exe)], check=True, timeout=60)
            subprocess.run([str(exe)], check=True, timeout=15)
