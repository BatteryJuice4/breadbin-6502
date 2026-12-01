// Decomp overrides in check mode (core_set_overrides, decomp_abi.h): a test cartridge
// calls a small routine in a loop; a correct override must match every compared call,
// wrong ones (one cycle off, a missing write) must be caught with a clear message, and
// checking must never change the emulation.
#include "core/cart.h"
#include "core/core.h"
#include "core/decomp_abi.h"
#include "rom/sha1.h"
#include "rom/sysroms.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); failures++; } } while (0)

// $8009 sei / lda #$0b / sta $d011 (screen off: no bad lines)
// $8010 jsr $8020 / inc $10 / jmp $8010
// $8020 lda $10 / clc / adc #$05 / sta $11 / pha / pla / ldx $10 / rts   (26 cycles)
static const uint8_t boot[] = {
    0x78, 0xA9, 0x0B, 0x8D, 0x11, 0xD0,
    0x20, 0x20, 0x80, 0xE6, 0x10, 0x4C, 0x0F, 0x80,
};
static const uint8_t routine[] = { 0xA5, 0x10, 0x18, 0x69, 0x05, 0x85, 0x11, 0x48, 0x68, 0xA6, 0x10, 0x60 };

static uint8_t nz(uint8_t p, uint8_t v) {
    p &= (uint8_t)~(BB_DC_N | BB_DC_Z);
    return (uint8_t)(p | (v & 0x80) | (v ? 0 : BB_DC_Z));
}

static void add_five(bb_dc* m) {
    const uint8_t v = bb_dc_read(m, 0x10);
    const unsigned r = v + 5u;
    m->a = (uint8_t)r;
    m->p &= (uint8_t)~(BB_DC_C | BB_DC_V);
    if (r > 0xFF) m->p |= BB_DC_C;
    if ((v ^ r) & (5u ^ r) & 0x80) m->p |= BB_DC_V;
    bb_dc_write(m, 0x11, m->a);
    bb_dc_write(m, (uint16_t)(0x100 + m->s), m->a);    // pha (pla puts it back)
    m->x = v;
    m->p = nz(m->p, m->x);
    m->cycles = 3 + 2 + 2 + 3 + 3 + 4 + 3 + 6;
}

static void one_cycle_off(bb_dc* m) {
    add_five(m);
    m->cycles--;
}

static void forgets_push(bb_dc* m) {
    const uint8_t v = bb_dc_read(m, 0x10);
    const unsigned r = v + 5u;
    m->a = (uint8_t)r;
    m->p &= (uint8_t)~(BB_DC_C | BB_DC_V);
    if (r > 0xFF) m->p |= BB_DC_C;
    if ((v ^ r) & (5u ^ r) & 0x80) m->p |= BB_DC_V;
    bb_dc_write(m, 0x11, m->a);
    m->x = v;
    m->p = nz(m->p, m->x);
    m->cycles = 26;
}

static sysroms_t roms;

static core_t* make_core(void) {
    return core_create(&(core_desc_t){
        .video_std = CORE_VIDEO_PAL,
        .rom_kernal = roms.kernal, .rom_kernal_size = sizeof(roms.kernal),
        .rom_basic = roms.basic, .rom_basic_size = sizeof(roms.basic),
        .rom_chargen = roms.chargen, .rom_chargen_size = sizeof(roms.chargen),
    });
}

static const core_override_stats_t* run(const cart_t* cart, const char* sha, bb_dc_fn fn, core_t* plain) {
    static bb_dc_override list[1];
    static bb_dc_program prog;
    list[0] = (bb_dc_override){ 0x8020, "add_five", fn };
    prog = (bb_dc_program){ BB_DC_ABI_VERSION, sha, 1, list };
    core_t* c = make_core();
    core_insert_cart(c, cart);
    char why[256] = "";
    CHECK(core_set_overrides(c, &prog, why, sizeof(why)), "refused: %s", why);
    if (plain) {
        core_reset(plain);
        core_insert_cart(plain, cart);
    }
    for (int f = 0; f < 20; f++) {
        core_run_frame(c);
        if (plain) {
            core_run_frame(plain);
            CHECK(core_fingerprint(c) == core_fingerprint(plain), "checking changed the emulation (frame %d)", f);
        }
    }
    static core_override_stats_t st;
    st = *core_override_stats(c, 0);
    core_destroy(c);
    return &st;
}

