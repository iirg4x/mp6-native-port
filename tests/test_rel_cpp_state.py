"""C++ REL state includes header definitions and rejects hidden lifetimes."""
from pathlib import Path
from unittest.mock import patch
import re
import subprocess
import tempfile
import unittest

from tools import apply_patches, build, gen_rel_state, native_cpp_overlays

ROOT = Path(__file__).resolve().parents[1]


def variable(name, kind='int', **attributes):
    return {'kind': 'VarDecl', 'name': name, 'type': {'qualType': kind}, **attributes}


def namespace_ast(*nodes):
    return {'kind': 'TranslationUnitDecl', 'inner': [
        variable('engine_global'),
        {'kind': 'NamespaceDecl', 'name': 'mp6_rel_test', 'inner': list(nodes)},
    ]}


class RelCppState(unittest.TestCase):
    def test_generated_lifecycle_destroys_before_heap_and_can_reload(self):
        if not Path(build.ZIG).is_file():
            self.skipTest('native compiler is required')
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as temporary:
            directory = Path(temporary)
            rel = 'src/REL/framework/startup.cpp'
            source = directory / rel
            source.parent.mkdir(parents=True)
            source.write_text('''
struct MinigameCore {
    static MinigameCore *self;
    virtual ~MinigameCore() { self = nullptr; }
    virtual void finishGame() = 0;
};
MinigameCore *MinigameCore::self;
''', encoding='utf-8')
            with patch.dict(native_cpp_overlays.MODULES, {'probeDLL': ('game.cpp',)}, clear=True), \
                    patch.dict(native_cpp_overlays.FRAMEWORK, {'probeDLL': ('startup.cpp', 'state.cpp')}, clear=True):
                wrapper = Path(native_cpp_overlays.prepare_source(rel, ['-DMP6_CPP_MODULE=probe'],
                    decomp=directory, patched=directory / 'patched'))
                self.assertTrue(wrapper.is_relative_to(directory / 'cpp-rel'))
            body = wrapper.read_text(encoding='utf-8') + '''
#include <cassert>
namespace mp6_rel_probe {
int phase, loads, frees, finishes;
int constructions, destructions;
struct Sentinel {
    Sentinel *self;
    Sentinel() : self(this) { ++constructions; }
    ~Sentinel() { assert(self == this); ++destructions; }
};
MP6_REL_OBJECT(Sentinel, sentinel);
void mp6_state_framework_state_reset() { assert(phase == 0); }
void mp6_state_probeDLL_game_reset() { assert(phase == 0); }
void mp6_state_framework_state_construct() {
    assert(phase++ == 0); MP6_REL_OBJECT_CONSTRUCT(sentinel)
}
void mp6_state_probeDLL_game_construct() { assert(phase++ == 1); ++loads; }
void mp6_state_probeDLL_game_destroy() { assert(phase-- == 2); }
void mp6_state_framework_state_destroy() {
    assert(phase-- == 1); MP6_REL_OBJECT_DESTROY(sentinel)
}
void releaseHeapMemory() { assert(phase == 0); ++frees; }
struct Game : MinigameCore {
    void finishGame() override { assert(phase == 2); ++finishes; }
};
}
int main() {
    using namespace mp6_rel_probe;
    assert(constructions == 0);
    for (int visit = 0; visit != 3; ++visit) {
        mp6_probe_reset();
        MinigameCore::self = new Game;
        mp6_probe_unload();
        mp6_probe_unload(); // later REL epilog must not destroy twice
        assert(!MinigameCore::self && phase == 0);
    }
    assert(loads == 3 && frees == 3 && finishes == 3);
    assert(constructions == 3 && destructions == 3);
}
'''
            wrapper.write_text(body, encoding='utf-8')
            exe = directory / 'lifetime.exe'
            result = subprocess.run([build.ZIG, 'c++', '-std=c++14', '-I', str(ROOT / 'include'),
                                     str(wrapper), '-o', str(exe)], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(subprocess.run([str(exe)], timeout=10).returncode, 0)

    def test_explicit_objects_and_registered_singletons_are_not_byte_reset(self):
        ast = namespace_ast(
            variable('mp6_object_storage_list', 'unsigned char[32]'),
            variable('list', 'ListRoot &', init='c'),
            {'kind': 'CXXRecordDecl', 'id': 'registry', 'name': 'Mp6RelSingletonRegistry'},
            variable('head', 'Slot *', parentDeclContextId='registry'),
            {'kind': 'CXXRecordDecl', 'id': 'singleton', 'name': 'MinigameSingleton'},
            variable('self', 'Owner *', parentDeclContextId='singleton'),
            variable('counter'),
        )
        self.assertEqual(gen_rel_state._cpp_storage(ast, 'mp6_rel_test'), ([], ['counter']))

    def test_namespace_and_linkage_storage_excludes_automatic_variables(self):
        ast = namespace_ast(
            variable('from_header', init='c'),
            variable('declared_elsewhere', storageClass='extern'),
            {'kind': 'LinkageSpecDecl', 'hasBraces': True, 'inner': [variable('c_linkage_state')]},
            {'kind': 'NamespaceDecl', 'name': 'detail', 'inner': [variable('value')]},
            {'kind': 'FunctionDecl', 'inner': [variable('automatic')]},
            {'kind': 'CXXRecordDecl', 'name': 'Work',
             'inner': [{'kind': 'FieldDecl', 'name': 'member'}]},
        )
        self.assertEqual(gen_rel_state._cpp_storage(ast, 'mp6_rel_test'),
                         (['from_header'], ['c_linkage_state', 'detail::value']))

    def test_implicit_trivial_array_constructor_is_bss(self):
        ast = namespace_ast(
            {'kind': 'CXXRecordDecl', 'name': 'Work_s', 'definitionData': {'isTrivial': True}},
            {'kind': 'TypedefDecl', 'name': 'Work',
             'type': {'desugaredQualType': 'mp6_rel_test::Work_s'}},
            variable('records', 'Work[4]', init='call', inner=[
                {'kind': 'CXXConstructExpr', 'type': {'qualType': 'Work[4]'}}]),
        )
        self.assertEqual(gen_rel_state._cpp_storage(ast, 'mp6_rel_test'), ([], ['records']))

    def test_unbraced_linkage_variable_is_only_a_declaration(self):
        ast = namespace_ast(
            {'kind': 'LinkageSpecDecl', 'language': 'C', 'inner': [
                variable('foreign', mangledName='foreign')]},
            {'kind': 'LinkageSpecDecl', 'language': 'C', 'hasBraces': True,
             'inner': [variable('defined')]},
            {'kind': 'LinkageSpecDecl', 'language': 'C', 'inner': [
                variable('initialized', init='c')]},
        )
        self.assertEqual(gen_rel_state._cpp_storage(ast, 'mp6_rel_test'),
                         (['initialized'], ['defined']))

    def test_unsupported_cpp_lifetimes_fail_instead_of_disappearing(self):
        subjects = (
            (variable('object', 'Owner', init='call', inner=[
                {'kind': 'CXXConstructExpr', 'type': {'qualType': 'Owner'}}]), 'construction'),
            ({'kind': 'FunctionDecl', 'inner': [variable('once', storageClass='static')]}, 'function-scope static'),
            ({'kind': 'CXXRecordDecl', 'inner': [variable('singleton', storageClass='static')]}, 'class-scope static'),
            (variable('dynamic', init='c', inner=[{'kind': 'CallExpr'}]), 'dynamic initialization'),
        )
        for node, reason in subjects:
            with self.subTest(reason=reason), self.assertRaisesRegex(RuntimeError, reason):
                gen_rel_state._cpp_storage(namespace_ast(node), 'mp6_rel_test')



if __name__ == '__main__':
    unittest.main()
