// core_chips.c: core.h implemented on top of floooh/chips (c64.h).
// This is the only file in the project that includes chips headers.
#define _USE_MATH_DEFINES   // MSVC: M_PI
#include <math.h>
#ifndef M_PI                // strict ISO C doesn't define it; chips' SID filter needs it
#define M_PI 3.14159265358979323846
#endif

#define CHIPS_IMPL
#include "chips/chips_common.h"
#include "chips/m6502.h"
#include "chips/m6526.h"
#include "core/patched/m6569.h" // chips m6569.h + NTSC (6567R8) timing (see header)
#include "core/patched/m6581.h" // chips m6581.h, integer sample sums (see header)
#include "chips/kbd.h"
#include "chips/mem.h"
#include "chips/clk.h"
#include "core/patched/c1530.h"  // chips c1530.h, larger tape buffer (see header)
#include "chips/m6522.h"
#include "core/patched/c1541.h" // chips c1541.h stub replaced by a working 1541 (see header)
#include "core/patched/c64.h"   // chips c64.h + expansion port (see header)

#include "core/core.h"
#include "core/cart.h"
#include "core/recomp_abi.h"
#include "core/decomp_abi.h"
#include "rom/sha1.h"

#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// PAL: 63 cycles per line * 312 lines
#define CORE_PAL_CYCLES_PER_FRAME (M6569_HTOTAL * M6569_VTOTAL)
// 320x200 display window relative to the visible screen rect (measured; see test_core)
#define CORE_PAL_DISPLAY_X 32
#define CORE_PAL_DISPLAY_Y 36
// PAL C64 pixel aspect ratio (7.882 MHz dot clock vs. PAL square-pixel 7.375 MHz)
#define CORE_PAL_PIXEL_ASPECT 0.9365f
// NTSC: 65 cycles per line * 263 lines (6567R8)
#define CORE_NTSC_CYCLES_PER_FRAME (M6569_NTSC_HTOTAL * M6569_NTSC_VTOTAL)
// display window top is raster line 51, the NTSC beam starts at line 13 and the
// visible area 10 lines below that (see the patched c64.h)
#define CORE_NTSC_DISPLAY_X 32
#define CORE_NTSC_DISPLAY_Y 28
// NTSC C64 pixel aspect ratio (8.18 MHz dot clock vs. NTSC square-pixel 6.136 MHz)
#define CORE_NTSC_PIXEL_ASPECT 0.75f

#define CORE_DC_MAX_WRITES 512
enum { CORE_DC_OK, CORE_DC_INTERRUPT, CORE_DC_DMA, CORE_DC_IO, CORE_DC_LONG };
#define CORE_DC_MAX_CYCLES 2000000u     // a "call" that never returns isn't one

// Why the interpreter runs while recompiled code is active (core_recomp_stats).
enum { CORE_RC_WHY_NO_CODE, CORE_RC_WHY_FRAME_END, CORE_RC_WHY_INTERRUPT, CORE_RC_WHY_COUNT };

struct core {
    c64_t sys;
    uint64_t frame_count;
    uint32_t cycles_per_frame;
    uint32_t frame_us;          // fixed per-frame time fed to the keyboard helper
    bool ntsc;
    uint8_t joy[2];
    bool has_cart;
    // KERNAL LOAD trap
    core_file_fn file_fn;
    void* file_user;
    uint32_t files_loaded;
    bool load_rts;              // the fetch at $FFD5 is being answered with RTS
    int32_t prev_sync;          // address of the previous tick's opcode fetch, -1 if none
    // PC watches
    int num_watches;
    uint16_t watch_pc[CORE_MAX_WATCHES];
    uint32_t watch_hits[CORE_MAX_WATCHES];
    // write watches
    uint8_t wwatch[0x10000 / 8];
    int wwatch_count;
    int wevent_count;
    bool wevent_overflow;
    core_write_event_t wevents[CORE_MAX_WRITE_EVENTS];
    uint8_t file_buf[CORE_FILE_MAX];
    // What core_power_on() needs to rebuild the machine
    core_audio_fn audio_fn;
    void* audio_user;
    int audio_sample_rate;
    uint8_t rom_kernal[0x2000], rom_basic[0x2000], rom_chargen[0x1000];
    uint32_t* coverage;         // CORE_COVERAGE_SIZE masks while tracing, else NULL
    uint8_t* coverage_ops;      // CORE_COVERAGE_OPS_SIZE bytes: opcodes seen per address
    uint8_t rom_1541[0x4000];
    bool has_1541;
    core_disk_t* disk;          // caller's disk (must stay valid while inserted)
    const uint8_t* tape;        // caller's image (must stay valid while inserted)
    size_t tape_size;
    // cycle position inside the current frame (shared by interpreter and generated code)
    uint32_t frame_cycle;
    bool watch_writes;
    // recompiled code (core_set_recomp)
    const bb_rc_program* rc_prog;
    uint32_t* rc_first;         // per address: 1 + index of its first entry in rc_prog (0 = none)
    char cart_sha1[41];         // SHA-1 of the inserted cartridge data (after patches)
    char media_sha1[41];        // the disk/tape game's SHA-1 (core_set_media_sha1)
    bool rc_match;              // rc_prog->sha1 == cart_sha1 (or media_sha1 without a cartridge)
    uint64_t rc_cycles;
    uint64_t rc_interp[CORE_RC_WHY_COUNT];  // interpreted cycles while active, by reason
    int rc_why;                 // why the interpreter runs now (CORE_RC_WHY_*)
    uint32_t* rc_misses;        // per address: interpreted fetches with no generated entry (or NULL)
    // decomp overrides, check mode (core_set_overrides)
    const bb_dc_program* dc_prog;
    uint16_t* dc_index;         // per address: 1 + index into dc_prog->list (0 = none)
    core_override_stats_t* dc_stats;
    bool dc_match;              // dc_prog->sha1 is the loaded game
    struct {
        bool active;            // a call is being followed
        bool spoiled;           // not comparable (why: dc.why)
        uint8_t why;            // CORE_DC_* below
        uint32_t idx;
        uint16_t ret;           // opcode fetch that ends the call (return address)
        uint8_t s;              // S at entry
        uint64_t start;         // machine cycle of the entry fetch
        bb_dc entry;            // registers at entry
        bb_dc expect;           // what the override said
        bool expect_bad;        // the override touched I/O or wrote too much
        uint16_t ew, aw;        // expected / actual writes
        uint16_t eaddr[CORE_DC_MAX_WRITES], aaddr[CORE_DC_MAX_WRITES];
        uint8_t evalue[CORE_DC_MAX_WRITES], avalue[CORE_DC_MAX_WRITES];
    } dc;
};

#define CORE_KERNAL_LOAD 0xFFD5

