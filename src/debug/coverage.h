#pragma once
/*
    Coverage maps on disk (see core_coverage() in core/core.h and
    docs/RECOMP_PLAN.md): which addresses ran as code, under which memory
    configuration, for one game (identified by its ROM/media SHA-1). Sessions are
    merged into the same file, so playing (or replaying) more of the game adds to it.

    .bbcov file (version 2): "BBCOV2\n", the SHA-1 as 40 hex characters + "\n",
    CORE_COVERAGE_SIZE masks as 32-bit little-endian values (address order), then
    the opcodes seen: a 32-bit little-endian count N and N records of a 16-bit
    little-endian address + the 32-byte opcode set for it (core_coverage_opcodes()
    layout), ascending addresses. Version 1 files ("BBCOV1\n", no opcode part) still
    load (no opcodes) and are rewritten as version 2 on the next merge.
*/
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// <dir>/<sha1>.bbcov; false if the SHA-1 isn't 40 hex digits or it doesn't fit.
bool coverage_path(const char* dir, const char* sha1, char* out, size_t out_size);
// Loads a map; `map` holds CORE_COVERAGE_SIZE entries, `ops` (may be NULL)
// CORE_COVERAGE_OPS_SIZE bytes. False with err set on a damaged file; false with
// err "" if there's no file.
bool coverage_load(const char* path, char sha1[41], uint32_t* map, uint8_t* ops, char* err, size_t err_size);
// Merges `map` and `ops` (may be NULL) into the file (created if missing; refused if
// it belongs to another SHA-1) and writes it atomically.
bool coverage_merge_save(const char* path, const char* sha1, const uint32_t* map, const uint8_t* ops,
                         char* err, size_t err_size);
// Addresses that ran as code at least once.
uint32_t coverage_count(const uint32_t* map);

// A readable report next to the map (<dir>/<sha1>.txt): what ran this session and,
// in a build with recompiled code, which code the interpreter still had to run and
// why. For the person (or tool) updating a game's recompiled build.
typedef struct {
    const char* title;              // game name for the heading
    const char* sha1;
    const char* launcher_version;
    const char* generator;          // the generated program's generator, NULL: build has none
    const char* recomp_status;      // the launcher's status line for it
    bool recomp_active;
    uint64_t frames;                // emulated this session
    uint64_t generated, no_code, frame_end, interrupt;   // core_recomp_stats() cycles
    const uint32_t* map;            // this session's coverage (CORE_COVERAGE_SIZE masks)
    const uint32_t* misses;         // core_recomp_misses(), may be NULL
    const char* map_path;           // where the map was merged
} coverage_report_t;
// <dir>/<sha1>.txt; false if it doesn't fit.
bool coverage_report_path(const char* dir, const char* sha1, char* out, size_t out_size);
bool coverage_report_write(const char* path, const coverage_report_t* r, char* err, size_t err_size);
// Writes the report text to an open stream (coverage_report_write's body; tests).
void coverage_report_print(FILE* f, const coverage_report_t* r);

#ifdef __cplusplus
}
#endif
