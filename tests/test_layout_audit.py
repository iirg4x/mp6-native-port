"""Struct views and byte offsets agree with the GameCube layout natively.

tools/layout_audit.py finds partial struct copies whose opaque pads stood in
for pointer fields, and GameCube byte offsets applied to structs whose
fields moved once pointers became 8 bytes (or BOOL became 1 byte on
Android). Both corrupted memory: the battle-results sparkles overwrote the
particle renderer's display list, and E. Gadd's Garage's capsule station
wrote its shot list over the wrong board-work fields.
"""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import apply_patches  # noqa: E402
import host_cpus  # noqa: E402
import layout_audit  # noqa: E402

DUMP = '''
*** Dumping AST Record Layout
         0 | struct Owner
         0 |   s16 state
         2 |   s16 group
         4 |   s32 count
         8 |   void * anim
        16 |   void * patternCoords
        24 |   Particle * particles
        32 |   union (anonymous at owner.c:3:5)
        32 |     s32 a
           | [sizeof=40, align=8]
'''


def record(name, unit, fields):
    return {'name': name, 'size32': 0, 'size64': 0, 'fields': fields, 'units': {unit}}


class LayoutAudit(unittest.TestCase):
    def test_cpp_layouts_keep_engine_and_owning_namespace_only(self):
        layouts = {name: (1, []) for name in (
            'struct Engine', 'class mp6_rel_m622::Player', 'class mp6_rel_m654::Player',
            'class std::__1::vector<int>', 'struct std::__1::__compressed_pair<int, int>')}
        kept = layout_audit.game_layouts(layouts, ['-DMP6_CPP_MODULE=m622'])
        self.assertEqual(set(kept), {'struct Engine', 'class mp6_rel_m622::Player'})
        self.assertIs(layout_audit.game_layouts(layouts, []), layouts)
        rec = record('class mp6_rel_m622::Player', 'src/REL/framework/game_object.cpp', [])
        self.assertEqual(layout_audit.module_of(rec), 'm622')

    def test_separate_cpp_modules_are_not_alternate_views(self):
        owner = record('class mp6_rel_m622::Player', 'src/REL/m622DLL/player.cpp', [
            ('a', 'int', 0, 0), ('b', 'int', 4, 4), ('c', 'int', 8, 8),
            ('pointer', 'void *', 12, 16), ('state', 'int', 16, 24)])
        view = record('class mp6_rel_m654::Player', 'src/REL/m654DLL/player.cpp', [
            ('a', 'int', 0, 0), ('b', 'int', 4, 4), ('c', 'int', 8, 8),
            ('padding', 'u8[4]', 12, 12), ('state', 'int', 16, 16)])
        self.assertEqual(layout_audit.mismatches({'o': owner, 'v': view}), [])
        view['name'] = 'class mp6_rel_m622::PlayerView'
        self.assertEqual(len(layout_audit.mismatches({'o': owner, 'v': view})), 1)

    def test_cpp_class_byte_offset_across_reopened_namespace(self):
        if not Path(layout_audit.build.ZIG).is_file():
            self.skipTest('native compiler is required')
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as directory:
            source = Path(directory) / 'layout_probe.cpp'
            source.write_text('''
namespace mp6_rel_probe {
class Owner {
public:
    int model;
    void *backup;
    int display;
};
}

// Clang dumps each reopening of a matching namespace as a separate document.
namespace mp6_rel_probe {
int read(Owner *p) { return *reinterpret_cast<int *>(reinterpret_cast<char *>(p) + 8); }
}
''', encoding='utf-8')
            flags = ['-DMP6_CPP_MODULE=probe']
            with patch.object(layout_audit.native_cpp_overlays, 'prepare_source', return_value=str(source)), \
                    patch.object(layout_audit.build, 'resolve_source', return_value=str(source)):
                native, errors = layout_audit.dump('src/REL/probe/layout_probe.cpp', flags,
                                                  layout_audit.build.TARGET)
                self.assertEqual(errors, [])
                offsets = layout_audit.byte_offsets('src/REL/probe/layout_probe.cpp', flags)
            self.assertIn('class mp6_rel_probe::Owner', native)
            self.assertEqual([(name, offset) for _, name, offset in offsets],
                             [('class mp6_rel_probe::Owner', 8)])

    def test_parses_top_level_fields_and_anonymous_members(self):
        size, fields = layout_audit.parse_layouts(DUMP)['struct Owner']
        self.assertEqual(size, 40)
        self.assertEqual(fields[4], ('patternCoords', 'void *', 16))
        self.assertEqual(fields[6][0], '')  # the anonymous union has no name
        self.assertEqual(len(fields), 7)  # nested members are not top-level fields

    def test_pad_standing_in_for_pointers_is_reported(self):
        # The battle-results shape: same leading fields, then 8 opaque bytes
        # where the owner has two pointers, then the shared `particles`.
        unit = 'src/REL/resultDll/a.c'
        owner = record('struct Owner', unit, [
            ('state', 's16', 0, 0), ('group', 's16', 2, 2), ('count', 's32', 4, 4),
            ('anim', 'void *', 8, 8), ('patternCoords', 'void *', 12, 16), ('particles', 'P *', 16, 24)])
        view = record('struct View', unit, [
            ('state', 's16', 0, 0), ('group', 's16', 2, 2), ('count', 's32', 4, 4),
            ('settings', 'u8[8]', 8, 8), ('particles', 'P *', 16, 16)])
        found = layout_audit.mismatches({'o': owner, 'v': view})
        self.assertEqual([(f[2], f[3], f[4], f[6]) for f in found], [('particles', 16, 24, 16)])

    def test_tail_view_behind_one_long_pad_is_reported(self):
        # E. Gadd's Garage's capsule cannon: `u8 earlierState[4780]` stood
        # in for the board work's head, pointers included, and its three
        # fields are spelled differently from the owner's.
        unit = 'src/REL/w02Dll/a.c'
        owner = record('struct PositionModel', unit, [
            ('model', 's32', 0, 0), ('object', 'OMOBJ *', 4, 8), ('throwPathIndex', 'int', 4780, 4832),
            ('throwPathCount', 'int', 4784, 4836), ('throwPaths', 'ThrowPath *', 4788, 4840)])
        view = record('struct ThrowPathWork', unit, [
            ('earlierState', 'u8[4780]', 0, 0), ('pathIndex', 's32', 4780, 4780),
            ('pathCount', 's32', 4784, 4784), ('paths', 'throwpathsThrowPath *', 4788, 4792)])
        found = layout_audit.mismatches({'o': owner, 'v': view})
        self.assertEqual(sorted({f[3] for f in found}), [4780, 4784, 4788])

    def test_pad_over_plain_fields_is_not_reported(self):
        unit = 'src/REL/m600/a.c'
        owner = record('struct Owner', unit, [
            ('a', 's32', 0, 0), ('b', 's32', 4, 4), ('c', 's32', 8, 8), ('x', 'f32', 12, 12), ('y', 'f32', 16, 16)])
        view = record('struct View', unit, [
            ('a', 's32', 0, 0), ('b', 's32', 4, 4), ('c', 's32', 8, 8), ('skip', 'u8[4]', 12, 12),
            ('y', 'f32', 16, 16)])
        self.assertEqual(layout_audit.mismatches({'o': owner, 'v': view}), [])

    def test_m679_controller_and_players_are_separate_allocations(self):
        # A shared modelId and coincident scalar offsets are not an alias.
        unit = 'src/REL/m679dll/maze.c'
        # Upstream's controller is an anonymous typedef struct in maze.c.
        controller = record('struct (unnamed at C:/build/patched-src/src/REL/m679dll/maze.c:90:9)', unit, [
            ('playerIndex', 's16', 0, 0), ('modelId', 's16', 2, 2),
            ('menuIndex', 's16', 4, 4), ('padIndex', 's16', 6, 6),
            ('unk_08', 'u8[32]', 8, 8), ('player', 'MGPLAYER *', 40, 40),
            ('frame', 's16', 44, 48), ('unknownShort', 's16', 46, 50)])
        player = record('struct M679PlayerWork_s', unit, [
            ('characterNo', 's16', 0, 0), ('modelId', 's16', 2, 2),
            ('motions', 's16[4]', 4, 4), ('owner', 'M679Controller *', 28, 32),
            ('targetColumn', 's16', 44, 52), ('targetRow', 's16', 46, 54)])
        self.assertEqual(layout_audit.mismatches({'c': controller, 'p': player}), [])
        # The exemption must not hide the same suspicious shape elsewhere.
        controller['units'] = player['units'] = {'src/REL/otherDll/a.c'}
        controller['name'] = 'struct (unnamed at C:/build/patched-src/src/REL/otherDll/a.c:90:9)'
        self.assertEqual(len(layout_audit.mismatches({'c': controller, 'p': player})), 2)
        # ...nor in maze.c without the distinguishing pointer fields.
        controller['units'] = player['units'] = {unit}
        controller['name'] = 'struct (unnamed at C:/build/patched-src/src/REL/m679dll/maze.c:90:9)'
        controller['fields'] = [f if f[0] != 'player' else ('playerNo', 's32', 40, 40)
                                for f in controller['fields']]
        self.assertEqual(len(layout_audit.mismatches({'c': controller, 'p': player})), 2)

    def test_known_typed_owners_require_their_distinguishing_pointer_fields(self):
        unit = 'src/REL/m610DLL/ground_sprite.cpp'
        prefix = [('kind', 'int', 0, 0), ('priority', 'int', 4, 4), ('state', 'int', 8, 8)]
        fixtures = (
            (record('struct HsfAttribute_s', unit, [
                ('name', 'char *', 0, 0), ('animWorkP', 'void *', 4, 8),
                ('colorCombineMode', 'u8', 10, 18), ('nbtTpLvl', 'float', 20, 28),
                ('bitmap', 'HSF_BITMAP *', 124, 136)]),
             record('struct HsfMaterial_s', unit, [
                ('name', 'char *', 0, 0), ('unk_04', 'u8[4]', 4, 8),
                ('vtxMode', 'u8', 10, 14), ('hiliteScale', 'float', 20, 24),
                ('attr', 's32 *', 56, 64)])),
            (record('struct mp6_rel_m610::GroundSprite', unit, prefix + [
                ('animation', 'ANIMDATA *', 12, 16), ('radius', 'float', 36, 52),
                ('alpha', 'float', 40, 56)]),
             record('struct mp6_rel_m610::ParticleEmitterState', unit, prefix + [
                ('unk12', 'u8[4]', 12, 12), ('depth', 'float', 36, 56),
                ('xScale', 'float', 40, 60), ('hookData', 'HU3D_PARTICLE *', 44, 64)])),
        )
        for owner, other in fixtures:
            with self.subTest(owner=owner['name'], other=other['name']):
                records = {'a': owner, 'b': other}
                self.assertEqual(layout_audit.mismatches(records), [])
                other['fields'].pop()
                self.assertEqual(len(layout_audit.mismatches(records)), 2)

    def test_m620_bounds_and_actor_require_known_owner_fields(self):
        unit = 'src/REL/m620Dll/text_F180.c'
        prefix = [('registrationWords', 'u32[5]', 0, 0), ('registrationPointers', 'void *[3]', 20, 24)]
        actor = record('struct M620CollisionActor_s', unit, prefix + [
            ('collisionCallback', 'void (*)(void *, void *)', 32, 48),
            ('position', 'Vec *', 36, 56), ('offset', 'Vec *', 40, 64),
            ('collisionReferenceX', 'float', 44, 72), ('other', 's32', 52, 80)])
        settings = record('struct M620MotionSettings_s', unit, prefix + [
            ('centerX', 'float', 32, 48), ('unusedY', 'u8[4]', 36, 52),
            ('centerZ', 'float', 40, 56), ('radiusX', 'float', 44, 60),
            ('direction', 's32', 52, 68)])
        records = {'actor': actor, 'settings': settings}
        self.assertEqual(layout_audit.mismatches(records), [])
        settings['fields'].pop()
        self.assertEqual(len(layout_audit.mismatches(records)), 1)

    def test_m666_initial_and_obstacle_require_known_declarations(self):
        unit = 'src/REL/m666dll/scene.c'
        obstacle = record('struct (unnamed at C:/scratch/a/src/REL/m666dll/scene.c:73:9)', unit, [
            ('actor', 'MGACTOR *', 0, 0), ('secondaryActor', 'MGACTOR *', 4, 8),
            ('slotIndex', 's16', 22, 30), ('state', 's16', 24, 32), ('timer', 's16', 26, 34),
            ('targetPlayerIndex', 's16', 28, 36)])
        initial = record('struct (unnamed at C:/decomp/include/REL/m666dll/state.h:7:9)', unit, [
            ('shadowModelId', 's16', 0, 0), ('modelId', 's16', 2, 2), ('unused', 'u8[18]', 4, 4),
            ('night', 's16', 22, 22), ('sequenceState', 's16', 24, 24), ('timer', 's16', 26, 26),
            ('microphonePlayerWon', 's16', 28, 28)])
        records = {'obstacle': obstacle, 'initial': initial}
        self.assertEqual(layout_audit.mismatches(records), [])
        initial['name'] = initial['name'].replace('/state.h:', '/view.h:')
        self.assertEqual(len(layout_audit.mismatches(records)), 4)

    def test_gamecube_byte_offset_past_a_pointer_is_reported(self):
        unit = 'src/REL/w02Dll/a.c'
        board = record('struct Board', unit, [
            ('model', 's32', 0, 0), ('backup', 'void *', 4, 8), ('display', 's32', 8, 16)])
        found = layout_audit.moved_offsets({'b': board}, [(unit, 12, 'struct Board', 8)])
        self.assertEqual([(f[4], f[5]) for f in found], [('display', 16)])
        self.assertEqual(layout_audit.moved_offsets({'b': board}, [(unit, 12, 'struct Board', 0)]), [])

    def test_every_recovered_source_agrees_with_the_gamecube_layout(self):
        apply_patches.require_pinned_decomp()
        apply_patches.apply_all()
        jobs = max(1, min(6, host_cpus.allowed_cpu_count() // 2))
        by_target, failures, offsets = layout_audit.collect(jobs)
        self.assertEqual(failures, [], 'sources the audit could not compile go unchecked')
        # W06's former raw offsets and m674's `(u8 *)object + 372` (now
        # `&object->state.config` upstream) use typed fields: none remain.
        self.assertEqual([(rel, record, offset) for rel, _, record, offset in offsets], [])
        for target, records in by_target.items():
            with self.subTest(target=target):
                self.assertGreater(len(records), 1000)
                self.assertEqual(layout_audit.mismatches(records), [],
                                 'run tools/layout_audit.py: a struct view skips pointer fields '
                                 'with a fixed-size pad')
                self.assertEqual(layout_audit.moved_offsets(records, offsets), [],
                                 'run tools/layout_audit.py: a GameCube byte offset reaches a moved field')


if __name__ == '__main__':
    unittest.main()
