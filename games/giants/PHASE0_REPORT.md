# Phase 0 report: Skylanders: Giants (SKYP52, Rev 0)

## Disc
- Game ID `SKYP52` (Europe), disc 0, revision 0, title "Skylanders Giants" (as written in the disc header). User's image: `skylandersgiants.wbfs`.
- `game/sys/` extracted with `dtk vfs cp` (boot.bin, bi2.bin, apploader.img, fst.bin, main.dol).
- Files: `character/`, `hbm/`, `item/`, `level/`, `misc/`, `movies/`, `outfit/`, `permanent/`, banner/icon. Same layout as
  Spyro's Adventure (Alchemy engine data), plus `outfit/`.
- **No REL modules**: all code is in `sys/main.dol` (5.42 MiB, SHA-1 `94eae4377bda1539c669fceb12761869f8d2c6fe`).

## main.dol layout (very close to SSA)
| Section | Address | Size |
|---|---|---|
| .init | 0x80004000 | 0x2734 (identical to SSA; entry `__start` 0x80006310) |
| .text | 0x80006920 | 0x403E00 |
| .text2 | 0x804BB140 | 0xA6920 (vtable / callback targets, as in SSA: the recompiler's own finder covers it) |
| .rodata / .data / .sdata / .sdata2 | 0x8040A740… | |
| .bss / .sbss | 0x80582A80… | |

dtk analysis: 19,458 functions, 33,038 symbols (`analysis/symbols.txt`, `splits.txt`, config hash set).

## Names carried over from Spyro's Adventure
302 named SSA functions matched uniquely by masked instruction bodies (same RVL SDK build).
- Small ones were placed by the SSA neighbour offset and confirmed by identical bytes: OSGetCurrentContext, KPADRead, WPADRegisterAllocator, WPADGetStatus.
- SCGetAspectRatio was located via SCGetLanguage.
- All functions the runtime overrides are located (`recomp/names.txt`); `recomp/overrides.txt` is unchanged (same names).
- Runtime data symbols named by dtk: InterruptHandlerTable 0x80659CB8, RunQueueBits 0x80659CE8.

## Hooks (`recomp/hooks.txt`)
- Idle: SelectThread 0x8036EF60 + 0x150 = **0x8036F0B0** (same `lwz/cmpwi/beq` spin as SSA).
- Frame function: **fn_8000B390** has exactly SSA's fn_8000B52C body. Frame target hook **0x8000B390**, frame-limiter wait **0x8000B3F8** (+0x68).
- High-FPS dt clamp constant (SSA 0x80672C80): Giants **0x8065E328** (3.0), read only by the clamp at 0x800AD160 (same code as SSA 8009FE24).

## Next (bring-up)
1. Game profile in the runtime: game ID SKYP52, title ID 0x00010000534B5950, DOL size 5678944 + hash, error texts (replaces SSA constants in `disc.cpp`, `ios.cpp`, `runtime.cpp`).
2. Recompile with `tools\build.cmd`, boot to the title screen.
3. Portal: Giants figure list (SSA 32 + Giants line-up, LightCore, variants), shared `figures\`.
