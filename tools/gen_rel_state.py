"""Derive REL state-reset lists from the compiler's view of each source.

A native overlay stays linked between visits, so every recovered REL source
lists its mutable file-scope data and BSS for MP6_REL_RESET_DEFINE
(include/mp6_rel_state.h). Writing those lists by hand misses variables.
This reads the variables from clang's AST instead (via zig cc, with the
same flags the build uses):

    python tools/gen_rel_state.py --check
        Compare every existing list with the AST and report differences.
    python tools/gen_rel_state.py MODULE [--entry UNIT]
        Write src/rel_state/<path with / as __>.inc for each unit of MODULE (a directory
        under src/REL listed in a native inventory) that has mutable storage
        and no list yet, plus the module's mp6_<module>_reset aggregate in
        UNIT (default: the first unit with storage).

A variable is data when it has an initializer and BSS otherwise. Variables
whose own type is const are skipped; extern declarations without an
initializer are not definitions. Run tools/apply_patches.py first.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import build  # noqa: E402
import native_cpp_overlays  # noqa: E402

MARKER = '#include "mp6_rel_state.h"'
REL_STATE = ROOT / 'src' / 'rel_state'
LIST_RE = re.compile(r'#define (MP6_\w+)_(BSS|DATA)\(X\)((?:[^\n]*\\\n)*[^\n]*)')
ALIAS_RE = re.compile(r'-D([A-Za-z_]\w*)=([A-Za-z_]\w*)\Z')


def inc_path(rel):
    return REL_STATE / (rel.replace('/', '__') + '.inc')


def _locations(value):
    """Every source location in the JSON dump, in document order. Clang names
    a file only when it differs from the previously printed location, so the
    file of any one location depends on all locations printed before it."""
    if isinstance(value, dict):
        if 'offset' in value:
            yield value
        for key, child in value.items():
            if key != 'includedFrom':
                yield from _locations(child)
    elif isinstance(value, list):
        for child in value:
            yield from _locations(child)


def _decl_file(node, current):
    """(file of the declaration's own location, file after the whole node)."""
    # 'loc' is the first key holding locations; for a macro it is printed as
    # spellingLoc then expansionLoc, and the expansion is where it is declared.
    for part in _locations(node.get('loc', {})):
        current = part.get('file', current)
    here = current
    for key, value in node.items():
        if key != 'loc':
            for part in _locations(value):
                current = part.get('file', current)
    return here, current


def _own_type_is_const(qual_type):
    base = re.sub(r'(\[[^\]]*\])+$', '', qual_type).strip()
    if '(' in base:  # pointer to function, or array of them
        return re.search(r'\*\s*const\b', base) is not None
    if '*' in base:  # only a const after the last '*' qualifies the pointer itself
        return re.search(r'\bconst\b', base.rsplit('*', 1)[1]) is not None
    return re.search(r'\bconst\b', base) is not None


def compiler_storage(rel, flags):
    """(data, bss) names of the mutable file-scope variables in the source
    without its reset block, in declaration order, spelled as in the source."""
    text = Path(build.resolve_source(rel)).read_text(encoding='utf-8')
    at = text.find(MARKER)
    if at >= 0:
        text = text[:at]
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as temporary:
        source = Path(temporary) / Path(rel).name
        source.write_text(text, encoding='utf-8')
        cpp_owner = native_cpp_overlays.owner(flags)
        if cpp_owner:
            wrapper = Path(native_cpp_overlays.prepare_source(rel, flags, output=temporary))
            wrapped = wrapper.read_text(encoding='utf-8')
            original = Path(build.resolve_source(rel)).resolve().as_posix()
            wrapped = wrapped.replace(f'#include "{original}"',
                                      f'#include "{source.resolve().as_posix()}"')
            # The source above deliberately omits the generated reset; so does
            # its C ABI export. The real compile retains both.
            wrapped = re.sub(r'^extern "C" void mp6_\w+_reset\(void\).*\n', '', wrapped, flags=re.M)
            wrapper.write_text(wrapped, encoding='utf-8')
            subject = wrapper
            compiler = 'c++'
            base_flags = build.rel_cpp_flags(build.COMMON_FLAGS)
        else:
            subject = source
            compiler = 'cc'
            base_flags = build.COMMON_FLAGS
        cmd = [build.ZIG, compiler, *base_flags, *flags,
               '-I', str(Path(build.PATCHED_SRC_DIR) / Path(rel).parent),
               '-I', str(Path(build.DECOMP) / Path(rel).parent),
               '-fsyntax-only', '-Xclang', '-ast-dump=json', str(subject)]
        cmd = build.transport_long_defines(cmd, str(Path(temporary) / 'unit.o'))
        if cpp_owner:
            # Do not materialize libc++'s complete AST for each overlay unit.
            # A single wrapper namespace contains all storage we own.
            cmd += ['-Xclang', '-ast-dump-filter=mp6_rel_' + cpp_owner]
        out = subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8', errors='replace')
    # zig cc exits non-zero after a dump (no object written); judge by output.
    if not out.stdout.lstrip().startswith('{'):
        raise RuntimeError(f'{rel}: clang AST dump failed\n{out.stderr[-2000:]}')
    renamed = {m.group(2): m.group(1) for m in map(ALIAS_RE.match, flags) if m}
    if cpp_owner:
        # clang can emit a useful-looking partial AST after a language error.
        # Never write a reset list from that incomplete view.
        errors = [line for line in out.stderr.splitlines()
                  if re.search(r'\berror:', line) and not line.endswith('error: FileNotFound')]
        if errors:
            raise RuntimeError(f'{rel}: C++ AST contains errors\n' + '\n'.join(errors))
        namespace = 'mp6_rel_' + cpp_owner
        ast = native_cpp_overlays.namespace_ast(out.stdout, namespace)
        return _cpp_storage(ast, namespace, renamed, cpp_objects(rel))
    ast = json.loads(out.stdout)
    data, bss, seen = [], [], set()
    current = None
    for node in ast.get('inner', ()):
        here, current = _decl_file(node, current)
        # A shared implementation header can own REL-local definitions too.
        # Namespaced definitions belong to this TU; engine header commons do
        # not. Extern declarations are still excluded below.
        if (node.get('kind') != 'VarDecl' or here is None or
                (Path(here).name != source.name and node.get('name') not in renamed)):
            continue
        has_init = 'init' in node
        if node.get('storageClass') == 'extern' and not has_init:
            continue
        if _own_type_is_const(node.get('type', {}).get('qualType', '')):
            continue
        name = renamed.get(node['name'], node['name'])
        if name in seen:
            # A tentative definition can precede the initialized one; the
            # variable is data then, or a reset would zero its initializer.
            if has_init and name in bss:
                bss.remove(name)
                data.append(name)
            continue
        seen.add(name)
        (data if has_init else bss).append(name)
    return data, bss


def _cpp_storage(ast, namespace, renamed=None, expected_objects=None):
    """Mutable storage owned by a wrapped C++ TU, including its REL headers.

    SDK/host headers live outside this namespace. Walk linkage and namespace
    blocks but never confuse instance fields or automatic variables with REL
    storage. Until a source supplies explicit lifetime hooks, fail closed on
    objects requiring construction and statics inaccessible to the reset list.
    """
    renamed = renamed or {}
    data, bss, seen, problems = [], [], set(), []
    trivial_records = set()
    type_aliases = {}
    managed_objects = set()
    contexts = {}

    def records(node, qualifiers=()):
        kind, name = node.get('kind'), node.get('name')
        if kind in {'CXXRecordDecl', 'ClassTemplateSpecializationDecl'} and name and node.get('id'):
            contexts[node.get('id')] = name
        if kind == 'VarDecl' and name and name.startswith('mp6_object_storage_'):
            managed_objects.add(name.removeprefix('mp6_object_storage_'))
        nested = qualifiers
        if kind in {'NamespaceDecl', 'CXXRecordDecl'} and name:
            nested += (name,)
        if kind == 'CXXRecordDecl' and node.get('definitionData', {}).get('isTrivial'):
            trivial_records.add('::'.join(nested))
        if kind in {'TypedefDecl', 'TypeAliasDecl'} and name:
            spelling = node.get('type', {})
            type_aliases['::'.join((*qualifiers, name))] = spelling.get('desugaredQualType', spelling.get('qualType', ''))
        for child in node.get('inner', ()):
            records(child, nested)

    records(ast)
    if expected_objects is not None:
        actual_objects = {renamed.get(name, name) for name in managed_objects}
        if actual_objects != set(expected_objects):
            raise RuntimeError(f'{namespace}: explicit object lifetime inventory differs: '
                               f'expected {sorted(expected_objects)}, found {sorted(actual_objects)}')

    def contains(node, kinds):
        return node.get('kind') in kinds or any(contains(n, kinds) for n in node.get('inner', ()))

    def nontrivial_construction(node, qualifiers=()):
        if node.get('kind') in {'CXXConstructExpr', 'CXXTemporaryObjectExpr'}:
            spelling = node.get('type', {})
            name = spelling.get('desugaredQualType', spelling.get('qualType', ''))
            name = re.sub(r'(\[[^\]]*\])+$', '', name).removeprefix('const ').strip()
            candidates = {name, '::'.join((namespace, *qualifiers, name)), namespace + '::' + name}
            candidates.update(type_aliases[candidate] for candidate in tuple(candidates) if candidate in type_aliases)
            if not candidates.intersection(trivial_records):
                return True
        return any(nontrivial_construction(child, qualifiers) for child in node.get('inner', ()))

    def inspect(node, qualifiers=(), scope='namespace'):
        kind = node.get('kind')
        raw_name = node.get('name', '')
        if (scope == 'namespace' and kind in {'VarDecl', 'FunctionDecl'}
                and raw_name and node.get('mangledName') == raw_name
                and node.get('storageClass') != 'static'
                and (kind == 'VarDecl' and (node.get('storageClass') != 'extern' or 'init' in node)
                     or kind == 'FunctionDecl' and any(c.get('kind') == 'CompoundStmt' for c in node.get('inner', ())))
                and namespace.removeprefix('mp6_rel_') + '_' not in raw_name):
            problems.append(f'{raw_name}: exported C symbol needs a module alias or C++ linkage')
        # These helpers have constant-initialized storage and an explicit
        # registry reset on unload; never snapshot their live linked list.
        if node.get('name', '').startswith(('Mp6RelSingleton', 'mp6_rel_register_singleton')):
            return
        if kind == 'VarDecl':
            raw_name = node.get('name', '')
            context = contexts.get(node.get('parentDeclContextId'), '')
            if context in {'MinigameSingleton', 'Mp6RelSingletonRegistry'}:
                return
            if context:
                problems.append(f'{context}::{raw_name}: class-scope static requires an explicit lifetime/reset hook')
                return
            if raw_name.startswith('mp6_object_storage_') or raw_name in managed_objects:
                return  # placement construction/destruction owns this storage
            if raw_name == 'self' and 'MinigameSingleton' in node.get('mangledName', ''):
                return  # MinigameSingleton registers every instantiated slot
        if kind in {'ClassTemplateDecl', 'ClassTemplateSpecializationDecl'} and node.get('name') == 'MinigameSingleton':
            return
        if kind == 'NamespaceDecl':
            name = node.get('name')
            nested = qualifiers + ((name,) if name else ())
            for child in node.get('inner', ()):
                inspect(child, nested, scope)
            return
        if kind == 'LinkageSpecDecl':
            for child in node.get('inner', ()):
                # `extern "C" int value;` is only a declaration. Clang's JSON
                # omits storageClass here, unlike `extern int value;` inside
                # a braced linkage block. An initializer still defines it.
                if (not node.get('hasBraces') and child.get('kind') == 'VarDecl'
                        and 'init' not in child):
                    continue
                inspect(child, qualifiers, scope)
            return
        if kind == 'VarDecl':
            has_init = 'init' in node
            storage = node.get('storageClass')
            if storage == 'extern' and not has_init:
                return
            qual_type = node.get('type', {}).get('qualType', '')
            name = renamed.get(node.get('name'), node.get('name', '<unnamed>'))
            name = '::'.join((*qualifiers, name))
            constructs = nontrivial_construction(node, qualifiers)
            initializer = node.get('inner', ())
            if (not constructs and node.get('init') == 'call' and len(initializer) == 1
                    and initializer[0].get('kind') == 'CXXConstructExpr'
                    and not initializer[0].get('inner')):
                # Clang spells implicit default initialization of a POD record
                # as a constructor call, even though its storage is plain BSS.
                has_init = False
            dynamic = has_init and contains(node, {'CallExpr', 'CXXMemberCallExpr', 'CXXNewExpr'})
            if scope != 'namespace':
                if storage == 'static' and (constructs or dynamic or not _own_type_is_const(qual_type)):
                    problems.append(f'{name}: {scope}-scope static requires an explicit lifetime/reset hook')
                return
            if constructs:
                problems.append(f'{name}: C++ construction requires an explicit lifetime hook')
                return
            if dynamic:
                problems.append(f'{name}: dynamic initialization requires an explicit lifetime hook')
                return
            if _own_type_is_const(qual_type):
                return
            if name in seen:
                if has_init and name in bss:
                    bss.remove(name)
                    data.append(name)
                return
            seen.add(name)
            (data if has_init else bss).append(name)
            return
        nested_scope = ('class' if kind in {'CXXRecordDecl', 'ClassTemplateDecl', 'ClassTemplateSpecializationDecl'}
                        else 'function' if kind in {'FunctionDecl', 'CXXMethodDecl', 'CXXConstructorDecl', 'CXXDestructorDecl'}
                        else scope)
        for child in node.get('inner', ()):
            inspect(child, qualifiers, nested_scope)

    found = False
    for node in ast.get('inner', ()):
        if node.get('kind') == 'NamespaceDecl' and node.get('name') == namespace:
            found = True
            for child in node.get('inner', ()):
                inspect(child)
    if not found:
        raise RuntimeError(f'{namespace}: C++ wrapper namespace missing from AST')
    if problems:
        raise RuntimeError('\n'.join(dict.fromkeys(problems)))
    return data, bss


def written_lists(rel):
    """{owner prefix: {'BSS': [...], 'DATA': [...]}} as the build compiles them."""
    text = Path(build.resolve_source(rel)).read_text(encoding='utf-8')
    out = {}
    for m in LIST_RE.finditer(text):
        out.setdefault(m.group(1), {'BSS': [], 'DATA': []})[m.group(2)] = re.findall(r'X\(([\w.:]+)\)', m.group(3))
    return out


def rel_sources():
    return dict(build.native_rel_sources())


def differences(jobs):
    """(sources checked, ['<rel> data|bss: missing [...] extra [...]', ...])."""
    sources = rel_sources()
    owned = [rel for rel in sources if rel.startswith('src/REL/') and inc_path(rel).exists()]
    with ThreadPoolExecutor(jobs) as pool:
        derived = dict(zip(owned, pool.map(lambda rel: compiler_storage(rel, sources[rel]), owned)))
    problems = []
    for rel, flags in sources.items():
        if native_cpp_overlays.owner(flags) and not rel.endswith('/startup.cpp') and not inc_path(rel).exists():
            problems.append(f'{rel}: missing C++ state/lifetime list')
    for rel in owned:
        data, bss = derived[rel]
        lists = written_lists(rel)
        listed_data = {n for v in lists.values() for n in v['DATA']}
        listed_bss = {n for v in lists.values() for n in v['BSS']}
        for kind, listed, actual in (('data', listed_data, set(data)), ('bss', listed_bss, set(bss))):
            if listed != actual:
                problems.append(f'{rel} {kind}: missing {sorted(actual - listed)} extra {sorted(listed - actual)}')
        if native_cpp_overlays.owner(sources[rel]):
            expected = cpp_objects(rel)
            text = inc_path(rel).read_text(encoding='utf-8')
            for hook, wanted in (('CONSTRUCT', expected), ('DESTROY', list(reversed(expected)))):
                actual = re.findall(r'MP6_REL_OBJECT_' + hook + r'\((\w+)\)', text)
                if actual != wanted:
                    problems.append(f'{rel} {hook}: expected {wanted}, found {actual}')
    return len(owned), problems


def check(jobs):
    checked, problems = differences(jobs)
    for problem in problems:
        print(problem)
    print(f'{checked} source(s) checked, {len(problems)} difference(s)')
    return 1 if problems else 0


def write_module(module, entry, jobs):
    if module in native_cpp_overlays.FRAMEWORK:
        return write_cpp_module(module)
    sources = rel_sources()
    units = [rel for rel in sources if rel.startswith(f'src/REL/{module}/')]
    if not units:
        raise SystemExit(f'{module}: not in a native REL inventory (tools/build.py native_rel_sources)')
    with ThreadPoolExecutor(jobs) as pool:
        derived = dict(zip(units, pool.map(lambda rel: compiler_storage(rel, sources[rel]), units)))
    prefix = module.lower().removesuffix('dll')
    stateful = [rel for rel in units if any(derived[rel])]
    if not stateful:
        print(f'{module}: no mutable file-scope storage')
        return 0
    if entry:
        matches = [rel for rel in units if Path(rel).name == entry or Path(rel).stem == entry]
        if len(matches) != 1:
            raise SystemExit(f'{module}/{entry}: expected one source unit, found {len(matches)}')
        entry_rel = matches[0]
    else:
        entry_rel = stateful[0]
    if entry_rel not in stateful:
        raise SystemExit(f'{entry_rel}: not a unit with mutable storage')
    aggregate_exists = any(f'void mp6_{prefix}_reset(void)' in inc_path(rel).read_text(encoding='utf-8')
                           for rel in units if inc_path(rel).exists())
    for rel in stateful:
        target = inc_path(rel)
        unit = Path(rel).stem
        if target.exists() or written_lists(rel):
            print(f'{rel}: already has a list (see --check)')
            continue
        data, bss = derived[rel]
        macro = f'MP6_{prefix.upper()}_{unit.upper()}'

        def listing(kind, names):
            if not names:
                return f'#define {macro}_{kind}(X)\n'
            return f'#define {macro}_{kind}(X) \\\n' + ' \\\n'.join(f'    X({n})' for n in names) + '\n'
        text = (MARKER + '\n' + listing('BSS', bss) + listing('DATA', data)
                + f'MP6_REL_RESET_DEFINE(mp6_{prefix}_{unit}_reset, {macro}_BSS, {macro}_DATA)\n')
        if rel == entry_rel and not aggregate_exists:
            others = [Path(r).stem for r in stateful if r != rel]
            text += '\n' + ''.join(f'void mp6_{prefix}_{o}_reset(void);\n' for o in others)
            text += (f'void mp6_{prefix}_reset(void)\n{{\n'
                     + ''.join(f'    mp6_{prefix}_{u}_reset();\n' for u in [unit] + others) + '}\n')
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding='utf-8', newline='\n')
        print(f'wrote {target.relative_to(ROOT).as_posix()} ({len(data)} data, {len(bss)} bss)')
    print(f'Call mp6_{prefix}_reset from the module\'s ctor list in src/os/dll_bridge.c, '
          'then rerun tools/apply_patches.py.')
    return 0


