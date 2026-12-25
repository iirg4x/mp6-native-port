"""Standalone behavioral test for one scoped framework allocator copy.

The test deliberately compiles two copies of the patched framework heap into
different C++ namespaces. This catches accidental executable-wide operator
new/delete definitions and catches state sharing between two REL owners.
"""
from pathlib import Path
import contextlib
import io
import os
import re
import subprocess
import tempfile
import textwrap
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import apply_patches  # noqa: E402
import build  # noqa: E402


FRAMEWORK_UNITS = ("heap.cpp", "memory_manager.cpp", "free.cpp", "new.cpp")


def patched_source(rel):
    """Generate the same patched source text used by the native build."""
    with contextlib.redirect_stdout(io.StringIO()):
        apply_patches.apply_all()
    return apply_patches.generated_source(build.DECOMP, rel)


def wrapped_source(rel, namespace, directory):
    source = patched_source(rel)
    # The source is included in its own TU. A source-local rcsid is harmless,
    # while every framework type/global belongs to this namespace copy.
    text = textwrap.dedent(f"""
        #ifdef nullptr
        #undef nullptr
        #endif
        #include <cstddef>
        #include <cstdint>
        #include <cstdlib>
        #include <new>
        #include <type_traits>
        #include <vector>
        #include <list>
        #include <map>
        #include <set>
        #include <deque>
        #include <queue>
        extern "C" {{
        #include "dolphin/types.h"
        #include "game/memory.h"
        #include "REL/framework/assertion.h"
        }}
        namespace {namespace} {{
        #include "mp6_rel_allocator.h"
        #include "{Path(rel).as_posix()}"
        }}
    """).replace(f'#include "{Path(rel).as_posix()}"', source)
    path = directory / (namespace + "__" + Path(rel).stem + ".cpp")
    path.write_text(text, encoding="utf-8", newline="\n")
    return path


def harness_source():
    return r'''
#ifdef nullptr
#undef nullptr
#endif
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <list>
#include <map>
#include <set>
#include <deque>
#include <queue>
#include <vector>

static int g_allocations = 0;
static int g_frees = 0;

extern "C" {
void *HuMemDirectMallocNum(int, int size, unsigned int) {
    ++g_allocations;
    return std::malloc(static_cast<std::size_t>(size));
}
void HuMemDirectFree(void *ptr) {
    if (ptr) ++g_frees;
    std::free(ptr);
}
void __msl_assertion_failed(const char *, const char *, int) { std::abort(); }
}

namespace rel_a {
#include "mp6_rel_allocator.h"
#include "REL/framework/heap.h"
}
namespace rel_b {
void *mp6_rel_allocate(std::size_t);
void mp6_rel_release(void *);
void releaseHeapMemory();
}

namespace rel_a {
extern const int32_t heapSize = 1024 * 1024;
}
namespace rel_b {
extern const int32_t heapSize = 1024 * 1024;
}

namespace rel_a {
struct ScopedRecord {
    int value;
    MP6_REL_ALLOCATORS
};
}

int main() {
    void *a = rel_a::mp6_rel_allocate(1);
    void *b = rel_a::mp6_rel_allocate(17);
    void *c = rel_a::mp6_rel_allocate(4096);
    assert(a && b && c);
    assert((reinterpret_cast<std::uintptr_t>(a) & 31u) == 0);
    assert((reinterpret_cast<std::uintptr_t>(b) & 31u) == 0);
    assert((reinterpret_cast<std::uintptr_t>(c) & 31u) == 0);
    std::memset(a, 0x11, 1);
    std::memset(b, 0x22, 17);
    std::memset(c, 0x33, 4096);
    rel_a::mp6_rel_release(b);
    rel_a::mp6_rel_release(a);
    void *joined = rel_a::mp6_rel_allocate(256);
    assert(joined);
    rel_a::mp6_rel_release(joined);
    rel_a::mp6_rel_release(c);
    void *large = rel_a::mp6_rel_allocate(600000);
    assert(large);
    rel_a::mp6_rel_release(large);
    assert(rel_a::g_memman->allocate((std::numeric_limits<std::size_t>::max)()) == nullptr);

    std::vector<int> host(128, 7);
    assert(host[127] == 7);
    const int before = g_allocations;
    host.resize(1024);
    assert(g_allocations == before);

    {
        rel_a::RelVector<int> values;
        values.push_back(3);
        values.push_back(5);
        assert(values[1] == 5);

        rel_a::RelList<int> route{1, 2};
        rel_a::RelList<int> continuation{3, 4};
        route.splice(route.end(), continuation);
        assert(continuation.empty() && route.size() == 4);
        assert(route.front() == 1 && route.back() == 4);

        rel_a::ScopedRecord *record = new rel_a::ScopedRecord;
        record->value = 42;
        assert(record->value == 42);
        delete record;
    }

    void *other = rel_b::mp6_rel_allocate(96);
    assert(other);
    std::memset(other, 0x44, 96);
    // Releasing A's heap must not touch B's object or B's manager state.
    rel_a::releaseHeapMemory();
    void *other2 = rel_b::mp6_rel_allocate(96);
    assert(other2);
    assert(other != other2);
    for (int i = 0; i < 96; ++i) assert(static_cast<unsigned char *>(other)[i] == 0x44);
    rel_b::mp6_rel_release(other);
    rel_b::mp6_rel_release(other2);
    rel_b::releaseHeapMemory();

    // A second visit reconstructs A's manager after its backing buffer is gone.
    void *again = rel_a::mp6_rel_allocate(64);
    assert(again);
    rel_a::mp6_rel_release(again);
    rel_a::releaseHeapMemory();
    assert(g_allocations == g_frees);
    return 0;
}
'''


def main():
    if not (ROOT / "include/mp6_rel_allocator.h").is_file():
        print("allocator header is not available yet; production allocator gate is pending")
        return 2
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temp_name:
        temp = Path(temp_name)
        sources = []
        for namespace in ("rel_a", "rel_b"):
            for unit in FRAMEWORK_UNITS:
                sources.append(wrapped_source(
                    f"src/REL/framework/{unit}", namespace, temp))
        harness = temp / "allocator_main.cpp"
        harness.write_text(harness_source(), encoding="utf-8", newline="\n")
        objects = []
        flags = build.rel_cpp_flags(build.COMMON_FLAGS)
        for source in sources + [harness]:
            obj = temp / (source.stem + ".o")
            command = [build.ZIG, "c++", *flags,
                       "-O0", "-UNDEBUG", "-c", str(source), "-o", str(obj)]
            result = subprocess.run(command, cwd=ROOT, capture_output=True,
                                    text=True, timeout=120)
            if result.returncode:
                print("COMMAND", subprocess.list2cmdline(command))
                print(result.stdout + result.stderr)
                return result.returncode
            objects.append(obj)
        executable = temp / "allocator.exe"
        result = subprocess.run([build.ZIG, "c++", *map(str, objects), "-o", str(executable)],
                                cwd=ROOT, capture_output=True, text=True, timeout=120)
        if result.returncode:
            print(result.stdout + result.stderr)
            return result.returncode
        result = subprocess.run([str(executable)], cwd=ROOT, capture_output=True,
                                text=True, timeout=30)
        print(result.stdout + result.stderr)
        return result.returncode


class RelCppAllocator(unittest.TestCase):
    def test_scoped_heaps_and_host_allocator_survive_reload(self):
        if not Path(build.ZIG).is_file() or not Path(build.DECOMP).is_dir():
            self.skipTest("native compiler and pinned checkout are required")
        self.assertEqual(main(), 0)


if __name__ == "__main__":
    unittest.main()
