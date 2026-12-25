"""Soft reset (game/sreset.c) and the SE table pointer selmenu's sound test reads.

The monitor thread HuDvdErrDispInit starts never runs in the port (OS threads
are not real), so the patch runs its loop body from the pre-retrace callback,
and OSResetSystem reboots the game from the power-on image (src/os/savestate.c).
In-game check: MP6_BOOT_TO=mdsel MP6_TICK_HZ=60 MP6_POWER_ON_PATH=<file> with a
script holding start+x+b for 31+ ticks logs "[RESET] rebooted from the power-on
image" and reaches mdseldll again."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding='utf-8')


class SoftReset(unittest.TestCase):
    def test_monitor_runs_each_retrace(self):
        patch = read('compat/decomp/src__game__sreset.c.patch')
        self.assertIn('-\tOSWakeupThread(&ToeMessageQueue.queueSend);', patch)
        self.assertIn('+\tToeThreadStep();', patch)
        self.assertIn('-        OSCreateThread(&ToeThread, ToeThreadFunc', patch)
        self.assertIn('-\t\tOSSleepThread(&ToeMessageQueue.queueSend);', patch)
        self.assertIn('+static BOOL ToeResetPending = FALSE;', patch)
        self.assertIn('+\tmp6_power_on_note_main_loop();', patch)

    def test_reset_reboots_from_the_power_on_image(self):
        shims = read('src/null/shims_manual.c')
        self.assertIn('void OSResetSystem(int reset, u32 resetCode, BOOL forceMenu)', shims)
        self.assertIn('mp6_savestate_request_reset(forceMenu ? 1 : 0);', shims)
        state = read('src/os/savestate.c')
        for needle in ('static int mp6_power_on_service(void)', 'r = mp6_savestate_restore(g_powerOnPath);',
                       'g_restoreKeepsScript = 1;', 'r = mp6_savestate_capture(g_powerOnPath);',
                       '"MP6_POWER_ON_PATH"', 'mp6_launcher_is_automation()',
                       'if (mp6_power_on_service()) {'):
            self.assertIn(needle, state)
        # The service sits in savestate.c, whose statics are carved out of
        # captures: the restore must not rewind the image's own bookkeeping.
        self.assertIn('"src/os/savestate.c"', read('tools/build.py'))

    def test_se_table_pointer(self):
        bridge = read('src/audio/msm_bridge.c')
        self.assertIn('MSM_SE *msmSeGetIndexPtr(s32 seId)', bridge)
        self.assertIn('return &g_seDefs[seId];', bridge)
        self.assertIn('typedef MSM_SE MsmSeDef;', read('src/audio/msm_internal.h'))
        bank = read('src/audio/msm_bank.c')
        for field in ('pitchBend', 'span', 'reverb', 'chorus', 'emitterF', 'emiComp'):
            self.assertIn(f'g_seDefs[i].{field} =', bank)

    def test_no_weak_stand_ins_left(self):
        for shim in ('src/null/shims_generated.c', 'src/null/shims_generated_aurora.c'):
            text = read(shim)
            self.assertNotIn(' OSResetSystem(', text)
            self.assertNotIn(' msmSeGetIndexPtr(', text)


if __name__ == '__main__':
    unittest.main()
