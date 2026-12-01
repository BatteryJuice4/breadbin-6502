# Decomp overrides

Level 3 of the workspace plan (`docs/RECOMP_PLAN.md`, Phase R5): a game's 6502
subroutines rewritten by hand as readable C. They live in the game's own decomp repo
(`<game>-decomp`, e.g. `gorf-decomp`), which builds on the game repo and this launcher.

## The rule: same results, same time

An override must do exactly what the original routine does, from its first
instruction to its RTS: the same registers at the end, the same bytes written
(including stack bytes and scratch zero-page bytes, in any order, last write per
address counts) and the same cycle count. It may be written however reads best; the
random number generator in `gorf-decomp` is one multiplication instead of three byte
loops. The interface is `src/core/decomp_abi.h`.

Because the C64's chips run in step with the CPU, the cycle count is part of the
result. It's the count without VIC DMA stalls; the launcher accounts for those.

## Checking

The launcher checks every override against the original on real calls
(`core_set_overrides()`, check mode): the original code still runs; at each call the
override runs first on a private copy of memory, then the original is followed until
it returns, and registers, cycles and writes are compared. Calls the original couldn't
run undisturbed aren't compared: an interrupt in the middle, a VIC DMA stall (bad
lines, sprites), or an access to I/O. Checking only observes: frames, replays and
fingerprints are unchanged.

A decomp repo passes its sources as `BB_DECOMP_SOURCES` (one file defines
`bb_dc_get_program()`); then

```sh
cmake --build build --target decomp_check
build/decomp_check game.crt --port 1 --ntsc --frames 20000 [--seed S] [--key-every N]
```

plays the game on seeded random joystick input and prints, per routine, the calls,
how many were compared and matched, why the others weren't compared, and the first
difference if any (exit code 1). Only for the game data the program names.

## Next: running them

Not built yet: using an override in place of the original code for calls where that
is provably identical (no interrupt, DMA stall or frame end inside it, and nothing the
VIC fetches written), with the generated code running the other calls, so replays
recorded on the original still match frame for frame. Later steps of the plan (calling
a native drawing or sound API instead of the chips) give up that equivalence on
purpose and are switched on per game.