// Build the machine from scratch, as after switching it on, keeping the inserted
// cartridge and tape (rewound). chips' c64_reset() only pulls the CPU's reset line
// and resets some chip registers: RAM, colour RAM, the keyboard matrix, the CPU's
// place in its current instruction and the datasette would carry over from the
// previous run, so a restarted game wouldn't start from the same state every time
// Key codes on top of chips' C64 key map (kept in the keyboard state, so registered
// again after loading a save state).
static void core_register_keys(c64_t* sys) {
    // Workaround for a chips keymap bug (@7ef8776): the shifted layer also maps
    // '0' to the 0 key, overwriting the unshifted entry, so typing '0' sends
    // SHIFT+0 (which produces nothing). Re-register it unshifted: column 3, line 4.
    kbd_register_key(&sys->kbd, '0', 3, 4, 0);
    // The up-arrow key (column 6, line 6) has no character in chips' map: '^'.
    kbd_register_key(&sys->kbd, '^', 6, 6, 0);
    // Positional codes: every key of the matrix on its own, no shift added
    // (CORE_KEY_MATRIX); the two SHIFT keys are keys here too.
    for (int line = 0; line < 8; line++) {
        for (int column = 0; column < 8; column++) {
            kbd_register_key(&sys->kbd, CORE_KEY_MATRIX(column, line), column, line, 0);
        }
    }
}

// (and replays recorded after a restart wouldn't play back).
static void core_power_on(core_t* core) {
    c64_t* sys = &core->sys;
    const bool had_sys = sys->valid;
    const bool exrom = had_sys && sys->exp_exrom, game = had_sys && sys->exp_game;
    uint8_t roml[0x2000], romh[0x2000];
    if (core->has_cart) {
        memcpy(roml, sys->exp_roml, sizeof(roml));
        memcpy(romh, sys->exp_romh, sizeof(romh));
    }
    if (had_sys) c64_discard(sys);
    c64_init(sys, &(c64_desc_t){
        // NONE: keys always go to the keyboard matrix. Joysticks are driven only
        // through c64_joystick(), whose masks chips applies regardless of type.
        .joystick_type = C64_JOYSTICKTYPE_NONE,
        .ntsc = core->ntsc,
        .c1530_enabled = true,
        .c1541_enabled = core->has_1541,
        .audio = {
            .callback = { .func = core->audio_fn, .user_data = core->audio_user },
            .sample_rate = core->audio_sample_rate,
        },
        .roms = {
            .chars  = { .ptr = core->rom_chargen, .size = sizeof(core->rom_chargen) },
            .basic  = { .ptr = core->rom_basic,   .size = sizeof(core->rom_basic) },
            .kernal = { .ptr = core->rom_kernal,  .size = sizeof(core->rom_kernal) },
            .c1541 = {
                .c000_dfff = { .ptr = core->rom_1541, .size = 0x2000 },
                .e000_ffff = { .ptr = core->rom_1541 + 0x2000, .size = 0x2000 },
            },
        },
    });
    core_register_keys(sys);
    if (core->has_cart) {
        c64_set_expansion(sys, exrom, game, roml, romh);
        c64_reset(sys);
    }
    if (core->has_1541 && core->disk) {
        core_insert_disk(core, core->disk);
        sys->c1541.disk_change = 0;     // it was in the drive at power-on
    }
    if (core->tape) {
        c1530_insert_tape(&sys->c1530, (chips_range_t){ .ptr = (void*)core->tape, .size = core->tape_size });
    }
    core->joy[0] = core->joy[1] = 0;
    core->frame_count = 0;
    core->load_rts = false;
    core->prev_sync = -1;
    core->rc_cycles = 0;
    memset(core->rc_interp, 0, sizeof(core->rc_interp));
    core->rc_why = CORE_RC_WHY_NO_CODE;
    memset(core->watch_hits, 0, sizeof(core->watch_hits));
    core->wevent_count = 0;
    core->wevent_overflow = false;
}

// core_t holds a c64_t, whose framebuffer is alignas(64), so core_t needs 64-byte
// alignment; malloc/calloc only promise 16 (alignof(max_align_t)). With wider SIMD
// (e.g. AVX2 on an x86-64-v3 build) the compiler uses aligned loads on core_t
// fields, which fault on a 16-byte-aligned block. aligned_alloc isn't in MSVC, so
// over-allocate and keep the original pointer just before the aligned block.
static core_t* core_alloc(void) {
    const size_t align = _Alignof(core_t) > sizeof(void*) ? _Alignof(core_t) : sizeof(void*);
    unsigned char* raw = calloc(1, sizeof(core_t) + align + sizeof(void*));
    if (!raw) return NULL;
    uintptr_t p = (uintptr_t)(raw + sizeof(void*));
    p = (p + align - 1) & ~(uintptr_t)(align - 1);
    ((void**)p)[-1] = raw;
    return (core_t*)p;
}

static void core_free(core_t* core) {
    if (core) free(((void**)core)[-1]);
}

core_t* core_create(const core_desc_t* desc) {
    if (!desc || (desc->video_std != CORE_VIDEO_PAL && desc->video_std != CORE_VIDEO_NTSC)) {
        return NULL;
    }
    if (!desc->rom_kernal || desc->rom_kernal_size != 0x2000 ||
        !desc->rom_basic || desc->rom_basic_size != 0x2000 ||
        !desc->rom_chargen || desc->rom_chargen_size != 0x1000 ||
        (desc->rom_1541 && desc->rom_1541_size != 0x4000)) {
        return NULL;
    }
    core_t* core = core_alloc();
    if (!core) {
        return NULL;
    }
    core->ntsc = desc->video_std == CORE_VIDEO_NTSC;
    core->cycles_per_frame = core->ntsc ? CORE_NTSC_CYCLES_PER_FRAME : CORE_PAL_CYCLES_PER_FRAME;
    const uint32_t freq = core->ntsc ? C64_NTSC_FREQUENCY : C64_FREQUENCY;
    core->frame_us = (uint32_t)(((uint64_t)core->cycles_per_frame * 1000000u) / freq);

    core->audio_fn = desc->audio_fn;
    core->audio_user = desc->audio_user_data;
    core->audio_sample_rate = desc->audio_sample_rate > 0 ? desc->audio_sample_rate : 44100;
    memcpy(core->rom_kernal, desc->rom_kernal, sizeof(core->rom_kernal));
    memcpy(core->rom_basic, desc->rom_basic, sizeof(core->rom_basic));
    memcpy(core->rom_chargen, desc->rom_chargen, sizeof(core->rom_chargen));
    if (desc->rom_1541) {
        memcpy(core->rom_1541, desc->rom_1541, sizeof(core->rom_1541));
        core->has_1541 = true;
    }
    core_power_on(core);
    return core;
}

void core_destroy(core_t* core) {
    if (core) {
        c64_discard(&core->sys);
        free(core->coverage);
        free(core->coverage_ops);
        free(core->rc_first);
        free(core->rc_misses);
        free(core->dc_index);
        free(core->dc_stats);
        core_free(core);
    }
}

void core_reset(core_t* core) {
    core_power_on(core);
}

