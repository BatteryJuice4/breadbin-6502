// Dev tool (docs/decomp.md): checks a game's decomp overrides (BB_DECOMP_SOURCES,
// which define bb_dc_get_program()) against the original code. The game runs on
// seeded random joystick input; at every call of an overridden routine the override
// runs on a private copy of memory and its registers, cycle count and writes are
// compared with what the original does. Built on request:
//   cmake --build <dir> --target decomp_check
// usage: decomp_check GAME.crt [--frames N] [--port 1|2] [--ntsc] [--seed S] [--key-every N]
// Exit code 1 if any compared call differs (the first difference of each is printed).
#include "core/cart.h"
#include "core/core.h"
#include "core/decomp_abi.h"
#include "rom/rom_file.h"
#include "rom/sysroms.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const bb_dc_program* bb_dc_get_program(void);

int main(int argc, char** argv) {
    const char* path = NULL;
    long frames = 20000, key_every = 0;
    int port = 2;
    bool ntsc = false;
    unsigned long seed = 1;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--frames") && v) { frames = atol(v); i++; }
        else if (!strcmp(a, "--port") && v) { port = atoi(v); i++; }
        else if (!strcmp(a, "--seed") && v) { seed = strtoul(v, NULL, 0); i++; }
        else if (!strcmp(a, "--key-every") && v) { key_every = atol(v); i++; }
        else if (!strcmp(a, "--ntsc")) ntsc = true;
        else if (a[0] != '-' && !path) path = a;
        else { fprintf(stderr, "usage: decomp_check GAME.crt [--frames N] [--port 1|2] [--ntsc] [--seed S] [--key-every N]\n"); return 2; }
    }
    if (!path) return 2;
    char err[256];
    static cart_t cart;
    if (!rom_load_cart(path, 0, &cart, err, sizeof(err))) { fprintf(stderr, "%s\n", err); return 1; }
    static sysroms_t roms;
    sysroms_load_default(&roms);
    core_t* c = core_create(&(core_desc_t){
        .video_std = ntsc ? CORE_VIDEO_NTSC : CORE_VIDEO_PAL,
        .rom_kernal = roms.kernal, .rom_kernal_size = sizeof(roms.kernal),
        .rom_basic = roms.basic, .rom_basic_size = sizeof(roms.basic),
        .rom_chargen = roms.chargen, .rom_chargen_size = sizeof(roms.chargen),
    });
    if (!c) return 1;
    core_insert_cart(c, &cart);
    if (!core_set_overrides(c, bb_dc_get_program(), err, sizeof(err))) {
        fprintf(stderr, "overrides refused: %s\n", err);
        return 1;
    }
    uint32_t rng = (uint32_t)seed | 1u;
    uint8_t joy = 0;
    for (long f = 0; f < frames; f++) {
        if (f % 20 == 0) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; joy = (uint8_t)(rng & 0x1F); }
        core_set_joystick(c, port, joy);
        if (key_every && f % key_every == 0) core_key_down(c, CORE_KEY_F1);
        if (key_every && f % key_every == 5) core_key_up(c, CORE_KEY_F1);
        core_run_frame(c);
    }
    int bad = 0;
    printf("%-24s %-6s %9s %9s %9s  %s\n", "routine", "addr", "calls", "compared", "matched", "not compared (interrupt/DMA/IO/other)");
    for (int i = 0; i < core_override_count(c); i++) {
        const core_override_stats_t* s = core_override_stats(c, i);
        printf("%-24s $%04X  %9u %9u %9u  %u/%u/%u/%u\n", s->name, s->addr, s->calls, s->checked, s->matched,
               s->skipped_interrupt, s->skipped_dma, s->skipped_io, s->skipped_other);
        if (s->mismatched) {
            printf("    DIFFERENT in %u calls; first: %s\n", s->mismatched, s->first_mismatch);
            bad = 1;
        }
    }
    core_destroy(c);
    return bad;
}
