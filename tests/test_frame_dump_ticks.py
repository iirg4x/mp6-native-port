"""Keep unlocked shadow comparison frames tied to the tick that requested them."""
import csv
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from tools import build


ROOT = Path(__file__).resolve().parents[1]


class FrameDumpTicks(unittest.TestCase):
    def test_replay_readback_can_span_a_game_tick(self):
        harness = r'''
#include <stdint.h>
#include <string.h>
#include "mp6_diag.h"

long mp6_tick_count = 100;
int mp6_host_mkdir(const char *dir) { return 0; }
uint64_t mp6_host_monotonic_ns(void) { return 12345; }
int mp6_console_cvar_get(int id, int fallback) { return fallback; }

unsigned aurora_gx_debug_capture_present_frame(
    void *out, unsigned capacity, unsigned x, unsigned y, unsigned w, unsigned h,
    unsigned *srcW, unsigned *srcH, unsigned *outW, unsigned *outH, unsigned *fmt)
{
    *srcW = *srcH = *outW = *outH = 1;
    *fmt = 1;
    if (out && capacity >= 4) {
        memset(out, (int)mp6_tick_count, 4);
        ++mp6_tick_count;  /* Game advances while the GPU readback completes. */
    }
    return 4;
}

int main(void)
{
    mp6_frame_dump_trigger("ovl.start=mdseldll");
    mp6_frame_dump_present(0);
    ++mp6_tick_count;
    for (int i = 0; i < 3; ++i) mp6_frame_dump_present(1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "readback.c"
            source.write_text(harness, encoding="utf-8")
            exe = root / ("readback.exe" if os.name == "nt" else "readback")
            subprocess.run([build.ZIG, "cc", "-O2", "-Iinclude", "-Isrc/host",
                            source, "src/gx/frame_dump.c", "-o", exe], cwd=ROOT, check=True)
            env = {k: v for k, v in os.environ.items() if not k.startswith("MP6_")}
            env.update(MP6_FRAME_DUMP=str(root), MP6_FRAME_DUMP_TRIGGER="ovl.start=mdseldll",
                       MP6_FRAME_DUMP_TICKS="1,2,3")
            subprocess.run([exe], cwd=root, env=env, check=True, capture_output=True)
            with (root / "index.csv").open(newline="") as stream:
                frames = list(csv.DictReader(stream))
            self.assertEqual([int(row["tick"]) for row in frames], [101, 102, 103])
            for row in frames:
                data = (root / f"f{int(row['seq']):06}.mfd").read_bytes()
                self.assertEqual(row["replay"], "1")
                self.assertEqual(struct.unpack_from("<Q", data, 40)[0], int(row["tick"]))
                self.assertEqual(data[-4:], bytes([int(row["tick"])]) * 4)