// KERNAL LOAD at $FFD5: serve the file from the callback. Returns true when the
// load was handled (registers and RAM updated; the caller answers the fetch with RTS).
static bool core_trap_load(core_t* core) {
    c64_t* sys = &core->sys;
    // Only when the KERNAL ROM itself is mapped in (not a game's code in RAM).
    if (mem_readptr(&sys->mem_cpu, CORE_KERNAL_LOAD) != &sys->rom_kernal[CORE_KERNAL_LOAD - 0xE000]) {
        return false;
    }
    // With a real drive attached, a game whose own loader hooked LOAD (the ILOAD
    // vector at $0330 points into RAM, not the KERNAL) gets its loader: it talks
    // to the drive itself.
    const uint8_t device = sys->ram[0xBA];
    if (core->has_1541 && core->disk && device == 8 && sys->ram[0x0331] < 0xE0) {
        return false;
    }
    const uint8_t sa = sys->ram[0xB9];
    const uint8_t name_len = sys->ram[0xB7];
    const uint16_t name_ptr = (uint16_t)(sys->ram[0xBB] | (sys->ram[0xBC] << 8));
    uint8_t name[256];
    for (unsigned i = 0; i < name_len; i++) {
        name[i] = mem_rd(&sys->mem_cpu, (uint16_t)(name_ptr + i));
    }
    size_t len = 0;
    const core_file_result_t r = core->file_fn(core->file_user, device, name, name_len,
                                               core->file_buf, sizeof(core->file_buf), &len);
    if (r == CORE_FILE_NOT_HANDLED) {
        return false;
    }
    m6502_t* cpu = &sys->cpu;
    if (r != CORE_FILE_OK || len < 2 || len > sizeof(core->file_buf)) {
        m6502_set_a(cpu, 4);                            // FILE NOT FOUND
        m6502_set_p(cpu, m6502_p(cpu) | M6502_CF);
        return true;
    }
    const bool verify = m6502_a(cpu) != 0;
    uint32_t addr = (sa == 0) ? (uint32_t)(m6502_x(cpu) | (m6502_y(cpu) << 8))
                              : (uint32_t)(core->file_buf[0] | (core->file_buf[1] << 8));
    uint8_t status = 0x40;                              // EOI, as after a serial load
    for (size_t i = 2; i < len && addr < 0x10000; i++, addr++) {
        if (verify) {
            if (sys->ram[addr] != core->file_buf[i]) status |= 0x10;
        } else {
            sys->ram[addr] = core->file_buf[i];         // LOAD always writes RAM (under ROM too)
        }
    }
    const uint16_t end = (uint16_t)(addr > 0xFFFF ? 0xFFFF : addr);
    sys->ram[0x90] |= status;
    sys->ram[0xAE] = (uint8_t)end;
    sys->ram[0xAF] = (uint8_t)(end >> 8);
    m6502_set_x(cpu, (uint8_t)end);
    m6502_set_y(cpu, (uint8_t)(end >> 8));
    m6502_set_p(cpu, (uint8_t)(m6502_p(cpu) & ~M6502_CF));
    core->files_loaded++;
    return true;
}

// Called after every tick in which the CPU fetches an opcode.
// ---- decomp overrides, check mode (decomp_abi.h, docs/decomp.md) ------------------
// At the entry fetch of a routine with an override, the override runs on a private
// overlay of memory; the original then runs as usual and is followed until the RTS
// that pops the return address on top of the stack at entry. Its writes, registers
// and cycle count are compared with the override's. Calls the original couldn't run
// undisturbed (an interrupt, a VIC DMA stall, I/O) aren't compared. Observation only.

static inline uint64_t dc_now(const core_t* core) {
    return core->frame_count * core->cycles_per_frame + core->frame_cycle;
}

static inline bool dc_is_io(const core_t* core, uint16_t a) {
    return a < 2 || (core->sys.io_mapped && (a & 0xF000) == 0xD000);
}

uint8_t bb_dc_read(bb_dc* m, uint16_t addr) {
    core_t* core = m->machine;
    if (dc_is_io(core, addr)) {
        core->dc.expect_bad = true;
        return 0xFF;
    }
    for (uint32_t i = core->dc.ew; i-- > 0;) {
        if (core->dc.eaddr[i] == addr) return core->dc.evalue[i];
    }
    return mem_rd(&core->sys.mem_cpu, addr);
}

void bb_dc_write(bb_dc* m, uint16_t addr, uint8_t value) {
    core_t* core = m->machine;
    if (dc_is_io(core, addr)) {
        core->dc.expect_bad = true;
        return;
    }
    for (uint32_t i = 0; i < core->dc.ew; i++) {
        if (core->dc.eaddr[i] == addr) {
            core->dc.evalue[i] = value;
            return;
        }
    }
    if (core->dc.ew == CORE_DC_MAX_WRITES) {
        core->dc.expect_bad = true;
        return;
    }
    core->dc.eaddr[core->dc.ew] = addr;
    core->dc.evalue[core->dc.ew++] = value;
}

static void dc_spoil(core_t* core, uint8_t why) {
    if (!core->dc.spoiled) {
        core->dc.spoiled = true;
        core->dc.why = why;
    }
}

#define DC_SAY(...) do { if (len < sizeof(msg)) len += (size_t)snprintf(msg + len, sizeof(msg) - len, __VA_ARGS__); } while (0)

