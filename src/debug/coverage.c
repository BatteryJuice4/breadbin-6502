// Coverage maps on disk, see coverage.h.
#include "debug/coverage.h"
#include "core/core.h"
#include "platform/paths.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAGIC_V1 "BBCOV1\n"
#define MAGIC_V2 "BBCOV2\n"
#define MAGIC_LEN 7
#define HEADER_LEN (MAGIC_LEN + 41)
#define MASKS_LEN (CORE_COVERAGE_SIZE * 4)
#define OPS_RECORD 34                       // address + 32-byte opcode set
#define MAX_SIZE (HEADER_LEN + MASKS_LEN + 4 + (size_t)CORE_COVERAGE_SIZE * OPS_RECORD)

static bool sha1_ok(const char* s) {
    if (!s || strlen(s) != 40) return false;
    for (int i = 0; i < 40; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

bool coverage_path(const char* dir, const char* sha1, char* out, size_t out_size) {
    if (!dir || !dir[0] || !sha1_ok(sha1)) return false;
    const int n = snprintf(out, out_size, "%s%c%s.bbcov", dir, platform_path_sep(), sha1);
    return n > 0 && (size_t)n < out_size;
}

static uint32_t get32(const uint8_t* p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

bool coverage_load(const char* path, char sha1[41], uint32_t* map, uint8_t* ops, char* err, size_t err_size) {
    if (err_size) err[0] = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    uint8_t* buf = malloc(MAX_SIZE + 1);
    const size_t n = buf ? fread(buf, 1, MAX_SIZE + 1, f) : 0;
    fclose(f);
    const bool v1 = buf && n >= MAGIC_LEN && !memcmp(buf, MAGIC_V1, MAGIC_LEN);
    const bool v2 = buf && n >= MAGIC_LEN && !memcmp(buf, MAGIC_V2, MAGIC_LEN);
    bool ok = (v1 && n == HEADER_LEN + MASKS_LEN) || (v2 && n >= HEADER_LEN + MASKS_LEN + 4);
    ok = ok && buf[HEADER_LEN - 1] == '\n';
    if (ok) {
        memcpy(sha1, buf + MAGIC_LEN, 40);
        sha1[40] = 0;
        ok = sha1_ok(sha1);
    }
    uint32_t count = 0;
    if (ok && v2) {
        count = get32(buf + HEADER_LEN + MASKS_LEN);
        ok = count <= CORE_COVERAGE_SIZE && n == HEADER_LEN + MASKS_LEN + 4 + (size_t)count * OPS_RECORD;
    }
    if (ok) {
        const uint8_t* p = buf + HEADER_LEN;
        for (size_t i = 0; i < CORE_COVERAGE_SIZE; i++, p += 4) map[i] = get32(p);
        if (ops) memset(ops, 0, CORE_COVERAGE_OPS_SIZE);
        p += 4;
        for (uint32_t i = 0; i < count; i++, p += OPS_RECORD) {
            const uint16_t addr = (uint16_t)(p[0] | p[1] << 8);
            if (ops) memcpy(ops + (size_t)addr * 32, p + 2, 32);
        }
    } else {
        snprintf(err, err_size, "%s isn't a coverage map", path);
    }
    free(buf);
    return ok;
}

bool coverage_merge_save(const char* path, const char* sha1, const uint32_t* map, const uint8_t* ops,
                         char* err, size_t err_size) {
    if (!sha1_ok(sha1)) {
        snprintf(err, err_size, "no game SHA-1 for the coverage map");
        return false;
    }
    uint32_t* old = calloc(CORE_COVERAGE_SIZE, sizeof(uint32_t));
    uint8_t* old_ops = calloc(CORE_COVERAGE_OPS_SIZE, 1);
    uint8_t* buf = malloc(MAX_SIZE);
    if (!old || !old_ops || !buf) {
        free(old);
        free(old_ops);
        free(buf);
        snprintf(err, err_size, "out of memory");
        return false;
    }
    char old_sha[41];
    bool ok = true;
    if (coverage_load(path, old_sha, old, old_ops, err, err_size)) {
        if (strcmp(old_sha, sha1) != 0) {
            snprintf(err, err_size, "%s belongs to another game (%s)", path, old_sha);
            ok = false;
        }
    } else if (err[0]) {
        ok = false;
    }
    if (ok) {
        memcpy(buf, MAGIC_V2, MAGIC_LEN);
        memcpy(buf + MAGIC_LEN, sha1, 40);
        buf[HEADER_LEN - 1] = '\n';
        uint8_t* p = buf + HEADER_LEN;
        for (size_t i = 0; i < CORE_COVERAGE_SIZE; i++, p += 4) put32(p, old[i] | map[i]);
        uint8_t* count_at = p;
        p += 4;
        uint32_t count = 0;
        for (size_t a = 0; a < CORE_COVERAGE_SIZE; a++) {
            uint8_t set[32];
            bool any = false;
            for (int b = 0; b < 32; b++) {
                set[b] = old_ops[a * 32 + b] | (ops ? ops[a * 32 + b] : 0);
                any |= set[b] != 0;
            }
            if (!any) continue;
            p[0] = (uint8_t)a;
            p[1] = (uint8_t)(a >> 8);
            memcpy(p + 2, set, 32);
            p += OPS_RECORD;
            count++;
        }
        put32(count_at, count);
        const size_t size = (size_t)(p - buf);
        char tmp[1100];
        ok = platform_make_parent_dirs(path) && snprintf(tmp, sizeof(tmp), "%s.tmp", path) < (int)sizeof(tmp);
        FILE* f = ok ? fopen(tmp, "wb") : NULL;
        ok = f && fwrite(buf, 1, size, f) == size;
        if (f && fclose(f) != 0) ok = false;
        if (ok) ok = platform_replace_file(tmp, path);
        else if (f) remove(tmp);
        if (!ok) snprintf(err, err_size, "couldn't write %s", path);
    }
    free(old);
    free(old_ops);
    free(buf);
    return ok;
}

uint32_t coverage_count(const uint32_t* map) {
    uint32_t n = 0;
    for (size_t i = 0; i < CORE_COVERAGE_SIZE; i++) n += map[i] != 0;
    return n;
}

// ---- the readable report --------------------------------------------------------

bool coverage_report_path(const char* dir, const char* sha1, char* out, size_t out_size) {
    if (!coverage_path(dir, sha1, out, out_size)) return false;
    char* dot = strrchr(out, '.');
    if (!dot || (size_t)(dot - out) + 5 > out_size) return false;
    strcpy(dot, ".txt");
    return true;
}

// What the CPU saw at addr under memory configuration n (core_memory_config()).
static const char* config_area(uint16_t addr, int n) {
    const bool loram = n & 1, hiram = n & 2, charen = n & 4, exrom = n & 8, game = n & 16;
    if (game && !exrom) {                       // Ultimax: ROML at $8000, ROMH at $E000
        if ((addr >= 0x8000 && addr < 0xA000) || addr >= 0xE000) return "cartridge";
        if (addr >= 0xD000) return "I/O";
        return addr < 0x1000 ? "RAM" : "open bus";
    }
    if (addr >= 0xE000) return hiram ? "KERNAL ROM" : "RAM";
    if (addr >= 0xD000) {
        if (!loram && !hiram) return "RAM";
        return charen ? "I/O" : "character ROM";
    }
    if (addr >= 0xA000) {
        if (exrom && game) return hiram ? "cartridge" : "RAM";      // 16K: ROMH
        return (loram && hiram) ? "BASIC ROM" : "RAM";
    }
    if (addr >= 0x8000 && exrom && loram && hiram) return "cartridge";   // ROML
    return "RAM";
}

static void areas(const coverage_report_t* r, uint16_t first, uint16_t last, char* out, size_t out_size) {
    static const char* const names[] = { "RAM", "KERNAL ROM", "BASIC ROM", "cartridge", "I/O",
                                         "character ROM", "open bus" };
    bool seen[7] = { false };
    for (uint32_t a = first; a <= last; a++) {
        const uint32_t m = r->map ? r->map[a] : 0;
        for (int n = 0; n < 32; n++) {
            if (!(m & (1u << n))) continue;
            const char* s = config_area((uint16_t)a, n);
            for (int i = 0; i < 7; i++) if (!strcmp(s, names[i])) seen[i] = true;
        }
    }
    out[0] = 0;
    for (int i = 0; i < 7; i++) {
        if (!seen[i]) continue;
        const size_t len = strlen(out);
        snprintf(out + len, out_size - len, "%s%s", len ? ", " : "", names[i]);
    }
    if (!out[0]) snprintf(out, out_size, "?");
}

typedef struct { uint16_t first, last; uint32_t addrs; uint64_t runs; } miss_region_t;

static int by_runs(const void* a, const void* b) {
    const miss_region_t* x = a;
    const miss_region_t* y = b;
    if (x->runs != y->runs) return x->runs < y->runs ? 1 : -1;
    return x->first < y->first ? -1 : x->first > y->first;
}

static double pct(uint64_t part, uint64_t all) { return all ? 100.0 * (double)part / (double)all : 0.0; }

void coverage_report_print(FILE* f, const coverage_report_t* r) {
    fprintf(f, "# Code report: %s\n", r->title && r->title[0] ? r->title : "(untitled)");
    fprintf(f, "# Written by Breadbin-6502 %s while recording code. Game SHA-1 %s.\n",
            r->launcher_version ? r->launcher_version : "?", r->sha1 ? r->sha1 : "?");
    fprintf(f, "# Rewritten every time the map is saved; it covers this session only.\n\n");
    const uint32_t ran = r->map ? coverage_count(r->map) : 0;
    fprintf(f, "Session: %llu frames; %u addresses ran as code.\n", (unsigned long long)r->frames, ran);
    if (r->map_path) fprintf(f, "Coverage map (all sessions merged): %s\n", r->map_path);
    if (!r->generator) {
        fprintf(f, "\nThis build has no recompiled code. A recompiled build is generated from the map\n"
                   "(breadbin-recomp gen; see the launcher's docs/recomp.md).\n");
        return;
    }
    fprintf(f, "\nRecompiled code (%s): %s\n", r->generator, r->recomp_status ? r->recomp_status : "");
    const uint64_t interp = r->no_code + r->frame_end + r->interrupt, all = r->generated + interp;
    if (!r->recomp_active || !all) {
        fprintf(f, "It didn't run this session, so there's nothing to compare.\n");
        return;
    }
    fprintf(f, "\nCPU cycles while it was on: %llu\n", (unsigned long long)all);
    fprintf(f, "  %6.2f%%  generated code\n", pct(r->generated, all));
    fprintf(f, "  %6.2f%%  interpreter: no generated code for the instruction (listed below)\n", pct(r->no_code, all));
    fprintf(f, "  %6.2f%%  interpreter: last cycles of a frame (always; frames end mid-instruction)\n", pct(r->frame_end, all));
    fprintf(f, "  %6.2f%%  interpreter: interrupt entry (always)\n", pct(r->interrupt, all));

    if (!r->misses) return;
    // Group addresses with no generated code into regions (gaps of up to 3 bytes:
    // operands between instruction starts).
    miss_region_t* reg = malloc(sizeof(miss_region_t) * (CORE_COVERAGE_SIZE / 2 + 1));
    if (!reg) return;
    size_t n = 0;
    uint64_t total_runs = 0;
    for (uint32_t a = 0; a < CORE_COVERAGE_SIZE; a++) {
        const uint32_t c = r->misses[a];
        if (!c) continue;
        total_runs += c;
        if (n && a - reg[n - 1].last <= 3) {
            reg[n - 1].last = (uint16_t)a;
            reg[n - 1].addrs++;
            reg[n - 1].runs += c;
        } else {
            reg[n++] = (miss_region_t){ (uint16_t)a, (uint16_t)a, 1, c };
        }
    }
    uint32_t addrs = 0;
    for (size_t i = 0; i < n; i++) addrs += reg[i].addrs;
    if (!n) {
        fprintf(f, "\nEvery instruction that ran had generated code.\n");
        free(reg);
        return;
    }
    fprintf(f, "\nInstructions with no generated code: %u at %zu places, run %llu times in all.\n"
               "They're in the coverage map now: rebuilding the recompiled build generates them.\n",
            addrs, n, (unsigned long long)total_runs);
    qsort(reg, n, sizeof(*reg), by_runs);
    const size_t shown = n < 200 ? n : 200;
    fprintf(f, "\n  %-13s  %6s  %12s  %s\n", "addresses", "instr", "runs", "memory");
    for (size_t i = 0; i < shown; i++) {
        char where[96];
        areas(r, reg[i].first, reg[i].last, where, sizeof(where));
        char range[16];
        if (reg[i].first == reg[i].last) snprintf(range, sizeof(range), "$%04X", reg[i].first);
        else snprintf(range, sizeof(range), "$%04X-$%04X", reg[i].first, reg[i].last);
        fprintf(f, "  %-13s  %6u  %12llu  %s\n", range, reg[i].addrs, (unsigned long long)reg[i].runs, where);
    }
    if (shown < n) fprintf(f, "  ... and %zu more places\n", n - shown);
    free(reg);
}

bool coverage_report_write(const char* path, const coverage_report_t* r, char* err, size_t err_size) {
    char tmp[1100];
    bool ok = platform_make_parent_dirs(path) && snprintf(tmp, sizeof(tmp), "%s.tmp", path) < (int)sizeof(tmp);
    FILE* f = ok ? fopen(tmp, "w") : NULL;
    if (f) {
        coverage_report_print(f, r);
        ok = !ferror(f);
        if (fclose(f) != 0) ok = false;
        if (ok) ok = platform_replace_file(tmp, path);
        else remove(tmp);
    } else {
        ok = false;
    }
    if (!ok) snprintf(err, err_size, "couldn't write %s", path);
    return ok;
}
