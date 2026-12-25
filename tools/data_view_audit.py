"""Find object work read through a flat GameCube-shaped view.

Recovered minigames keep each object's work behind an untyped pointer
(`OMOBJ.data`) and often read it through different types in different
functions: the owner's struct where it is created, and elsewhere a flat
view such as `s32 (*)[3]` or `float *` that only matches the GameCube
layout. Once the owner holds pointers they are 8 bytes natively, the
fields behind them move, and the flat view reads the wrong words. Trap
Ease Artist read its scores as `s32[3]` records this way, so the result
picked its winner from pointer halves.

layout_audit.py pairs two struct views of one object; this pairs every
view of one untyped field. It reads clang's AST for each recovered source,
and for every `owner->member` whose type is `void *` and is converted to a
typed pointer, it records the type, keyed by the owner: a global
(`lbl_1_bss_658[0]->data`) or a local copied from one. For flat views it
also records the elements read (`p[2]`, `*p`; a variable index or pointer
arithmetic reads "any"). Within a module, an owner is reported when

- a flat view reads an element whose GameCube offset holds a field of a
  struct view that sits elsewhere natively (any element: the struct moved
  at all), or
- two struct views put fields of one kind at one GameCube offset but at
  different native offsets.

Owners reached only through a parameter (`OMOBJ *object` in an object
callback) have no name to pair by and are not checked.

    python tools/data_view_audit.py [-j N] [only ...]

Exits 1 when it finds a clash. Run tools/apply_patches.py first.
"""
import argparse
from collections import defaultdict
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
import layout_audit  # noqa: E402

# GameCube sizes of the scalars a flat view can read.
SCALARS = {
    'signed char': 1, 'unsigned char': 1, 'char': 1, '_Bool': 1, 'bool': 1, 'short': 2, 'unsigned short': 2,
    'int': 4, 'unsigned int': 4, 'long': 4, 'unsigned long': 4, 'float': 4, 'long long': 8,
    'unsigned long long': 8, 'double': 8,
}
ANY = 'any'


def _strip(node):
    while node.get('kind') in ('ParenExpr', 'ImplicitCastExpr') and node.get('inner'):
        node = node['inner'][0]
    return node


def _typedefs(ast):
    out = {}
    for node in ast.get('inner', ()):
        if node.get('kind') == 'TypedefDecl':
            t = node.get('type', {})
            out[node['name']] = t.get('desugaredQualType', t.get('qualType', ''))
    return out


def resolve(t, typedefs):
    """A pointer type with typedefs spelled out: 'M620Work *' -> 'struct M620Work *'."""
    q = t.get('desugaredQualType', t.get('qualType', '')).replace('const ', '').replace('volatile ', '')
    m = re.fullmatch(r'(.+?) \(\*\)\[(\d+)\]', q)
    if m:
        base, suffix = m.group(1), f' (*)[{m.group(2)}]'
    elif q.endswith(' *'):
        base, suffix = q[:-2], ' *'
    else:
        return q
    for _ in range(8):
        if base not in typedefs:
            break
        base = typedefs[base].replace('const ', '').replace('volatile ', '')
    return base + suffix


def view_kind(pointer_type):
    """('record', 'struct X', 0) | ('flat', element, element size) | None."""
    q = pointer_type.strip()
    if q.endswith(' *') and q.startswith(('struct ', 'union ')) and q.count('*') == 1:
        return 'record', q[:-2], 0
    m = re.fullmatch(r'(.+?) \(\*\)\[(\d+)\]', q)
    if m and m.group(1) in SCALARS:
        return 'flat', f'{m.group(1)}[{m.group(2)}]', SCALARS[m.group(1)] * int(m.group(2))
    if q.endswith(' *') and q.count('*') == 1:
        base = q[:-2].strip()
        # Byte views are layout_audit's (constant byte offsets).
        if base in SCALARS and SCALARS[base] > 1:
            return 'flat', base, SCALARS[base]
    return None