static void dc_finish(core_t* core) {
    core_override_stats_t* st = &core->dc_stats[core->dc.idx];
    core->dc.active = false;
    if (core->dc.spoiled) {
        switch (core->dc.why) {
            case CORE_DC_INTERRUPT: st->skipped_interrupt++; break;
            case CORE_DC_DMA: st->skipped_dma++; break;
            case CORE_DC_IO: st->skipped_io++; break;
            default: st->skipped_other++; break;
        }
        return;
    }
    st->checked++;
    const m6502_t* c = &core->sys.cpu;
    const bb_dc* e = &core->dc.expect;
    const uint32_t cycles = (uint32_t)(dc_now(core) - core->dc.start);
    char msg[sizeof(st->first_mismatch) - 100];    // room for the prefix
    size_t len = 0;
    if (core->dc.expect_bad) DC_SAY("the override used I/O or $00/$01, or wrote over %d bytes; ", CORE_DC_MAX_WRITES);
    if (e->cycles != cycles) DC_SAY("cycles %u, original %u; ", (unsigned)e->cycles, (unsigned)cycles);
    if (e->a != c->A) DC_SAY("A $%02X, original $%02X; ", e->a, c->A);
    if (e->x != c->X) DC_SAY("X $%02X, original $%02X; ", e->x, c->X);
    if (e->y != c->Y) DC_SAY("Y $%02X, original $%02X; ", e->y, c->Y);
    if ((e->p ^ c->P) & 0xCF) DC_SAY("P $%02X, original $%02X; ", e->p & 0xCF, c->P & 0xCF);
    // Final value of each address the original wrote, against the override's.
    uint32_t unique = 0;
    for (uint32_t i = 0; i < core->dc.aw; i++) {
        const uint16_t a = core->dc.aaddr[i];
        bool later = false;
        for (uint32_t j = i + 1; j < core->dc.aw && !later; j++) later = core->dc.aaddr[j] == a;
        if (later) continue;
        unique++;
        uint32_t k = 0;
        while (k < core->dc.ew && core->dc.eaddr[k] != a) k++;
        if (k == core->dc.ew) DC_SAY("didn't write $%04X (original $%02X); ", a, core->dc.avalue[i]);
        else if (core->dc.evalue[k] != core->dc.avalue[i]) DC_SAY("$%04X = $%02X, original $%02X; ", a, core->dc.evalue[k], core->dc.avalue[i]);
    }
    if (unique != core->dc.ew) {
        for (uint32_t k = 0; k < core->dc.ew; k++) {
            bool found = false;
            for (uint32_t i = 0; i < core->dc.aw && !found; i++) found = core->dc.aaddr[i] == core->dc.eaddr[k];
            if (!found) DC_SAY("wrote $%04X = $%02X, the original didn't; ", core->dc.eaddr[k], core->dc.evalue[k]);
        }
    }
    if (!len) {
        st->matched++;
        return;
    }
    if (st->mismatched++ == 0) {
        const bb_dc* in = &core->dc.entry;
        snprintf(st->first_mismatch, sizeof(st->first_mismatch), "frame %llu, entry A=$%02X X=$%02X Y=$%02X P=$%02X: %s",
                 (unsigned long long)core->frame_count, in->a, in->x, in->y, in->p & 0xCF, msg);
    }
}

static void dc_on_fetch(core_t* core, uint16_t addr) {
    if (core->dc.active) {
        if (addr == core->dc.ret && core->sys.cpu.S == (uint8_t)(core->dc.s + 2)) dc_finish(core);
        else if (dc_now(core) - core->dc.start > CORE_DC_MAX_CYCLES) { dc_spoil(core, CORE_DC_LONG); dc_finish(core); }
        if (core->dc.active) return;
    }
    const uint16_t i = core->dc_index[addr];
    if (!i) return;
    const m6502_t* c = &core->sys.cpu;
    const uint8_t* ram = core->sys.ram;
    core->dc.active = true;
    core->dc.spoiled = false;
    core->dc.why = CORE_DC_OK;
    core->dc.idx = i - 1u;
    core->dc.s = c->S;
    core->dc.ret = (uint16_t)((ram[0x100 + (uint8_t)(c->S + 1)] | ram[0x100 + (uint8_t)(c->S + 2)] << 8) + 1);
    core->dc.start = dc_now(core);
    core->dc.ew = core->dc.aw = 0;
    core->dc.expect_bad = false;
    core->dc.entry = (bb_dc){ .a = c->A, .x = c->X, .y = c->Y, .s = c->S, .p = c->P, .machine = core };
    core->dc.expect = core->dc.entry;
    core->dc_stats[core->dc.idx].calls++;
    core->dc_prog->list[core->dc.idx].fn(&core->dc.expect);
}

// Every machine cycle while a call is followed.
static void dc_cycle(core_t* core, uint64_t pins) {
    const uint16_t a = M6502_GET_ADDR(pins);
    if (pins & M6502_RW) {
        if (pins & M6502_RDY) dc_spoil(core, CORE_DC_DMA);
        if (a >= 0xFFFA && !(pins & M6502_SYNC)) dc_spoil(core, CORE_DC_INTERRUPT);
    } else if (core->dc.aw < CORE_DC_MAX_WRITES) {
        core->dc.aaddr[core->dc.aw] = a;
        core->dc.avalue[core->dc.aw++] = M6502_GET_DATA(pins);
    } else {
        dc_spoil(core, CORE_DC_LONG);
    }
    if (dc_is_io(core, a)) dc_spoil(core, CORE_DC_IO);
}

static uint64_t core_on_fetch(core_t* core, uint64_t pins) {
    const uint16_t addr = M6502_GET_ADDR(pins);
    // A fetch held by RDY (VIC DMA) shows up on several ticks; act once.
    if ((int32_t)addr != core->prev_sync) {
        core->prev_sync = addr;
        for (int i = 0; i < core->num_watches; i++) {
            if (core->watch_pc[i] == addr) core->watch_hits[i]++;
        }
        if (core->coverage) {
            core->coverage[addr] |= 1u << core_memory_config(core);
            const uint8_t op = M6502_GET_DATA(pins);
            core->coverage_ops[(size_t)addr * 32 + (op >> 3)] |= (uint8_t)(1u << (op & 7));
        }
        core->load_rts = (addr == CORE_KERNAL_LOAD) && core->file_fn && core_trap_load(core);
        if (core->dc_match) dc_on_fetch(core, addr);
    }
    if (core->load_rts && addr == CORE_KERNAL_LOAD) {
        // The memory read for this fetch already happened; replace the opcode
        // with RTS (again on every RDY-held repeat, which re-reads memory).
        M6502_SET_DATA(pins, 0x60);
    }
    return pins;
}

// Everything in a machine cycle after the CPU step: bus (VIC, SID, CIAs, memory),
// then the core's hooks (traps, watches, coverage, write events). The interpreter
// and generated code both go through it, so they can't diverge here.
static inline uint64_t core_after_cpu(core_t* core, uint64_t pins) {
    pins = _c64_tick_bus(&core->sys, pins);
    if (pins & M6502_SYNC) {
        pins = core_on_fetch(core, pins);
    } else {
        core->prev_sync = -1;
    }
    if (core->dc.active && !core->dc.spoiled) dc_cycle(core, pins);
    // CPU write cycles are never stretched by RDY, so each write shows up once.
    if (core->watch_writes && !(pins & M6502_RW)) {
        const uint16_t addr = M6502_GET_ADDR(pins);
        if (core->wwatch[addr >> 3] & (1u << (addr & 7))) {
            if (core->wevent_count < CORE_MAX_WRITE_EVENTS) {
                core->wevents[core->wevent_count].addr = addr;
                core->wevents[core->wevent_count].value = M6502_GET_DATA(pins);
                core->wevent_count++;
            } else {
                core->wevent_overflow = true;
            }
        }
    }
    core->frame_cycle++;
    return pins;
}

// ---- recompiled code bridge (recomp_abi.h; reference: breadbin-recomp's
// tests/test_lockstep.c). Each function mirrors a piece of m6502_tick() exactly.

// Generated code stops this many cycles before a frame ends: a frame ends at an exact
// cycle, usually mid-instruction, which only the interpreter can do. Covers the
// longest instruction plus the longest RDY stall (bad line + sprite DMA).
#define CORE_RC_MARGIN 200u

