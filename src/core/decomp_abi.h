#pragma once
/*
    Decomp overrides (workspace docs/RECOMP_PLAN.md, Phase R5 "Decompilation";
    launcher docs/decomp.md): hand-written C for one of a game's 6502 subroutines.
    A game's decomp repo (<game>-decomp) compiles them into its executable and
    hands the launcher a bb_dc_program.

    An override describes what the routine does, from its first instruction (the
    JSR target) up to and including its RTS:

      in:  m->a, m->x, m->y, m->s, m->p as the routine starts;
      out: the registers as the RTS hands control back (s is set by the caller:
           the override doesn't model the RTS's pull), and m->cycles: the 6502
           cycles from the routine's first opcode fetch to the opcode fetch at the
           return address, RTS included, without VIC DMA stalls.

    Memory goes through bb_dc_read()/bb_dc_write() only: what the CPU would read
    there (RAM, or the ROM mapped in), and writes in the routine's order (the last
    write to an address is what counts; every write the original makes must be
    made, stack bytes from PHA/JSR included). Overrides must not read or write the
    I/O area ($D000-$DFFF) or keep state of their own: same inputs, same outputs.

    The launcher checks every override against the original code on real calls
    (registers, cycles, every byte written): tools/decomp_check, and
    core_set_overrides() in check mode. Keep this header self-contained: decomp
    repos include it.
*/
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BB_DC_ABI_VERSION 1

typedef struct bb_dc {
    uint8_t a, x, y, s, p;
    uint32_t cycles;
    void* machine;          // the launcher's; don't touch
} bb_dc;

typedef void (*bb_dc_fn)(bb_dc* m);

typedef struct {
    uint16_t addr;          // the routine's first instruction
    const char* name;       // e.g. "add_score"
    bb_dc_fn fn;
} bb_dc_override;

typedef struct bb_dc_program {
    uint32_t abi;           // BB_DC_ABI_VERSION
    const char* sha1;       // the game data the addresses belong to (cartridge or disk/tape SHA-1)
    uint32_t count;
    const bb_dc_override* list;
} bb_dc_program;

// Provided by the launcher.
uint8_t bb_dc_read(bb_dc* m, uint16_t addr);
void bb_dc_write(bb_dc* m, uint16_t addr, uint8_t value);

// P flag bits, for overrides.
#define BB_DC_C 0x01
#define BB_DC_Z 0x02
#define BB_DC_I 0x04
#define BB_DC_D 0x08
#define BB_DC_V 0x40
#define BB_DC_N 0x80

#ifdef __cplusplus
}
#endif