def views(rel, flags):
    """[{'line', 'owner', 'member', 'kind', 'reads'}] in one unit; `reads`
    holds the flat view's element indices (or ANY)."""
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as temporary:
        cmd = [build.ZIG, 'cc', *build.COMMON_FLAGS, *flags, '-fsyntax-only', '-Xclang', '-ast-dump=json',
               build.resolve_source(rel)]
        cmd = build.transport_long_defines(cmd, str(Path(temporary) / 'unit.o'))
        out = subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8', errors='replace')
    if not out.stdout.lstrip().startswith('{'):
        return []
    ast = json.loads(out.stdout)
    main = os.path.basename(build.resolve_source(rel))
    typedefs = _typedefs(ast)
    # A global's uses can reference any of its redeclarations, so match by
    # name, minus anything declared inside a function.
    global_names = {node['name'] for node in ast.get('inner', ()) if node.get('kind') == 'VarDecl'}
    local_ids = set()

    def gather(value, inside):
        if isinstance(value, list):
            for child in value:
                gather(child, inside)
        elif isinstance(value, dict):
            if inside and value.get('kind') in ('VarDecl', 'ParmVarDecl'):
                local_ids.add(value['id'])
            inside = inside or value.get('kind') == 'FunctionDecl'
            for key, child in value.items():
                if key not in ('loc', 'range', 'referencedDecl') and isinstance(child, (dict, list)):
                    gather(child, inside)

    gather(ast, False)

    def global_name(ref):
        if ref.get('kind') == 'VarDecl' and ref.get('id') not in local_ids and ref.get('name') in global_names:
            return ref['name']
        return None

    found = []
    state = {'file': None, 'line': None}
    owners = {}  # local id -> owner name (`OMOBJ *object = lbl_1_bss_658[0];`)
    held = {}  # local id -> view entry (`s32 *score = object->data;`)

    def note(loc):
        for part in (loc.get('spellingLoc'), loc.get('expansionLoc')) if 'spellingLoc' in loc else (loc,):
            if part and 'offset' in part:
                state['file'] = part.get('file', state['file'])
                state['line'] = part.get('line', state['line'])

    def owner(node):
        node = _strip(node)
        if node.get('kind') == 'DeclRefExpr':
            ref = node.get('referencedDecl', {})
            return global_name(ref) or owners.get(ref.get('id'))
        if node.get('kind') == 'ArraySubscriptExpr' and len(node.get('inner', ())) == 2:
            base, index = (_strip(n) for n in node['inner'])
            if base.get('kind') == 'DeclRefExpr' and index.get('kind') == 'IntegerLiteral':
                name = global_name(base.get('referencedDecl', {}))
                return f'{name}[{index["value"]}]' if name else None
        return None

    def view_of(node):
        """The view entry a pointer expression reads through, or None."""
        while True:
            if '_view' in node:
                return node['_view']
            if node.get('kind') not in ('ParenExpr', 'ImplicitCastExpr') or not node.get('inner'):
                break
            node = node['inner'][0]
        if node.get('kind') == 'DeclRefExpr':
            return held.get(node.get('referencedDecl', {}).get('id'))
        return None

    def read(node, index):
        entry = view_of(node)
        if entry is not None and entry['kind'][0] == 'flat':
            entry['reads'].add(index)

    def visit(value):
        if isinstance(value, list):
            for child in value:
                visit(child)
            return
        if not isinstance(value, dict):
            return
        if 'offset' in value or 'spellingLoc' in value:
            note(value)
            return
        kind = value.get('kind')
        if kind == 'FunctionDecl':
            owners.clear()
            held.clear()
        if 'range' in value:
            note(value['range'].get('begin', {}))
        # Children first: a cast is tagged before its users look at it.
        for key, child in value.items():
            if key not in ('loc', 'range') and isinstance(child, (dict, list)):
                visit(child)
        if kind in ('ImplicitCastExpr', 'CStyleCastExpr') and value.get('inner') and \
                value.get('castKind') in ('BitCast', 'NoOp'):
            member = _strip(value['inner'][0])
            if member.get('kind') == 'MemberExpr' and member.get('type', {}).get(
                    'desugaredQualType', member.get('type', {}).get('qualType')) == 'void *' and member.get('inner'):
                who = owner(member['inner'][0])
                view = view_kind(resolve(value.get('type', {}), typedefs)) if who else None
                if view and (state['file'] is None or os.path.basename(state['file']) == main):
                    entry = {'line': state['line'], 'owner': who, 'member': member['name'], 'kind': view,
                             'reads': set()}
                    found.append(entry)
                    value['_view'] = entry
        elif kind == 'VarDecl' and value.get('init') and value.get('inner'):
            init = value['inner'][0]
            who = owner(init)
            if who:
                owners[value['id']] = who
            entry = view_of(init)
            if entry is not None:
                held[value['id']] = entry
        elif kind == 'BinaryOperator' and value.get('opcode') == '=' and len(value.get('inner', ())) == 2:
            lhs = _strip(value['inner'][0])
            entry = view_of(value['inner'][1])
            if entry is not None and lhs.get('kind') == 'DeclRefExpr':
                held[lhs['referencedDecl']['id']] = entry
        elif kind == 'ArraySubscriptExpr' and len(value.get('inner', ())) == 2:
            index = _strip(value['inner'][1])
            read(value['inner'][0], int(index['value']) if index.get('kind') == 'IntegerLiteral' else ANY)
        elif kind == 'UnaryOperator' and value.get('opcode') == '*' and value.get('inner'):
            read(value['inner'][0], 0)
        elif kind in ('BinaryOperator', 'CompoundAssignOperator') and value.get('opcode') in ('+', '-', '+=', '-='):
            for side in value.get('inner', ()):
                read(side, ANY)
        elif kind == 'UnaryOperator' and value.get('opcode') in ('++', '--') and value.get('inner'):
            read(value['inner'][0], ANY)

    visit(ast)
    return found