// The prologue of the interpreter's next tick: interrupt sampling, then RDY stalls
// (each a full machine cycle). Repeating it is harmless: sampling is idempotent.
static uint64_t rc_prologue_slow(core_t* core, uint8_t p, uint64_t pins) {
    m6502_t* c = &core->sys.cpu;
    for (;;) {
        if (!(pins & (M6502_SYNC | M6502_IRQ | M6502_NMI | M6502_RDY | M6502_RES))) return pins;
        if ((pins & (pins ^ c->PINS)) & M6502_NMI) c->nmi_pip |= 0x100;
        if ((pins & M6502_IRQ) && !(p & M6502_IF)) c->irq_pip |= 0x100;
        if ((pins & (M6502_RW | M6502_RDY)) != (M6502_RW | M6502_RDY)) return pins;
        M6510_SET_PORT(pins, c->io_pins);
        c->PINS = pins;
        c->irq_pip <<= 1;
        _c64_tick_devices(&core->sys);
        pins = core_after_cpu(core, pins);
    }
}

// Most cycles have none of these pins: nothing to do (inline, called every cycle).
static inline uint64_t rc_prologue(core_t* core, uint8_t p, uint64_t pins) {
    if (!(pins & (M6502_SYNC | M6502_IRQ | M6502_NMI | M6502_RDY | M6502_RES))) return pins;
    return rc_prologue_slow(core, p, pins);
}

uint64_t bb_rc_cycle(bb_rc* r, uint64_t pins) {
    core_t* core = r->machine;
    m6502_t* c = &core->sys.cpu;
    M6510_SET_PORT(pins, c->io_pins);
    c->PINS = pins;
    c->irq_pip <<= 1;
    c->nmi_pip <<= 1;
    _c64_tick_devices(&core->sys);
    if (pins & M6502_SYNC) {
        // Hooks at an opcode fetch (the KERNAL LOAD trap) read and set the registers,
        // which generated code keeps in r->cpu while it runs.
        c->A = r->cpu.A; c->X = r->cpu.X; c->Y = r->cpu.Y; c->S = r->cpu.S; c->P = r->cpu.P;
        pins = core_after_cpu(core, pins);
        r->cpu.A = c->A; r->cpu.X = c->X; r->cpu.Y = c->Y; r->cpu.S = c->S; r->cpu.P = c->P;
    } else {
        pins = core_after_cpu(core, pins);
    }
    return rc_prologue(core, r->cpu.P, pins);
}

void bb_rc_branch_delay(bb_rc* r) {
    core_t* core = r->machine;
    core->sys.cpu.irq_pip >>= 1;
    core->sys.cpu.nmi_pip >>= 1;
}

// Is the cartridge ROM what the CPU reads at addr right now?
static bool rc_cart_visible(core_t* core, uint16_t addr) {
    c64_t* sys = &core->sys;
    const uint8_t* p = mem_readptr(&sys->mem_cpu, addr);
    return (p >= sys->exp_roml && p < sys->exp_roml + sizeof(sys->exp_roml)) ||
           (p >= sys->exp_romh && p < sys->exp_romh + sizeof(sys->exp_romh));
}

// The generated function for the instruction being fetched at addr, or NULL. Several
// entries can share an address (code loaded or banked in over other code); entries
// with folded cartridge bytes only count while the cartridge is what the CPU sees.
static bb_rc_fn rc_lookup(core_t* core, uint16_t addr, uint8_t op) {
    uint32_t i = core->rc_first[addr];
    if (!i) return NULL;
    const bb_rc_program* p = core->rc_prog;
    for (i--; i < p->count && p->addr[i] == addr; i++) {
        if (p->opcode[i] != op) continue;
        if ((p->flags[i] & BB_RC_FOLDED) && !rc_cart_visible(core, addr)) continue;
        return p->fn[i];
    }
    return NULL;
}

// At an opcode fetch: run generated instructions while allowed. False if none ran.
static bool rc_run(core_t* core, uint64_t* io_pins) {
    m6502_t* c = &core->sys.cpu;
    bb_rc r = { .machine = core, .pins = *io_pins };
    r.cpu = (bb_rc_cpu){ c->A, c->X, c->Y, c->S, c->P, c->bcd_enabled };
    const uint32_t start = core->frame_cycle;
    bool ran = false;
    while (r.pins & M6502_SYNC) {
        const uint16_t a = M6502_GET_ADDR(r.pins);
        const bb_rc_fn fn = rc_lookup(core, a, M6502_GET_DATA(r.pins));
        if (!fn) {
            core->rc_why = CORE_RC_WHY_NO_CODE;
            // Only real fetches (the coverage hook saw them; not the reset sequence).
            if (core->rc_misses && (!core->coverage || core->coverage[a]) && core->rc_misses[a] != UINT32_MAX) {
                core->rc_misses[a]++;
            }
            break;
        }
        if (core->cycles_per_frame - core->frame_cycle <= CORE_RC_MARGIN) {
            core->rc_why = CORE_RC_WHY_FRAME_END;
            break;
        }
        r.pins = rc_prologue(core, r.cpu.P, r.pins);
        if ((c->irq_pip & 0x400) || (c->nmi_pip & 0xFC00) || (r.pins & M6502_RES)) {
            core->rc_why = CORE_RC_WHY_INTERRUPT;
            break;
        }
        c->irq_pip &= 0x3FF;    // what the interpreter's SYNC step does
        c->nmi_pip &= 0x3FF;
        fn(&r);
        ran = true;
    }
    c->A = r.cpu.A; c->X = r.cpu.X; c->Y = r.cpu.Y; c->S = r.cpu.S; c->P = r.cpu.P;
    c->PC = M6502_GET_ADDR(r.pins);
    *io_pins = r.pins;
    core->rc_cycles += core->frame_cycle - start;
    return ran;
}

void core_run_frame(core_t* core) {
    c64_t* sys = &core->sys;
    // Joystick state is latched once per frame for determinism.
    c64_joystick(sys, core->joy[0], core->joy[1]);
    // Exact cycle count per frame (c64_exec() takes microseconds and would round).
    uint64_t pins = sys->pins;
    core->wevent_count = 0;
    core->wevent_overflow = false;
    core->watch_writes = core->wwatch_count > 0;
    core->frame_cycle = 0;
    const bool rc = core->rc_prog && core->rc_match;
    while (core->frame_cycle < core->cycles_per_frame) {
        if (rc) {
            if ((pins & M6502_SYNC) && rc_run(core, &pins)) continue;
            core->rc_interp[core->rc_why]++;
        }
        _c64_tick_devices(sys);
        pins = m6502_tick(&sys->cpu, pins);
        pins = core_after_cpu(core, pins);
    }
    sys->pins = pins;
    kbd_update(&sys->kbd, core->frame_us);
    core->frame_count++;
}

static void rc_update_match(core_t* core) {
    const char* game = core->has_cart ? core->cart_sha1 : core->media_sha1;
    core->rc_match = core->rc_prog && game[0] && !strcmp(core->rc_prog->sha1, game);
    core->dc_match = core->dc_prog && game[0] && !strcmp(core->dc_prog->sha1, game);
    core->dc.active = false;
}

