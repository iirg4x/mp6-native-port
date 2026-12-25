// third_party/aurora/lib/gx/resident.cpp: handles, retirement and the
// flush index that marks geometry stale when the game rewrites its arrays.
#include "gx/resident.hpp"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace aurora::gx;

int main() {
  static unsigned char memory[4096];
  const unsigned char vertices[12] = {};
  const uint32_t indices[3] = {0, 1, 2};
  const resident::ArrayDesc a[2] = {{9, memory + 100, 64}, {10, memory + 1000, 32}};
  const resident::ArrayDesc b[1] = {{9, memory + 200, 400}};
  const uint32_t ha = resident::create(vertices, sizeof(vertices), indices, 3, a, 2);
  const uint32_t hb = resident::create(vertices, sizeof(vertices), indices, 3, b, 1);
  const uint32_t hc = resident::create(vertices, sizeof(vertices), indices, 3);
  assert(ha && hb && hc && ha != hb);
  auto ea = resident::find(ha), eb = resident::find(hb);
  assert(ea && eb && ea->arrays.size() == 2 && ea->arrays[1].offset >= 12);

  // Misses: just before, between and after the arrays.
  resident::note_written(memory + 0, memory + 100);
  resident::note_written(memory + 164, memory + 200);
  resident::note_written(memory + 600, memory + 1000);
  resident::note_written(memory + 1032, memory + 4096);
  assert(!ea->stale && !eb->stale);
  // A flush over the end of b only.
  resident::note_written(memory + 599, memory + 700);
  assert(!ea->stale && eb->stale);
  // A one-byte flush inside a's second array.
  resident::note_written(memory + 1031, memory + 1032);
  assert(ea->stale);

  // Retirement: the handle stays usable for RetireAfter collects, then goes.
  resident::release(hb);
  for (uint32_t i = 0; i + 1 < resident::RetireAfter; ++i) resident::collect();
  assert(resident::find(hb));
  resident::collect();
  assert(!resident::find(hb));
  // The released range is reused and the index forgets the old array.
  const uint32_t hd = resident::create(vertices, sizeof(vertices), indices, 3, b, 1);
  assert(hd && hd != hb && !resident::find(hb));
  auto ed = resident::find(hd);
  resident::note_written(memory + 300, memory + 301);
  assert(ed->stale);

  // Malformed input is refused.
  assert(resident::create(vertices, sizeof(vertices), indices, 2) == 0);
  assert(!ea->msaa.count);
  const uint32_t panel[] = {0, 1, 2, 1, 2, 0, 2, 0, 1};
  auto makePanel = [&](resident::MsaaDraw policy) {
    return resident::find(resident::create(vertices, sizeof(vertices), panel, 9, nullptr, 0, policy));
  };
  auto split = makePanel({9, 3, 6});
  assert(split && split->msaa.count == 9 && split->msaa.begin == 3 && split->msaa.end == 6);
  assert(makePanel({6, 0, 0})->msaa.count == 6);
  assert(!makePanel({12, 0, 0})->msaa.count);
  assert(!makePanel({8, 3, 6})->msaa.count);
  assert(!makePanel({9, 6, 3})->msaa.count);
  assert(!makePanel({9, 1, 3})->msaa.count);
  assert(!makePanel({9, 3, 8})->msaa.count);
  assert(!makePanel({9, 3, 3})->msaa.count);
  assert(!resident::take_uploads().empty());
  std::puts("resident registry: PASS");
  return 0;
}
