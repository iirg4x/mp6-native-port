"""The hovercraft must steer identically through engine sound transitions."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import apply_patches, build

ROOT = Path(__file__).resolve().parents[1]


class HovercraftInput(unittest.TestCase):
    def test_heading_is_independent_of_movement_sounds(self):
        src = apply_patches.generated_source(
            apply_patches.require_pinned_decomp(), 'src/REL/m614Dll/main.c')
        start = src.index('f32 directionAngle;')
        end = src.index('if (sideInput * sideInput', start)
        # Run the production audio decision and steering math together. Neither
        # a start/stop transition nor a silent frame may skip the angle update.
        code = r'''
#include <assert.h>
#include <math.h>
typedef float f32;
typedef double f64;
typedef struct { int state, movementSoundState; } Player;
typedef struct { int count, soundHandle; } Sound;
static Sound lbl_1_bss_A104[8];
static int stopped;
static void HuAudFXStop(int handle) { stopped = handle; }
static float fn_1_B78C(double v) { return fabs(v); }
static void sample(Player *work, int lbl_1_bss_14, float moveX, float moveZ, float moveAnalog,
                   float *forward, float *side) {
    float stickLength, forwardInput, sideInput, analogInput;
''' + src[start:end] + r'''
    *forward = forwardInput;
    *side = sideInput;
}

int main(void) {
    for (int i = 0; i < 8; ++i) lbl_1_bss_A104[i].soundHandle = 70 + i;
    for (int x = -4; x <= 4; ++x) for (int z = -4; z <= 4; ++z) {
        Player stable = {2, z ? 2 : 1};
        float f, s;
        sample(&stable, 0, x * .25f, z * .25f, 0, &f, &s);
        assert(isfinite(f) && isfinite(s));
        if (!z) assert(fabsf(f + .25f * x) < .00001f && fabsf(s) < .00001f);
        if (!x) assert(fabsf(s + .25f * z) < .00001f && fabsf(f) < .00001f);
        for (int sound = 0; sound <= 2; ++sound) for (int muted = 0; muted <= 1; ++muted)
        for (int analog = 0; analog <= 1; ++analog) {
            Player player = {2, sound};
            float actualF, actualS;
            stopped = 0;
            sample(&player, muted, .25f * x, .25f * z, .5f * analog, &actualF, &actualS);
            assert(actualF == f && actualS == s);
            int target = muted ? sound : (z || analog ? 2 : 1);
            assert(player.movementSoundState == target);
            assert(stopped == (target == sound ? 0 : (target == 2 ? 76 : 72)));
        }
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as temp:
            subject, exe = Path(temp) / 'hover.c', Path(temp) / 'hover.exe'
            subject.write_text(code, encoding='utf8')
            result = subprocess.run(
                [build.ZIG, 'cc', '-O2', '-UNDEBUG', '-fno-fast-math', '-Werror=uninitialized',
                 '-Werror=sometimes-uninitialized', '-std=gnu11', str(subject), '-o', str(exe)],
                capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