void core_set_media_sha1(core_t* core, const char* sha1) {
    snprintf(core->media_sha1, sizeof(core->media_sha1), "%s", sha1 ? sha1 : "");
    rc_update_match(core);
}

bool core_set_recomp(core_t* core, const bb_rc_program* prog, char* why, size_t n) {
    if (!prog) {
        free(core->rc_first);
        core->rc_first = NULL;
        core->rc_prog = NULL;
        core->rc_match = false;
        return true;
    }
    if (prog->abi != BB_RC_ABI_VERSION) {
        snprintf(why, n, "recompiled code uses ABI %u, this launcher %u", (unsigned)prog->abi, BB_RC_ABI_VERSION);
        return false;
    }
    uint32_t* first = calloc(0x10000, sizeof(uint32_t));
    if (!first) {
        snprintf(why, n, "out of memory");
        return false;
    }
    for (uint32_t i = prog->count; i-- > 0;) {
        if (i + 1 < prog->count && prog->addr[i] > prog->addr[i + 1]) {
            free(first);
            snprintf(why, n, "the recompiled code's table isn't sorted");
            return false;
        }
        first[prog->addr[i]] = i + 1;
    }
    core_set_recomp(core, NULL, NULL, 0);
    core->rc_prog = prog;
    core->rc_first = first;
    rc_update_match(core);
    if (!core->rc_match) {
        if (core->has_cart) {
            snprintf(why, n, "the cartridge data (%s) isn't the game the code was generated from (%s)",
                     core->cart_sha1, prog->sha1);
        } else if (core->media_sha1[0]) {
            snprintf(why, n, "the disk or tape (%s) isn't the game the code was generated from (%s)",
                     core->media_sha1, prog->sha1);
        } else {
            snprintf(why, n, "no game loaded (code is for %s)", prog->sha1);
        }
        return false;
    }
    return true;
}

bool core_recomp_active(const core_t* core) {
    return core->rc_prog && core->rc_match;
}

uint64_t core_recomp_cycles(const core_t* core) {
    return core->rc_cycles;
}

bool core_set_overrides(core_t* core, const bb_dc_program* prog, char* why, size_t n) {
    free(core->dc_index);
    free(core->dc_stats);
    core->dc_index = NULL;
    core->dc_stats = NULL;
    core->dc_prog = NULL;
    core->dc_match = false;
    core->dc.active = false;
    if (!prog) return true;
    if (prog->abi != BB_DC_ABI_VERSION) {
        snprintf(why, n, "the overrides use ABI %u, this launcher %u", (unsigned)prog->abi, BB_DC_ABI_VERSION);
        return false;
    }
    core->dc_index = calloc(0x10000, sizeof(uint16_t));
    core->dc_stats = calloc(prog->count ? prog->count : 1, sizeof(core_override_stats_t));
    if (!core->dc_index || !core->dc_stats || prog->count >= 0xFFFF) {
        snprintf(why, n, "out of memory");
        core_set_overrides(core, NULL, NULL, 0);
        return false;
    }
    for (uint32_t i = 0; i < prog->count; i++) {
        const bb_dc_override* o = &prog->list[i];
        if (!o->fn || core->dc_index[o->addr]) {
            snprintf(why, n, "override %s at $%04X: %s", o->name ? o->name : "?", o->addr,
                     o->fn ? "a second override for the same address" : "no function");
            core_set_overrides(core, NULL, NULL, 0);
            return false;
        }
        core->dc_index[o->addr] = (uint16_t)(i + 1);
        core->dc_stats[i].addr = o->addr;
        core->dc_stats[i].name = o->name ? o->name : "";
    }
    core->dc_prog = prog;
    rc_update_match(core);
    if (!core->dc_match) {
        snprintf(why, n, "the overrides are for game %s, not the one loaded", prog->sha1);
        return false;
    }
    return true;
}

int core_override_count(const core_t* core) {
    return core->dc_prog ? (int)core->dc_prog->count : 0;
}

const core_override_stats_t* core_override_stats(const core_t* core, int i) {
    return core->dc_stats && i >= 0 && i < core_override_count(core) ? &core->dc_stats[i] : NULL;
}

core_recomp_stats_t core_recomp_stats(const core_t* core) {
    return (core_recomp_stats_t){
        .generated = core->rc_cycles,
        .no_code = core->rc_interp[CORE_RC_WHY_NO_CODE],
        .frame_end = core->rc_interp[CORE_RC_WHY_FRAME_END],
        .interrupt = core->rc_interp[CORE_RC_WHY_INTERRUPT],
    };
}

bool core_recomp_misses_enable(core_t* core, bool on) {
    if (on && !core->rc_misses) core->rc_misses = calloc(CORE_COVERAGE_SIZE, sizeof(uint32_t));
    if (!on) {
        free(core->rc_misses);
        core->rc_misses = NULL;
    }
    return !on || core->rc_misses;
}

const uint32_t* core_recomp_misses(const core_t* core) {
    return core->rc_misses;
}

void core_recomp_misses_clear(core_t* core) {
    if (core->rc_misses) memset(core->rc_misses, 0, CORE_COVERAGE_SIZE * sizeof(uint32_t));
}

int core_memory_config(const core_t* core) {
    const c64_t* sys = &core->sys;
    return (sys->cpu_port & 7) | (sys->exp_exrom ? 8 : 0) | (sys->exp_game ? 16 : 0);
}

bool core_coverage_enable(core_t* core, bool on) {
    if (on && !core->coverage) {
        core->coverage = calloc(CORE_COVERAGE_SIZE, sizeof(uint32_t));
        core->coverage_ops = calloc(CORE_COVERAGE_OPS_SIZE, 1);
        if (core->coverage && core->coverage_ops) return true;
    } else if (on) {
        return true;
    }
    free(core->coverage);
    free(core->coverage_ops);
    core->coverage = NULL;
    core->coverage_ops = NULL;
    return !on;
}

const uint32_t* core_coverage(const core_t* core) {
    return core->coverage;
}

const uint8_t* core_coverage_opcodes(const core_t* core) {
    return core->coverage_ops;
}

void core_coverage_clear(core_t* core) {
    if (core->coverage) memset(core->coverage, 0, CORE_COVERAGE_SIZE * sizeof(uint32_t));
    if (core->coverage_ops) memset(core->coverage_ops, 0, CORE_COVERAGE_OPS_SIZE);
}

uint64_t core_cycle_count(const core_t* core) {
    return core->frame_count * core->cycles_per_frame;
}

uint64_t core_frame_count(const core_t* core) {
    return core->frame_count;
}

double core_frame_rate(const core_t* core) {
    return (double)core->sys.freq_hz / (double)core->cycles_per_frame;
}

uint32_t core_cycles_per_frame(const core_t* core) {
    return core->cycles_per_frame;
}

