"""Object work is not read through flat GameCube-shaped views natively.

tools/data_view_audit.py pairs the types an untyped field (`OMOBJ.data`)
is read through. Trap Ease Artist kept its scores in a struct holding score
pointers and read them back as `s32[3]` records, so natively the result
picked its winner from pointer halves.
"""
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import data_view_audit  # noqa: E402

UNIT = 'src/REL/m620Dll/a.c'
OTHER = 'src/REL/m620Dll/b.c'
# u32 state; then four { s32 value; s16 box; u16 pad; MGSCORE *score; }
BOARD = {'size32': 52, 'size64': 72, 'fields': [
    ('state', 'u32', 0, 0), ('entries', 'M620ScoreEntry[4]', 4, 8)]}


def entry(kind, reads=(), line=1):
    return {'line': line, 'owner': 'g', 'member': 'data', 'kind': kind, 'reads': set(reads)}


class DataViewAudit(unittest.TestCase):
    def test_view_kinds(self):
        self.assertEqual(data_view_audit.view_kind('struct Work *'), ('record', 'struct Work', 0))
        self.assertEqual(data_view_audit.view_kind('int (*)[3]'), ('flat', 'int[3]', 12))
        self.assertEqual(data_view_audit.view_kind('float *'), ('flat', 'float', 4))
        self.assertIsNone(data_view_audit.view_kind('unsigned char *'))  # byte views: layout_audit
        self.assertIsNone(data_view_audit.view_kind('struct Work **'))

    def test_typedefs_are_spelled_out(self):
        typedefs = {'M620Work': 'struct M620Work', 's32': 'int'}
        self.assertEqual(data_view_audit.resolve({'qualType': 'M620Work *'}, typedefs), 'struct M620Work *')
        self.assertEqual(data_view_audit.resolve({'qualType': 's32 (*)[3]'}, typedefs), 'int (*)[3]')

    def test_trap_ease_artist_scores_are_reported(self):
        # scores[player][1] with a variable player: any 12-byte record.
        groups = {('m620Dll', 'g', 'data'): [
            (UNIT, entry(('record', 'struct Board', 0))), (OTHER, entry(('flat', 'int[3]', 12), ['any']))]}
        found = data_view_audit.clashes(groups, {(UNIT, 'struct Board'): BOARD})
        self.assertEqual(len(found), 1)
        self.assertIn('int[3]', found[0][3])

    def test_flat_read_of_an_unmoved_field_is_fine(self):
        # `s32 *state = obj->data; if (*state == 0)`: offset 0 did not move.
        groups = {('m620Dll', 'g', 'data'): [
            (UNIT, entry(('record', 'struct Board', 0))), (OTHER, entry(('flat', 'int', 4), [0]))]}
        self.assertEqual(data_view_audit.clashes(groups, {(UNIT, 'struct Board'): BOARD}), [])
        groups[('m620Dll', 'g', 'data')][1] = (OTHER, entry(('flat', 'int', 4), [1]))
        self.assertEqual(len(data_view_audit.clashes(groups, {(UNIT, 'struct Board'): BOARD})), 1)

    def test_two_records_disagreeing_natively_are_reported(self):
        view = {'size32': 52, 'size64': 52, 'fields': [('state', 's32', 0, 0), ('first', 's32', 4, 4)]}
        groups = {('m620Dll', 'g', 'data'): [
            (UNIT, entry(('record', 'struct A', 0))), (UNIT, entry(('record', 'struct B', 0)))]}
        other = {'size32': 52, 'size64': 72, 'fields': [('state', 's32', 0, 0), ('value', 's32', 4, 8)]}
        found = data_view_audit.clashes(groups, {(UNIT, 'struct A'): view, (UNIT, 'struct B'): other})
        self.assertEqual(len(found), 1)


if __name__ == '__main__':
    unittest.main()