int main(void) {
    sysroms_load_default(&roms);
    static uint8_t img[0x2000];
    memset(img, 0xEA, sizeof(img));
    const uint8_t hdr[] = { 0x09, 0x80, 0x09, 0x80, 0xC3, 0xC2, 0xCD, '8', '0' };
    memcpy(img, hdr, sizeof(hdr));
    memcpy(img + 9, boot, sizeof(boot));
    memcpy(img + 0x20, routine, sizeof(routine));
    static cart_t cart;
    char err[256];
    CHECK(cart_from_bin(img, sizeof(img), 0x8000, &cart, err, sizeof(err)), "cart: %s", err);
    char sha[41];
    sha1_hex(img, sizeof(img), sha);
    core_t* plain = make_core();

    const core_override_stats_t* st = run(&cart, sha, add_five, plain);
    printf("add_five: %u calls, %u checked, %u matched, %u skipped (DMA %u, interrupt %u)\n", st->calls, st->checked,
           st->matched, st->skipped_dma + st->skipped_interrupt + st->skipped_io + st->skipped_other,
           st->skipped_dma, st->skipped_interrupt);
    CHECK(st->checked > 1000, "too few calls checked: %u", st->checked);
    CHECK(st->matched == st->checked && !st->mismatched, "correct override mismatched: %s", st->first_mismatch);
    CHECK(st->calls >= st->checked + st->skipped_dma + st->skipped_interrupt, "call accounting");

    st = run(&cart, sha, one_cycle_off, NULL);
    CHECK(st->mismatched == st->checked && st->checked > 0, "wrong cycle count not caught");
    CHECK(strstr(st->first_mismatch, "cycles 25, original 26"), "message: %s", st->first_mismatch);

    st = run(&cart, sha, forgets_push, NULL);
    CHECK(st->mismatched > 0 && strstr(st->first_mismatch, "didn't write $01"), "missing stack write: %s",
          st->first_mismatch);

    // Screen on: bad lines stall the CPU (RDY). Stalled calls aren't compared, the
    // others still match.
    static uint8_t img2[0x2000];
    memcpy(img2, img, sizeof(img2));
    img2[9 + 2] = 0x1B;
    static cart_t cart2;
    CHECK(cart_from_bin(img2, sizeof(img2), 0x8000, &cart2, err, sizeof(err)), "cart: %s", err);
    char sha2[41];
    sha1_hex(img2, sizeof(img2), sha2);
    st = run(&cart2, sha2, add_five, plain);
    printf("add_five, screen on: %u calls, %u checked, %u matched, DMA-stalled %u\n", st->calls, st->checked,
           st->matched, st->skipped_dma);
    CHECK(st->skipped_dma > 0 && st->checked > 0 && st->matched == st->checked, "with DMA: %s", st->first_mismatch);

    // Only for the game it names.
    static bb_dc_override list[1] = { { 0x8020, "add_five", add_five } };
    const bb_dc_program other = { BB_DC_ABI_VERSION, "0123456789012345678901234567890123456789", 1, list };
    core_t* c = make_core();
    core_insert_cart(c, &cart);
    char why[256] = "";
    CHECK(!core_set_overrides(c, &other, why, sizeof(why)) && strstr(why, "not the one loaded"), "other game: %s", why);
    const bb_dc_override dup[2] = { { 0x8020, "a", add_five }, { 0x8020, "b", add_five } };
    const bb_dc_program twice = { BB_DC_ABI_VERSION, sha, 2, dup };
    CHECK(!core_set_overrides(c, &twice, why, sizeof(why)) && strstr(why, "second override"), "duplicate: %s", why);
    core_destroy(c);
    core_destroy(plain);
    if (failures == 0) printf("test_decomp: all passed\n");
    return failures ? 1 : 0;
}