core_video_t core_video(const core_t* core) {
    chips_display_info_t info = c64_display_info((c64_t*)&core->sys);
    return (core_video_t){
        .pixels = (const uint8_t*)info.frame.buffer.ptr,
        .width = info.frame.dim.width,
        .height = info.frame.dim.height,
        .screen_x = info.screen.x,
        .screen_y = info.screen.y,
        .screen_w = info.screen.width,
        .screen_h = info.screen.height,
        .display_x = info.screen.x + (core->ntsc ? CORE_NTSC_DISPLAY_X : CORE_PAL_DISPLAY_X),
        .display_y = info.screen.y + (core->ntsc ? CORE_NTSC_DISPLAY_Y : CORE_PAL_DISPLAY_Y),
        .display_w = 320,
        .display_h = 200,
        .pixel_aspect = core->ntsc ? CORE_NTSC_PIXEL_ASPECT : CORE_PAL_PIXEL_ASPECT,
    };
}

void core_set_joystick(core_t* core, int port, uint8_t mask) {
    if (port == 1 || port == 2) {
        core->joy[port - 1] = mask & 0x1F;
    }
}

void core_key_down(core_t* core, int key) {
    c64_key_down(&core->sys, key);
}

void core_key_up(core_t* core, int key) {
    c64_key_up(&core->sys, key);
}

bool core_insert_cart(core_t* core, const cart_t* cart) {
    if (!cart) {
        return false;
    }
    bool exrom, game;
    switch (cart->mode) {
        case CART_MODE_8K:      exrom = true;  game = false; break;
        case CART_MODE_16K:     exrom = true;  game = true;  break;
        case CART_MODE_ULTIMAX: exrom = false; game = true;  break;
        default: return false;
    }
    c64_set_expansion(&core->sys, exrom, game, cart->roml, cart->romh);
    core->has_cart = true;
    // Recompiled code is only valid for the exact bytes it was generated from.
    const size_t size = cart_data_size(cart);
    uint8_t* data = malloc(size ? size : 1);
    if (data) {
        cart_data_get(cart, data);
        sha1_hex(data, size, core->cart_sha1);
        free(data);
    } else {
        core->cart_sha1[0] = 0;
    }
    rc_update_match(core);
    core_reset(core);
    return true;
}

void core_remove_cart(core_t* core) {
    c64_set_expansion(&core->sys, false, false, NULL, NULL);
    core->has_cart = false;
    core->cart_sha1[0] = 0;
    rc_update_match(core);
    core_reset(core);
}

bool core_has_cart(const core_t* core) {
    return core->has_cart;
}

static uint64_t fnv1a(uint64_t h, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

// ---- save states ----
// Layout: header, then c64_t from chips' snapshot with the ROM arrays zeroed and
// the tape buffer (8 MB, at the end of c1530_t) left out.
typedef struct {
    uint64_t layout;
    uint64_t frame_count;
    uint8_t joy[2];
    uint8_t has_cart, load_rts, has_1541;
    int32_t prev_sync;
    uint32_t tape_size;
    uint32_t watch_hits[CORE_MAX_WATCHES];
} core_state_hdr_t;

#define STATE_TAPE_OFF (offsetof(c64_t, c1530) + offsetof(c1530_t, buf))
#define STATE_TAPE_END (STATE_TAPE_OFF + sizeof(((c1530_t*)0)->buf))
#define STATE_SYS_BYTES (sizeof(c64_t) - (STATE_TAPE_END - STATE_TAPE_OFF))

static c64_t state_tmp;     // snapshots are big (the tape buffer): not on the stack

size_t core_state_size(void) {
    return sizeof(core_state_hdr_t) + STATE_SYS_BYTES;
}

uint64_t core_state_layout(void) {
    // Changes whenever the snapshot format, struct sizes or field positions change.
    const uint64_t parts[] = {
        C64_SNAPSHOT_VERSION, sizeof(c64_t), sizeof(void*), sizeof(core_state_hdr_t),
        offsetof(c64_t, cpu), offsetof(c64_t, cia_1), offsetof(c64_t, cia_2), offsetof(c64_t, vic),
        offsetof(c64_t, sid), offsetof(c64_t, kbd), offsetof(c64_t, mem_cpu), offsetof(c64_t, mem_vic),
        offsetof(c64_t, c1530), offsetof(c64_t, ram), offsetof(c64_t, fb), offsetof(c64_t, exp_roml),
        sizeof(m6502_t), sizeof(m6526_t), sizeof(m6569_t), sizeof(m6581_t), sizeof(kbd_t), sizeof(mem_t),
        offsetof(c64_t, c1541), sizeof(c1541_t), sizeof(m6522_t),
        3,  // bump when this file's state code changes meaning
    };
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        for (int b = 0; b < 8; b++) h = (h ^ ((parts[i] >> (8 * b)) & 0xFF)) * 0x100000001B3ull;
    }
    return h;
}

bool core_save_state(core_t* core, uint8_t* buf, size_t size) {
    if (!buf || size != core_state_size()) return false;
    core_state_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.layout = core_state_layout();
    h.frame_count = core->frame_count;
    h.joy[0] = core->joy[0];
    h.joy[1] = core->joy[1];
    h.has_cart = core->has_cart;
    h.has_1541 = core->has_1541;
    h.load_rts = core->load_rts;
    h.prev_sync = core->prev_sync;
    h.tape_size = core->sys.c1530.size;
    memcpy(h.watch_hits, core->watch_hits, sizeof(h.watch_hits));
    c64_save_snapshot(&core->sys, &state_tmp);
    // never store ROM contents
    memset(state_tmp.rom_char, 0, sizeof(state_tmp.rom_char));
    memset(state_tmp.rom_basic, 0, sizeof(state_tmp.rom_basic));
    memset(state_tmp.rom_kernal, 0, sizeof(state_tmp.rom_kernal));
    memset(state_tmp.exp_roml, 0, sizeof(state_tmp.exp_roml));
    memset(state_tmp.exp_romh, 0, sizeof(state_tmp.exp_romh));
    memset(state_tmp.c1541.rom, 0, sizeof(state_tmp.c1541.rom));
    memcpy(buf, &h, sizeof(h));
    const uint8_t* src = (const uint8_t*)&state_tmp;
    memcpy(buf + sizeof(h), src, STATE_TAPE_OFF);
    memcpy(buf + sizeof(h) + STATE_TAPE_OFF, src + STATE_TAPE_END, sizeof(c64_t) - STATE_TAPE_END);
    return true;
}

