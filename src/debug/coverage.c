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
