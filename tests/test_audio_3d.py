"""Positional sound effects: src/audio/msm_3d.c and its msm_bridge.c wiring.

In-game check (a board, where board/audio.c sets the listener from the
camera): the log has "[AUDIO] msmSeSetListener(" and emitter plays, and
MP6_AUDIO_WAV_DUMP shows the left/right balance follow the camera."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build
from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding='utf-8')


class Audio3d(unittest.TestCase):
    def test_arithmetic(self):
        with tempfile.TemporaryDirectory(prefix='msm-3d-', dir=ROOT / 'build') as temporary:
            exe = Path(temporary) / 'msm3d.exe'
            result = subprocess.run([build.ZIG, 'cc', '-std=c11', '-O2', '-UNDEBUG',
                                     'tests/native/msm_3d_selftest.c', 'src/audio/msm_3d.c', '-o', str(exe)],
                                    cwd=ROOT, capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('msm 3d: PASS', result.stdout)

    def test_engine_wiring(self):
        bridge = read('src/audio/msm_bridge.c')
        for name in ('msmSeSetListener', 'msmSeUpdataListener', 'msmSeDelListener',
                     'msmSeGetEntryID', 'msmSeGetNumPlay'):
            self.assertIn(name + '(', bridge)
        play = function(bridge, 'msmSePlay')
        self.assertIn('(param->flag & MSM_SEPARAM_POS) && g_seListener.active', play)
        self.assertIn('return MSM_ERR_PLAYFAIL;', play)
        self.assertIn("def->emitterF == TRUE", play)
        self.assertIn('mp6_msm3d_pan(emi.xPan)', play)
        set_param = function(bridge, 'msmSeSetParam')
        self.assertIn('v->emiDir.x = mp6_se_coord(to.x - v->emiPos.x);', set_param)
        self.assertIn('Mp6Msm3dVec to = mp6_se_vec(&param->pos);', set_param)
        self.assertIn('mp6_se_emitter_update(&g_sfxVoice[i], 1)', function(bridge, 'msmSysRegularProc'))
        render = function(bridge, 'mp6_msm_render')
        self.assertIn('v->posFrac += step;', render)
        self.assertIn('* v->doppler14) >> 13', render)
        for shim in ('src/null/shims_generated.c', 'src/null/shims_generated_aurora.c'):
            text = read(shim)
            for name in ('msmSeSetListener', 'msmSeUpdataListener', 'msmSeDelListener',
                         'msmSeGetEntryID', 'msmSeGetNumPlay'):
                self.assertNotIn(' ' + name + '(', text)
        # Built everywhere; no statics, so not in the savestate carve-out list.
        self.assertEqual(read('tools/build.py').count('"src/audio/msm_3d.c"'), 1)

    def test_savestate_carries_3d_state(self):
        header = read('include/mp6_savestate.h')
        self.assertIn('#define MP6_SAVESTATE_VERSION 9u', header)
        self.assertIn('Mp6SsAudioListener listener;', header)
        state = read('src/audio/msm_savestate.c')
        for needle in ('dst->emitCont = v->emitCont;', 'target->doppler14 = (uint16_t)in->doppler14;',
                       'mp6_msm3d_listener_matrix(&g_seListener);', '!mp6_ss_emitter_valid(v)',
                       '!mp6_ss_listener_valid(&in->listener)'):
            self.assertIn(needle, state)


if __name__ == '__main__':
    unittest.main()
