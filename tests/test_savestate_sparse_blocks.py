"""Round-trip the real sparse-block index and commit loop across region boundaries."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build
from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]


class SparseBlocks(unittest.TestCase):
    def test_sparse_block_layout_and_commit(self):
        src = (ROOT / 'src/os/savestate.c').read_text()
        types = []
        for name in ('Mp6SavestateRegion', 'Mp6SsBlockOffset', 'Mp6SsCommitJobs'):
            end = src.index('} ' + name + ';') + len(name) + 3
            types.append(src[src.rindex('typedef struct {', 0, end):end])
        code = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define MP6_SS_REGION_ARENA 1
#define MP6_SS_REGION_ARAM 4
#define MP6_SS_BLOCK 64
static uint64_t compressBound(unsigned n) { return n+24; }
''' + '\n'.join(types + [function(src, 'mp6_ss_index_blocks'),
                          function(src, 'mp6_ss_commit_block')]) + r'''
int main(void) {
    enum { N=6, END=5*64+21 };
    /* The middle and final blocks straddle region boundaries.
       ARAM must use the running host's buffer rather than a saved address. */
    unsigned char live[END+2], scratch[END], expected[END];
    Mp6SavestateRegion regions[] = {
        {.kind=1, .size=128, .addr=(uintptr_t)(live+1)},
        {.kind=2, .size=47,  .addr=(uintptr_t)(live+129)},
        {.kind=4, .size=153, .addr=0},
        {.kind=3, .size=13, .addr=(uintptr_t)(live+329)}
    };
    Mp6SsBlockOffset offsets[N];
    uint32_t bytes[N]={0};
    uint64_t stream,packed;
    for(unsigned mask=0;mask<(1u<<N);++mask) {
        memset(live,0xA9,sizeof(live));
        memset(expected,0,sizeof(expected));
        uint32_t cursor=0,payload=0;
        for(unsigned i=0;i<N;++i) {
            bytes[i]=(mask&(1u<<i))?12+i:0;
            payload+=bytes[i];
            if(bytes[i]) {
                for(unsigned j=i*64;j<END && j<(i+1)*64;++j)
                    scratch[cursor++]=expected[j]=(unsigned char)(j+17);
            }
        }
        assert(mp6_ss_index_blocks(bytes,N,END,offsets,&stream,&packed));
        assert(packed==cursor && stream==payload);
        Mp6SsCommitJobs job={
            .raw=scratch,.rawBytes=END,.regions=regions,.nRegion=4,
            .blockBytes=bytes,.blockOffset=offsets,.aram=live+176,
            .newZeroStart=128
        };
        /* Simulate the workers finishing in reverse order. */
        for(int i=N-1;i>=0;--i){
            if(bytes[i]) cursor-=i==N-1?21:64;
            payload-=bytes[i];
            assert(offsets[i].stream==payload && offsets[i].scratch==cursor);
            mp6_ss_commit_block(i,&job);
        }
        assert(live[0]==0xA9 && live[END+1]==0xA9);
        assert(!memcmp(live+1,expected,END));

        /* An implicit zero at the end of a newly backed arena is not
           written. A nonzero saved allocation there still takes priority. */
        job.newZeroStart=64;
        memset(live+65,0x55,64);
        mp6_ss_commit_block(1,&job);
        for(int i=64;i<128;++i)
            assert(live[i+1]==(bytes[1]?expected[i]:0x55));
    }
    bytes[1]=89;
    assert(!mp6_ss_index_blocks(bytes,N,END,offsets,&stream,&packed));
}
'''
        with tempfile.TemporaryDirectory(prefix='save-blocks-', dir=ROOT / 'build') as tmp:
            source = Path(tmp) / 'test.c'
            exe = source.with_suffix('.exe')
            source.write_text(code)
            subprocess.run([build.ZIG, 'cc', '-std=c11', '-O2', '-UNDEBUG',
                            str(source), '-o', str(exe)], check=True, timeout=60)
            subprocess.run([str(exe)], check=True, timeout=10)
