"""Ownership, hook order and read marks when a recorded GX tick is handed off."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build
from tests.test_frame_resource_lifetimes import declaration, function

ROOT = Path(__file__).resolve().parents[1]


class DeferredGxStream(unittest.TestCase):
    def test_exchange_and_decode(self):
        fifo = (ROOT / 'third_party/aurora/lib/gx/fifo.cpp').read_text()
        frame = (ROOT / 'src/gx/frame_interp.c').read_text()
        # Exercise the real byte handoff and drains. The fixture's decoder
        # observes both the actual data pointer and the bytes at each drain.
        code = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
namespace aurora::gx::fifo {
namespace detail {
uint8_t *sBufferData, *sDlBuffer;
uint32_t sBufferSize, sBufferCapacity, sDlSize, sDlWritePos;
bool sInDisplayList;
}
uint32_t sPendingReadEnd;
bool sDrainsHeld;
uint64_t sHeldDrainRequests;
void (*sDrainCaptureFn)(const void *, uint32_t, void *);
void *sDrainCaptureUser;
std::vector<uint8_t> decoded;
const uint8_t *last;
int decodes;
void process(const uint8_t *bytes, uint32_t size, bool be) {
    assert(be);
    last = bytes;
    ++decodes;
    decoded.assign(bytes, bytes + size);
}
''' + declaration(fifo, 'OwnBuffer') + r'''
thread_local OwnBuffer *tOwnBuffer;
''' + '\n'.join(function(fifo, name) for name in (
            'init', 'write_data_grow', 'clear_buffer', 'drain')) + r'''
void write_data(const void *bytes, uint32_t size) {
    assert(!detail::sInDisplayList);
    if (detail::sBufferSize + size > detail::sBufferCapacity) return write_data_grow(bytes, size);
    memcpy(detail::sBufferData + detail::sBufferSize, bytes, size);
    detail::sBufferSize += size;
}
}
''' + '\n'.join(function(fifo, name) for name in (
            'aurora_gx_pending_read_end', 'aurora_gx_take_pending', 'aurora_gx_swap_pending',
            'aurora_gx_submit_raw', 'aurora_gx_submit_recorded', 'aurora_gx_own_buffer')) + r'''
using namespace aurora::gx::fifo;
struct FiStream {
    uint8_t *data;
    uint32_t cap, size, *chunkEnd, chunkCount, chunkCap, skipFrom;
} s_streams[3];
int s_cur, s_tickDecode, s_inReplay;
int fi_held_drain_since_last() { return sHeldDrainRequests != 0; }
void fi_capture_fail() { abort(); }
''' + '\n'.join(function(frame, name) for name in (
            'fi_grow', 'fi_capture_sink', 'fi_take_tick_bytes')) + r'''
int main() {
    init();
    std::vector<uint8_t> big(70001, 0x44);
    big[70000] = 0x51;
    auto &s = s_streams[0];
    write_data(big.data(), big.size());
    const auto initial = detail::sBufferData;
    sPendingReadEnd = 53;
    fi_take_tick_bytes(); // A cold slot still uses the ordinary capture.
    assert(s.size == big.size() && s.skipFrom == 53 && detail::sBufferData == initial);
    assert(s.data != initial && s.chunkCount == 1 && s.chunkEnd[0] == s.size);
    const auto spare = s.data;
    const auto originalCap = detail::sBufferCapacity, spareCap = s.cap;
    s.size = s.chunkCount = 0;
    const uint8_t bytes[]{1,2,3,4,5,6,7,8};
    write_data(bytes, sizeof(bytes));
    sPendingReadEnd = 2;
    fi_take_tick_bytes();
    assert(s.data == initial && s.size == 8 && s.cap == originalCap && s.skipFrom == 2);
    assert(s.chunkCount == 1 && s.chunkEnd[0] == 8 && !memcmp(s.data,bytes,8));
    assert(detail::sBufferData == spare && detail::sBufferCapacity == spareCap);
    assert(!detail::sBufferSize && !sPendingReadEnd);
    write_data(bytes, 3);
    sPendingReadEnd = 2;
    fi_take_tick_bytes(); // A second chunk must append and preserve the prefix.
    assert(s.size == 11 && s.skipFrom == 10 && s.chunkCount == 2 && s.chunkEnd[1] == 11);
    assert(s.data == initial && !memcmp(s.data,bytes,8) && !memcmp(s.data+8,bytes,3));
    s.size = s.chunkCount = 0;
    ++sHeldDrainRequests;
    write_data(bytes, 5);
    detail::sInDisplayList = true;
    assert(!aurora_gx_swap_pending(&s.data,&s.cap) && detail::sBufferSize == 5);
    detail::sInDisplayList = false;
    fi_take_tick_bytes();
    assert(s.data == spare && s.size == 5 && s.skipFrom == UINT32_MAX);
    write_data(big.data(), big.size());
    sPendingReadEnd = 75;
    aurora_gx_own_buffer(1);
    assert(!aurora_gx_swap_pending(&s.data,&s.cap));
    aurora_gx_submit_recorded(bytes, 1, 4);
    aurora_gx_submit_recorded(bytes, 4, 8);
    assert(!decodes);
    drain();
    assert(decodes == 1 && last == bytes + 1 && decoded == std::vector<uint8_t>(bytes+1,bytes+8));
    drain();
    assert(decodes == 1);
    aurora_gx_submit_recorded(bytes, 0, 2);
    aurora_gx_submit_recorded(bytes, 4, 7);
    aurora_gx_submit_raw(bytes, 1);
    drain();
    assert(decodes == 2 && decoded == std::vector<uint8_t>({1,2,5,6,7,1}));
    aurora_gx_submit_raw(bytes, 2);
    aurora_gx_submit_recorded(bytes, 3, 5);
    drain();
    assert(decodes == 3 && decoded == std::vector<uint8_t>({1,2,4,5}));
    aurora_gx_submit_recorded(bytes, 0, 2);
    aurora_gx_submit_recorded(s.data, 2, 4); // Adjacent offsets, different owners.
    aurora_gx_own_buffer(0);
    assert(decodes == 4 && decoded == std::vector<uint8_t>({1,2,3,4}));
    assert(detail::sBufferSize == big.size() && sPendingReadEnd == 75);
    drain();
    assert(decodes == 5 && decoded == big);
    aurora_gx_submit_recorded(bytes, 1, 3);
    assert(detail::sBufferSize == 2 && sPendingReadEnd == 2);
    drain();
    assert(decodes == 6 && decoded == std::vector<uint8_t>({2,3}));
    free(s.data);
    free(s.chunkEnd);
    free(detail::sBufferData);
}
'''
        with tempfile.TemporaryDirectory(prefix='deferred-gx-', dir=ROOT / 'build') as folder:
            source = Path(folder) / 'test.cpp'
            exe = Path(folder) / 'test.exe'
            source.write_text(code)
            subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG',
                            str(source), '-o', str(exe)], check=True, timeout=90)
            subprocess.run([str(exe)], check=True, timeout=10)