bool core_load_state(core_t* core, const uint8_t* buf, size_t size) {
    if (!buf || size != core_state_size()) return false;
    core_state_hdr_t h;
    memcpy(&h, buf, sizeof(h));
    if (h.layout != core_state_layout() || (bool)h.has_cart != core->has_cart ||
        (bool)h.has_1541 != core->has_1541 ||
        h.tape_size != core->sys.c1530.size) {
        return false;
    }
    uint8_t* dst = (uint8_t*)&state_tmp;
    memcpy(dst, buf + sizeof(h), STATE_TAPE_OFF);
    memcpy(dst + STATE_TAPE_END, buf + sizeof(h) + STATE_TAPE_OFF, sizeof(c64_t) - STATE_TAPE_END);
    // ROMs and the tape image come from this machine
    const c64_t* sys = &core->sys;
    memcpy(state_tmp.rom_char, sys->rom_char, sizeof(sys->rom_char));
    memcpy(state_tmp.rom_basic, sys->rom_basic, sizeof(sys->rom_basic));
    memcpy(state_tmp.rom_kernal, sys->rom_kernal, sizeof(sys->rom_kernal));
    memcpy(state_tmp.exp_roml, sys->exp_roml, sizeof(sys->exp_roml));
    memcpy(state_tmp.exp_romh, sys->exp_romh, sizeof(sys->exp_romh));
    memcpy(state_tmp.c1541.rom, sys->c1541.rom, sizeof(sys->c1541.rom));
    memcpy(state_tmp.c1530.buf, sys->c1530.buf, sys->c1530.size);
    if (!c64_load_snapshot(&core->sys, C64_SNAPSHOT_VERSION, &state_tmp)) return false;
    memset(core->sys.kbd.key_buffer, 0, sizeof(core->sys.kbd.key_buffer));
    core_register_keys(&core->sys);     // states from older launchers lack some key codes
    core->frame_count = h.frame_count;
    core->joy[0] = h.joy[0];
    core->joy[1] = h.joy[1];
    core->load_rts = h.load_rts;
    core->prev_sync = h.prev_sync;
    memcpy(core->watch_hits, h.watch_hits, sizeof(core->watch_hits));
    return true;
}

uint64_t core_fingerprint(core_t* core) {
    m6502_t* cpu = &core->sys.cpu;
    const uint16_t pc = m6502_pc(cpu);
    const uint8_t regs[] = { (uint8_t)pc, (uint8_t)(pc >> 8), m6502_a(cpu), m6502_x(cpu), m6502_y(cpu),
                             m6502_s(cpu), m6502_p(cpu) };
    uint64_t h = 0xCBF29CE484222325ull;
    h = fnv1a(h, core->sys.ram, sizeof(core->sys.ram));
    h = fnv1a(h, core->sys.color_ram, sizeof(core->sys.color_ram));
    if (core->has_1541) {
        const uint16_t dpc = m6502_pc(&core->sys.c1541.cpu);
        const uint8_t dregs[] = { (uint8_t)dpc, (uint8_t)(dpc >> 8), (uint8_t)core->sys.c1541.halftrack };
        h = fnv1a(h, core->sys.c1541.ram, sizeof(core->sys.c1541.ram));
        h = fnv1a(h, dregs, sizeof(dregs));
    }
    return fnv1a(h, regs, sizeof(regs));
}

uint8_t core_ram_read(const core_t* core, uint16_t addr) {
    return core->sys.ram[addr];
}

void core_ram_write(core_t* core, uint16_t addr, uint8_t value) {
    core->sys.ram[addr] = value;
}

void core_set_file_loader(core_t* core, core_file_fn fn, void* user_data) {
    core->file_fn = fn;
    core->file_user = user_data;
}

uint32_t core_files_loaded(const core_t* core) {
    return core->files_loaded;
}

bool core_insert_tape(core_t* core, const uint8_t* tap, size_t size) {
    if (!tap || size == 0) return false;
    if (!c1530_insert_tape(&core->sys.c1530, (chips_range_t){ .ptr = (void*)tap, .size = size })) {
        core_remove_tape(core);
        return false;
    }
    core->tape = tap;
    core->tape_size = size;
    return true;
}

void core_remove_tape(core_t* core) {
    c1530_remove_tape(&core->sys.c1530);
    core->tape = NULL;
    core->tape_size = 0;
}

// Workaround: c1530_play() also forces the motor on, but on a real C64 the motor
// is switched by the CPU port (bit 5), so pressing PLAY only closes the sense switch.
void core_tape_play(core_t* core) {
    core->sys.cas_port &= (uint8_t)~C64_CASPORT_SENSE;
}

void core_tape_stop(core_t* core) {
    core->sys.cas_port |= C64_CASPORT_SENSE;
}

bool core_tape_motor_on(const core_t* core) {
    return 0 == (core->sys.cas_port & C64_CASPORT_MOTOR);
}

bool core_tape_at_end(const core_t* core) {
    const c1530_t* t = &core->sys.c1530;
    return t->size > 0 && t->pos >= t->size && t->pulse_count == 0;
}

int core_add_watch(core_t* core, uint16_t pc) {
    if (core->num_watches >= CORE_MAX_WATCHES) return -1;
    core->watch_pc[core->num_watches] = pc;
    core->watch_hits[core->num_watches] = 0;
    return core->num_watches++;
}

uint32_t core_watch_hits(const core_t* core, int id) {
    return (id >= 0 && id < core->num_watches) ? core->watch_hits[id] : 0;
}

void core_watch_write(core_t* core, uint16_t addr, bool on) {
    uint8_t* b = &core->wwatch[addr >> 3];
    const uint8_t bit = (uint8_t)(1u << (addr & 7));
    if (on && !(*b & bit)) { *b |= bit; core->wwatch_count++; }
    if (!on && (*b & bit)) { *b &= (uint8_t)~bit; core->wwatch_count--; }
}

void core_clear_write_watches(core_t* core) {
    memset(core->wwatch, 0, sizeof(core->wwatch));
    core->wwatch_count = 0;
    core->wevent_count = 0;
    core->wevent_overflow = false;
}

int core_write_watch_count(const core_t* core) {
    return core->wwatch_count;
}

const core_write_event_t* core_write_events(const core_t* core, int* count, bool* overflow) {
    if (count) *count = core->wevent_count;
    if (overflow) *overflow = core->wevent_overflow;
    return core->wevents;
}

void core_clear_watches(core_t* core) {
    core->num_watches = 0;
}

// ---- 1541 drive ------------------------------------------------------------------
bool core_has_drive(const core_t* core) {
    return core->has_1541;
}

void core_insert_disk(core_t* core, core_disk_t* disk) {
    core->disk = disk;
    if (!core->has_1541) return;
    c1541_t* d = &core->sys.c1541;
    if (disk) {
        c1541_insert_disc(d, (c1541_disk_t){
            .track = disk->track, .size = disk->size,
            .write_protected = &disk->write_protected, .dirty = &disk->dirty,
        });
    } else {
        c1541_remove_disc(d);
    }
}

bool core_drive_led(const core_t* core) {
    return core->has_1541 && core->sys.c1541.led;
}

bool core_drive_motor(const core_t* core) {
    return core->has_1541 && core->sys.c1541.motor;
}

int core_drive_halftrack(const core_t* core) {
    return core->has_1541 ? core->sys.c1541.halftrack : -1;
}
