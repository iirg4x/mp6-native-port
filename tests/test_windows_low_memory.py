"""Run the real Win32 low-address allocator with fragmented address space."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]


class LowMemoryStartupOrder(unittest.TestCase):
    def test_claims_address_space_before_renderer_or_launcher(self):
        source = (ROOT / 'src/main_native.c').read_text()
        start = source.index('int main(int argc, char **argv) /* expands to aurora_main')
        body = source[start:]
        self.assertLess(body.index('mp6_prepare_low_memory();'), body.index('mp6_launcher_decide_mode('))
        self.assertLess(body.index('mp6_prepare_low_memory();'), body.index('aurora_initialize('))


@unittest.skipUnless(os.name == 'nt', 'Windows virtual-memory contract')
class WindowsLowMemory(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix='low-memory-', dir=ROOT / 'build')
        cls.addClassCleanup(cls.temporary.cleanup)
        directory = Path(cls.temporary.name)
        source = (ROOT / 'src/host/host_win32.c').read_text()
        subject = source[source.index('static void *g_preparedGameArena;'):
                         source.index('int mp6_host_image_below_4gb(void)')]
        fixture = directory / 'low-memory.c'
        fixture.write_text('''#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include "host.h"
#include "mp6_heap_scale.h"
#include "mp6_coro_layout.h"
#include "mp6_savestate.h"
''' + subject + '''
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "check failed line %d: %s\\n", __LINE__, #x); return 1; } } while (0)
int main(int argc, char **argv) {
    MEMORY_BASIC_INFORMATION region;
    if (argc > 1 && argv[1][0] == 'f') {
        const uintptr_t bases[] = {0x80000000u,0x90000000u,0xA0000000u,0xB0000000u,
            0x40000000u,0x50000000u,0x60000000u,0x70000000u,0x20000000u,0x30000000u,MP6_CORO_POOL_BASE};
        void *blocks[sizeof(bases)/sizeof(bases[0])] = {0};
        for (size_t i=0; i<sizeof(blocks)/sizeof(blocks[0]); ++i)
            blocks[i] = VirtualAlloc((void *)bases[i], 65536, MEM_RESERVE, PAGE_NOACCESS);
        void *pool = mp6_host_arena_reserve(MP6_CORO_POOL_BASE, MP6_CORO_POOL_SIZE);
        CHECK(pool && mp6_host_range_below_4gb(pool, MP6_CORO_POOL_SIZE));
        for (size_t i=0; i<sizeof(blocks)/sizeof(blocks[0]); ++i) {
            CHECK(pool != (void *)bases[i]);
            if (blocks[i]) {
                CHECK(VirtualQuery(blocks[i], &region, sizeof(region)));
                CHECK(region.AllocationBase == blocks[i] && region.State == MEM_RESERVE);
                VirtualFree(blocks[i], 0, MEM_RELEASE);
            }
        }
        VirtualFree(pool, 0, MEM_RELEASE);
        return 0;
    }
    CHECK(mp6_host_memory_prepare());
    void *game = g_preparedGameArena;
    void *pool = g_preparedCoroPool;
    CHECK(mp6_host_memory_prepare());
    CHECK(game == g_preparedGameArena && pool == g_preparedCoroPool);
    CHECK(VirtualQuery(game, &region, sizeof(region)));
    CHECK(region.State == MEM_RESERVE && region.RegionSize >= MP6_ARENA_EXPANDED_BYTES);
    CHECK(VirtualQuery(pool, &region, sizeof(region)) && region.State == MEM_RESERVE);
    CHECK(!mp6_host_arena_reserve(0, (size_t)MP6_ARENA_EXPANDED_BYTES + 1));
    CHECK(!mp6_host_arena_reserve(MP6_CORO_POOL_BASE, MP6_CORO_POOL_SIZE + 1));
    CHECK(!mp6_host_arena_reserve(0, 0));
    const size_t bytes = argc > 1 && argv[1][0] == 'e' ? MP6_ARENA_EXPANDED_BYTES : MP6_ARENA_RETAIL_BYTES;
    CHECK(mp6_host_arena_reserve(0, bytes) == game);
    CHECK(VirtualQuery(game, &region, sizeof(region)) && region.State == MEM_COMMIT);
    if (bytes == MP6_ARENA_RETAIL_BYTES) {
        CHECK(VirtualQuery((char *)game + bytes, &region, sizeof(region)));
        CHECK(region.State == MEM_RESERVE);
    }
    /* HEAP_SPACE starts at an unaligned offset. The header and all
       other heaps must stay backed, even across a failed resize. */
    const size_t block = MP6_SAVESTATE_BLOCK_BYTES;
    const size_t spare = 155 * block + 998 * 1024;
    char *space = (char *)game + bytes - spare;
    space[-1] = 55;
    space[0] = 11;
    space[39] = 42;
    mp6_host_win32_defer_space(space, spare - 1);
    mp6_host_win32_defer_space(NULL, spare);
    mp6_host_win32_defer_space((char *)game + bytes - 8, 8);
    CHECK(!mp6_host_win32_deferred_space());
    mp6_host_win32_defer_space(space, spare);
    size_t saved = mp6_host_win32_deferred_space();
    CHECK(saved >= 154 * block && saved < spare && !(saved % block));
    char *start = (char *)game + bytes - saved;
    CHECK(VirtualQuery(start - 1, &region, sizeof(region)) && region.State == MEM_COMMIT);
    CHECK(VirtualQuery(start, &region, sizeof(region)) && region.State == MEM_RESERVE);
    CHECK(VirtualQuery((char *)game + bytes - 1, &region, sizeof(region)) && region.State == MEM_RESERVE);
    CHECK(space[-1] == 55 && space[0] == 11 && space[39] == 42);
    CHECK(mp6_host_win32_commit_space());
    CHECK(!mp6_host_win32_deferred_space());
    CHECK(VirtualQuery(start, &region, sizeof(region)) && region.State == MEM_COMMIT);
    CHECK(start[0] == 0 && start[saved - 1] == 0);
    start[0] = 20;
    start[saved-1] = 7;
    CHECK(mp6_host_win32_commit_space());
    CHECK(start[0] == 20 && start[saved-1] == 7 && space[39] == 42);
    CHECK(mp6_host_win32_coro_pool() == pool);
    CHECK(!mp6_host_win32_coro_slot(-1));
    CHECK(!mp6_host_win32_coro_slot(MP6_CORO_MAX_SLOTS));
    CHECK(VirtualQuery(pool, &region, sizeof(region)) && region.State == MEM_RESERVE);
    char *first = mp6_host_win32_coro_slot(0);
    CHECK(first == pool);
    first[0] = 5;
    first[MP6_CORO_SLOT_SIZE - 1] = 7;
    CHECK(VirtualQuery(pool, &region, sizeof(region)) && region.State == MEM_COMMIT);
    CHECK(region.RegionSize == MP6_CORO_SLOT_SIZE);
    /* A quick-save can restore a high numbered slot before intervening
       stacks ever exist in this process. Recommitting a live slot is safe. */
    char *last = mp6_host_win32_coro_slot(MP6_CORO_MAX_SLOTS - 1);
    CHECK(last == first + (MP6_CORO_MAX_SLOTS - 1) * MP6_CORO_SLOT_SIZE);
    last[MP6_CORO_SLOT_SIZE - 1] = 9;
    CHECK(mp6_host_win32_coro_slot(0) == first);
    CHECK(first[0] == 5 && first[MP6_CORO_SLOT_SIZE - 1] == 7);
    CHECK(VirtualQuery(first + MP6_CORO_SLOT_SIZE, &region, sizeof(region)));
    CHECK(region.State == MEM_RESERVE && region.RegionSize == (MP6_CORO_MAX_SLOTS - 2) * MP6_CORO_SLOT_SIZE);
    CHECK(mp6_host_arena_reserve(MP6_CORO_POOL_BASE, MP6_CORO_POOL_SIZE) == pool);
    CHECK(last[MP6_CORO_SLOT_SIZE - 1] == 9);
    CHECK(mp6_host_range_below_4gb(game, bytes));
    CHECK(mp6_host_range_below_4gb(pool, MP6_CORO_POOL_SIZE));
    CHECK((uintptr_t)game + bytes <= (uintptr_t)pool || (uintptr_t)pool + MP6_CORO_POOL_SIZE <= (uintptr_t)game);
    ((char *)game)[bytes-1] = 1;
    ((char *)pool)[MP6_CORO_POOL_SIZE-1] = 2;
    VirtualFree(game, 0, MEM_RELEASE);
    VirtualFree(pool, 0, MEM_RELEASE);
    return 0;
}
''', encoding='utf-8')
        cls.exe = directory / 'low-memory.exe'
        result = subprocess.run([build.ZIG, 'cc', '-O2', '-I', str(ROOT / 'include'),
                                 '-I', str(ROOT / 'src/host'), str(fixture), '-o', str(cls.exe)],
                                capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stderr)

    def test_reserve_then_commit_only_selected_heap_size(self):
        for mode in ('retail', 'expanded'):
            with self.subTest(mode=mode):
                result = subprocess.run([str(self.exe), mode], capture_output=True, text=True, timeout=15)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_free_holes_are_found_when_all_fixed_candidates_are_occupied(self):
        result = subprocess.run([str(self.exe), 'fragmented'], capture_output=True, text=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
