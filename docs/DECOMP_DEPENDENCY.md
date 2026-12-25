# Decomp Dependency

The Mario Party 6 decompilation, `main` of
[`iirg4x/marioparty6`](https://github.com/iirg4x/marioparty6), is the source of
truth for all recovered game code. The port consumes it read-only: port
changes live in `compat/decomp/` patches and `src/`, never in the decomp.

## How it's consumed

Setup creates a clean, detached checkout in the ignored `build/deps/marioparty6`.
Compilation and patch application read it without modifying it.
`MP6_DECOMP_DIR` selects another clean checkout at the same pin; relative
overrides resolve from the port root. No game assets come with the dependency.

## Currently tracking

```
bcf252e5b8976d93fcff98146015b995bd816502
```

This must match:

```sh
git -C build/deps/marioparty6 rev-parse HEAD
```

The setup tool reads this value, so the pin and the patch queue must change
together. Source completion upstream does not mean a module runs natively:
`src/os/dll_bridge.c` registers what does.

## Rules for recovered code

- Upstream owns recovered gameplay and its typed data. Port fixes stay
  port-side and do not change game behaviour.
- Struct layouts must agree with the GameCube wherever code views one object
  through two definitions or by byte offset. `tools/layout_audit.py` checks a
  GameCube-like 32-bit layout against both native layouts (Windows, and
  Android, where `BOOL` is one byte); `tests/test_layout_audit.py` keeps it at
  zero. Size skipped spans with `offsetof` and reach fields by name.
- `tools/native_overlays.py` lists the recovered overlays the build compiles
  and owns their REL-local symbol names. The lists are explicit and lazy:
  importing build tooling needs no decomp checkout or disc.
- A native overlay stays linked between visits, so each source's mutable
  data/BSS is reset on re-entry through `include/mp6_rel_state.h`. The lists
  are port code in `src/rel_state/<decomp path with / as __>.inc`, appended to the generated
  source by `tools/apply_patches.py`. `tools/gen_rel_state.py MODULE` writes
  them for a new module; `--check` (run by `tests/test_rel_state_lists.py`)
  fails when a list no longer matches the source.
- Cross-unit declarations must match their definitions: no implicit `int`
  prototypes, no `void` helpers whose callers read the PowerPC return
  register, pointer-wide (`intptr_t`) hook parameters, and no fixed PPC byte
  counts for records that hold pointers.
- The DLL bridge registers lifecycles; it does not implement gameplay or
  rendering. Every overlay the game calls is native; none is stubbed.

## Updating the pin

1. Check out the new revision as a clean worktree of `build/deps/marioparty6`.
2. Rebase the `compat/decomp/` patches onto it (`tools/apply_patches.py` reports
   hunks that no longer apply).
3. Add new modules to the inventories, generate their reset lists, register
   them in `dll_bridge.c` and update the module counts in the tests.
4. Run the layout audit and the test suite, build every platform, then update
   the pin above.