def module_of(rel):
    parts = rel.split('/')
    return parts[2] if len(parts) > 3 and parts[1] == 'REL' else rel


def moved(rec):
    return rec['size32'] != rec['size64'] or any(o32 != o64 for _, _, o32, o64 in rec['fields'])


def native_offset(rec, offset):
    """Where the byte at GameCube `offset` of the record sits natively."""
    hit = None
    for name, ftype, o32, o64 in rec['fields']:
        if o32 <= offset:
            hit = (o32, o64)
    return hit[1] + (offset - hit[0]) if hit else offset


def disagree(a, b):
    """A field of `a` and one of `b` share a GameCube offset and kind but not a native one."""
    at_b = {f[2]: f for f in b['fields'] if not layout_audit.PAD.match(f[1])}
    for f in a['fields']:
        g = at_b.get(f[2])
        if g is None or layout_audit.PAD.match(f[1]):
            continue
        if layout_audit.canonical(f[1]) == layout_audit.canonical(g[1]) and f[3] != g[3]:
            return f, g
    return None


def clashes(groups, layouts):
    """[(module, owner, member, message)] for owners seen through clashing views."""
    found = []
    for (module, who, member), seen in sorted(groups.items()):
        records = {}
        flats = []
        for rel, entry in seen:
            kind, name, size = entry['kind']
            if kind == 'record':
                rec = layouts.get((rel, name))
                if rec:
                    records.setdefault(name, (rec, rel, entry['line']))
            elif entry['reads']:
                flats.append((name, size, rel, entry))
        for name, (rec, rel, line) in records.items():
            if not moved(rec):
                continue
            for flat, size, frel, entry in flats:
                if ANY in entry['reads']:
                    bad = 'reads any element'
                else:
                    wrong = sorted(i for i in entry['reads'] if native_offset(rec, i * size) != i * size)
                    if not wrong:
                        continue
                    bad = f'reads element(s) {wrong}'
                found.append((module, who, member,
                              f'{who}->{member} is {name} ({rel}:{line}), whose native layout differs, '
                              f'and {flat} ({frel}:{entry["line"]}) that {bad}'))
        names = sorted(records)
        for i, a in enumerate(names):
            for b in names[i + 1:]:
                clash = disagree(records[a][0], records[b][0])
                if clash:
                    f, g = clash
                    found.append((module, who, member,
                                  f'{who}->{member} is {a} ({records[a][1]}:{records[a][2]}) and {b} '
                                  f'({records[b][1]}:{records[b][2]}): `{f[0]}`/`{g[0]}` share GameCube '
                                  f'offset {f[2]} but sit at {f[3]}/{g[3]} natively'))
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('-j', type=int, default=4)
    parser.add_argument('only', nargs='*', help='limit to sources whose path contains one of these')
    args = parser.parse_args()
    units = [u for u in layout_audit.sources() if not args.only or any(o in u[0] for o in args.only)]
    units = [u for u in units if '->' in Path(build.resolve_source(u[0])).read_text(
        encoding='utf-8', errors='replace')]

    def scan(unit):
        rel, flags = unit
        found = views(rel, flags)
        layouts = {}
        if any(e['kind'][0] == 'record' for e in found):
            l32, _ = layout_audit.dump(rel, flags, layout_audit.TARGET_32)
            l64, _ = layout_audit.dump(rel, flags, build.TARGET)
            for name, (size32, f32) in l32.items():
                if name in l64 and [f[:2] for f in f32] == [f[:2] for f in l64[name][1]]:
                    layouts[(rel, name)] = {'size32': size32, 'size64': l64[name][0], 'fields': [
                        (n, t, o32, o64) for (n, t, o32), (_, _, o64) in zip(f32, l64[name][1])]}
        return rel, found, layouts

    groups = defaultdict(list)
    layouts = {}
    with ThreadPoolExecutor(args.j) as pool:
        for rel, found, unit_layouts in pool.map(scan, units):
            layouts.update(unit_layouts)
            for entry in found:
                groups[(module_of(rel), entry['owner'], entry['member'])].append((rel, entry))
    found = clashes(groups, layouts)
    for module, who, member, message in found:
        print(f'{module}: {message}')
    print(f'{len(units)} unit(s), {len(groups)} untyped owner(s), {len(found)} clash(es)')
    return 1 if found else 0


if __name__ == '__main__':
    raise SystemExit(main())
