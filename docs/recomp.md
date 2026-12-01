# Recompiled code

A game repo can build a recompiled version of its game's code into its executable:
cartridge games from the ROM, and (launcher 0.11.0+, breadbin-recomp 0.3.0+) disk and
tape games, or code a cartridge game copies to RAM, from a coverage map. [breadbin-recomp](https://github.com/BatteryJuice4/breadbin-recomp) generates
the C from the user's own ROM at build time. The launcher ships none: generated C is
ROM-derived and is never committed or published.

The recompiled code runs on the same emulated chips as the interpreter, cycle for cycle,
so frames, fingerprints, save states and replays are identical on both. A replay
recorded with one verifies on the other.

## Building it in

gorf-port's `GORF_RECOMP` option is the reference. In outline:

```cmake
breadbin-recomp gen <rom> --hints recomp/hints.toml -o ${CMAKE_BINARY_DIR}/generated   # at build time
set(BB_RECOMP_SOURCES <generated>/program.c;<generated>/shard_000.c;...)  # from recomp.cmake
set(BB_RECOMP_INCLUDE <breadbin-recomp>/runtime)
set(BB_RECOMP_DEPENDS <target that runs the generator>)   # when generated at build time
add_subdirectory(external/breadbin-6502)
```

`BB_RECOMP_SOURCES` adds the generated files to the executable and defines
`BB_HAS_RECOMP`. Such a build has **no packaging** (no install rules, no CPack):
it contains code derived from the user's ROM and is for that user only.

The ROM tab then shows a **Recompiled code** checkbox (settings `[emulation] recompiled`,
default on) with what it's doing, or why it isn't used. `--core recomp|interp`
overrides it for one run. Switching takes effect at the next frame, even during a replay.

## When it runs

`core_set_recomp()` (in `core.h`) takes the program. It runs only:

- while the game is the one it was generated from: the inserted cartridge's data hashes
  to its SHA-1 (so a patch mod turns it off and the interpreter runs the patched game),
  or, for a disk or tape game, the image's SHA-1 matches (the app calls
  `core_set_media_sha1()` when it loads one);
- where the expected opcode is fetched. Code generated from cartridge bytes
  (`BB_RC_FOLDED`, operands built in) only where the cartridge is mapped. Code for RAM
  or the system ROMs reads its operands from memory like the interpreter, so it is
  right whatever was loaded there; an address can have entries for several opcodes;
- between interrupts: interrupt entry, BRK and JAM go to the interpreter;
- not in the last 200 cycles of a frame (frames end at an exact cycle, often
  mid-instruction, which only the interpreter can do).

The bridge (`bb_rc_cycle()` and friends in `src/core/core_chips.c`) implements
`src/core/recomp_abi.h`, a copy of breadbin-recomp's `runtime/bb_rc_abi.h`. Keep the two
identical. `tests/test_recomp.c` checks the bridge with a hand-written program against
the interpreter on PAL and NTSC, with VIC DMA stalls.

## Disk and tape games

There's no ROM to analyse, so the code comes from a coverage map: which opcodes ran at
which addresses. Make one by playing with **Record code** on (ROM tab; settings
`[emulation] record_code`; the map goes to `<config>/coverage/<sha1>.bbcov`, merged
across sessions), with `--coverage DIR`, or headless with seeded random input (the
joystick and the pack's `[input.c64_keys]`):

```sh
breadbin-6502 game.d64 --headless --frames 30000 --random-input 1 --coverage cov
breadbin-recomp gen --coverage cov/<sha1>.bbcov -o generated
```

Code that never ran in the map stays with the interpreter, so a bigger map only means
more of the game is compiled; nothing in the map needs checking by hand (every function
is one instruction, used only when that opcode is fetched there). Real play reaches
code random input doesn't (in Planet X2, a routine run 775,000 times in one session
that an earlier random-input map had never seen).

## The code report

While recording, the launcher also writes `<sha1>.txt` next to the map (every 5 minutes
of play, when another game is loaded, and at quit). It covers the session: how many
addresses ran, and in a build with recompiled code where the CPU's cycles went
(generated code; interpreter because there was no generated code, for the last cycles
of a frame, or for an interrupt entry) and the places that had no generated code,
hottest first, with the memory the CPU saw there. Those are in the map already: rebuild
to compile them. A hit at `$FFD5` is the KERNAL LOAD trap (instant loading) and stays. planetx2-port's
`PLANETX2_RECOMP` option is the reference for a game repo.

## Checking a game

`recomp_lockstep` (built on request in a build with `BB_RECOMP_SOURCES`) runs both cores
on the same seeded random joystick input and compares every frame:

```sh
cmake --build build --target recomp_lockstep
build/recomp_lockstep game.crt --port 2 --ntsc --frames 20000 [--key-every 3000]
```

Also: `--replay FILE --verify --core recomp` (any game, also disks: record the replay on
the interpreter, e.g. `--headless --random-input 1 --record FILE --frames N`), and
`--checksum` to compare the picture and sound of two runs. `recomp_lockstep --bench`
times the two cores.