def cpp_objects(rel):
    text = Path(build.resolve_source(rel)).read_text(encoding='utf-8')
    return re.findall(r'MP6_REL_OBJECT(?:_INIT)?\([^,\n]+,\s*(\w+)\b', text)


def cpp_state_name(rel):
    return 'mp6_state_' + Path(rel).parts[2] + '_' + Path(rel).stem


def write_cpp_module(module):
    """Lists shared by each framework copy, plus explicit C++ lifetime hooks.

    Process one AST at a time: libc++ template instantiations can be large.
    Every configured unit gets hooks, including stateless ones, so startup's
    inventory is complete and newly introduced state cannot silently escape.
    """
    wanted = native_cpp_overlays.prefix(module)
    for rel, flags in native_cpp_overlays.sources(build.DECOMP):
        if native_cpp_overlays.owner(flags) != wanted or rel.endswith('/startup.cpp'):
            continue
        data, bss = compiler_storage(rel, flags)
        objects = cpp_objects(rel)
        name = cpp_state_name(rel)
        macro = name.upper()
        def listing(kind, names):
            return f'#define {macro}_{kind}(X)' + ''.join(' \\\n    X(' + n + ')' for n in names) + '\n'
        text = (MARKER + '\n' + listing('BSS', bss) + listing('DATA', data)
                + f'MP6_REL_RESET_DEFINE({name}_reset, {macro}_BSS, {macro}_DATA)\n'
                + f'void {name}_construct() {{\n'
                + ''.join(f'    MP6_REL_OBJECT_CONSTRUCT({n})\n' for n in objects) + '}\n'
                + f'void {name}_destroy() {{\n'
                + ''.join(f'    MP6_REL_OBJECT_DESTROY({n})\n' for n in reversed(objects)) + '}\n')
        inc_path(rel).write_text(text, encoding='utf-8', newline='\n')
        print(f'{rel}: {len(data)} data, {len(bss)} bss, {len(objects)} objects', flush=True)
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('module', nargs='?')
    parser.add_argument('--entry')
    parser.add_argument('--check', action='store_true')
    # Each dump is tens of MB of JSON; keep the default modest.
    parser.add_argument('-j', type=int, default=min(4, os.cpu_count() or 1))
    args = parser.parse_args()
    if args.check:
        return check(args.j)
    if not args.module:
        parser.error('give a MODULE or --check')
    return write_module(args.module, args.entry, args.j)


if __name__ == '__main__':
    raise SystemExit(main())
