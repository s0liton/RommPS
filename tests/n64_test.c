/* gopher64's save names (src/n64.c, n64_gopher_name), on made-up ROMs: the
 * header's name as Rust's str::from_utf8 and its regex leave it, the game id
 * as from_utf8_lossy turns it into text, the SHA-256 in .z64 order whatever
 * the dump's byte order, and the ROM gopher64 picks out of a .zip. Its rules
 * are in gopher64's src/ui/storage.rs (get_game_name, init), its
 * src/device/cart/rom.rs (init, calculate_hash) and its src/device.rs
 * (get_rom_contents, swap_rom).
 *   make unit */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "n64.h"
#include "util.h"
#include "zip.h"

static int failures;
#define CHECK(x)                                                                 \
    do {                                                                         \
        if (!(x)) {                                                              \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);              \
            failures++;                                                          \
        }                                                                        \
    } while (0)

static char root[] = "/tmp/n64_test.XXXXXX";

/* Not a real game: a pattern with a header on it. */
#define ROM_SIZE 0x30010
#define BLANK "                    "
/* sha256 of make_rom(ROM_SIZE, "SUPER MARIO 64      ", "NSM"), from Python's hashlib. */
#define MARIO_SHA "A925A1A48724301A6B4E7429203507218FE38B4E4E132E4CFA5DEFC5B2E823F4"
/* The same with one more byte, 0x5A, on the end. */
#define MARIO_ODD_SHA "ECAF74FCD97C1056209F61F866230A107FE8343A99FCB371D12734638CC393F5"

static unsigned char *make_rom(size_t n, const char *name20, const char *id3) {
    unsigned char *r = malloc(n);
    for (size_t i = 0; i < n; i++) r[i] = (unsigned char)(i * 7 + (i >> 8));
    memcpy(r, "\x80\x37\x12\x40", 4);
    memcpy(r + 0x20, name20, 20);
    memcpy(r + 0x3B, id3, 3);
    return r;
}

/* The dump in another byte order: 2 .v64, 4 .n64. */
static unsigned char *turned(const unsigned char *r, size_t n, int order) {
    unsigned char *t = malloc(n);
    memcpy(t, r, n);
    for (size_t i = 0; i + (size_t)order <= n; i += (size_t)order)
        for (int k = 0; k < order; k++) t[i + (size_t)k] = r[i + (size_t)order - 1 - (size_t)k];
    return t;
}

static const char *at(const char *name) {
    static char p[4][PATH_MAX_LEN];
    static int turn;
    turn = (turn + 1) % 4;
    path_join(p[turn], sizeof p[turn], root, name);
    return p[turn];
}

static void put(const char *name, const void *data, size_t n) {
    const char *p = at(name);
    mkdir_parent(p);
    write_file_atomic(p, data, n);
}

/* The name for a file of ours, or "-1". */
static const char *name_of(const char *file) {
    static char out[256];
    if (n64_gopher_name(at(file), out, sizeof out) != 0) snprintf(out, sizeof out, "-1");
    return out;
}

/* The name for these bytes as a .z64. */
static const char *name_for(const unsigned char *r, size_t n) {
    put("t.z64", r, n);
    return name_of("t.z64");
}

/* Just the part before the hash, for the header tests: a name of 20 bytes
 * and an id of 3, NULs and all (PREFIX counts them). */
#define PREFIX(name20, id3) prefix_for(name20, sizeof name20 - 1, id3, sizeof id3 - 1)
static const char *prefix_for(const char *name20, size_t nl, const char *id3, size_t il) {
    static char out[256];
    if (nl != 20 || il != 3) {
        fprintf(stderr, "test header \"%s\": %zu and %zu bytes, not 20 and 3\n", name20, nl, il);
        failures++;
        return "";
    }
    unsigned char *r = make_rom(0x1000, name20, id3);
    snprintf(out, sizeof out, "%s", name_for(r, 0x1000));
    free(r);
    const size_t l = strlen(out);
    if (l > 65 && out[l - 65] == '-') out[l - 65] = 0;
    return out;
}

static void le(unsigned char *p, uint32_t v, int n) {
    for (int i = 0; i < n; i++) p[i] = (unsigned char)(v >> (8 * i));
}

/* A zip with one stored entry, made by hand (zip_write deflates). */
static void stored_zip(const char *zip, const char *entry, const unsigned char *data, size_t n) {
    const size_t nl = strlen(entry), size = 30 + nl + n + 46 + nl + 22;
    unsigned char *z = calloc(1, size), *c = z + 30 + nl + n, *e = c + 46 + nl;
    const uint32_t crc = (uint32_t)crc32(0L, data, (uInt)n);
    le(z, 0x04034b50, 4);
    le(z + 4, 20, 2);
    le(z + 14, crc, 4);
    le(z + 18, (uint32_t)n, 4);
    le(z + 22, (uint32_t)n, 4);
    le(z + 26, (uint32_t)nl, 2);
    memcpy(z + 30, entry, nl);
    memcpy(z + 30 + nl, data, n);
    le(c, 0x02014b50, 4);
    le(c + 4, 20, 2);
    le(c + 6, 20, 2);
    le(c + 16, crc, 4);
    le(c + 20, (uint32_t)n, 4);
    le(c + 24, (uint32_t)n, 4);
    le(c + 28, (uint32_t)nl, 2);
    memcpy(c + 46, entry, nl);
    le(e, 0x06054b50, 4);
    le(e + 8, 1, 2);
    le(e + 10, 1, 2);
    le(e + 12, (uint32_t)(46 + nl), 4);
    le(e + 16, (uint32_t)(30 + nl + n), 4);
    put(zip, z, size);
    free(z);
}

/* A zip of files put() made, each under its entry name: names[i] holds files[i]. */
static void deflated_zip(const char *zip, const char *const *files, const char *const *names, int count) {
    zip_member m[8];
    char paths[8][PATH_MAX_LEN];
    for (int i = 0; i < count; i++) {
        snprintf(paths[i], sizeof paths[i], "%s", at(files[i]));
        m[i].path = paths[i];
        m[i].name = names[i];
    }
    CHECK(zip_write(at(zip), m, count) == 0);
}

int main(void) {
    if (!mkdtemp(root)) return 1;
    const char *mario = "SUPER MARIO 64-" MARIO_SHA;

    /* The hash in capitals, over the ROM in .z64 order whatever order the dump is in. */
    unsigned char *rom = make_rom(ROM_SIZE, "SUPER MARIO 64      ", "NSM");
    unsigned char *v64 = turned(rom, ROM_SIZE, 2), *n64 = turned(rom, ROM_SIZE, 4);
    put("mario.z64", rom, ROM_SIZE);
    put("mario.v64", v64, ROM_SIZE);
    put("mario.n64", n64, ROM_SIZE);
    CHECK(!strcmp(name_of("mario.z64"), mario));
    CHECK(!strcmp(name_of("mario.v64"), mario));
    CHECK(!strcmp(name_of("mario.n64"), mario));

    /* gopher64 turns a dump around a word at a time and stops on a word cut
     * short; a .z64 is taken as it is, any length. */
    unsigned char *odd = malloc(ROM_SIZE + 2);
    memcpy(odd, rom, ROM_SIZE);
    odd[ROM_SIZE] = 0x5A;
    CHECK(!strcmp(name_for(odd, ROM_SIZE + 1), "SUPER MARIO 64-" MARIO_ODD_SHA));
    memcpy(odd, v64, ROM_SIZE);
    put("odd.v64", odd, ROM_SIZE + 1);
    CHECK(!strcmp(name_of("odd.v64"), "-1"));
    memcpy(odd, n64, ROM_SIZE);
    put("odd.n64", odd, ROM_SIZE + 2);
    CHECK(!strcmp(name_of("odd.n64"), "-1"));
    free(odd);

    /* Not a ROM, too short for a header, not there. */
    put("text.z64", "just some text, not a game at all, long enough for a header", 60);
    CHECK(!strcmp(name_of("text.z64"), "-1"));
    CHECK(!strcmp(name_for(rom, 0x30), "-1"));
    CHECK(!strcmp(name_of("missing.z64"), "-1"));

    /* The header's name: only [a-zA-Z0-9_ -], trimmed both ends. */
    CHECK(!strcmp(PREFIX("  Zelda: Ocarina!   ", "CZL"), "Zelda Ocarina"));
    CHECK(!strcmp(PREFIX("F-ZERO X_\0\0\0\0\0\0\0\0\0\0\0", "CFZ"), "F-ZERO X_"));
    CHECK(!strcmp(PREFIX("Pok\xC3\xA9mon Stadium    ", "CPS"), "Pokmon Stadium"));
    CHECK(!strcmp(PREFIX("!!!!  ?? ** ..  ::  ", "NSM"), "NSM"));
    CHECK(!strcmp(PREFIX("\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", "NSM"), "NSM"));

    /* Not UTF-8 by Rust's rules (no overlongs, surrogates or past U+10FFFF,
     * nothing cut short): no name, the game id instead. */
    CHECK(!strcmp(PREFIX("ABC\xC0\x80               ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xC1\xBF               ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xE0\x80\x80              ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xE0\x9F\xBF              ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xED\xA0\x80              ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xED\xBF\xBF              ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xF0\x80\x80\x80             ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xF0\x8F\xBF\xBF             ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xF4\x90\x80\x80             ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xF5\x80\x80\x80             ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC\xFF                ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABC \x80               ", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABCDEFGHIJKLMNOPQRS\xC3", "NZL"), "NZL"));
    CHECK(!strcmp(PREFIX("ABCDEFGHIJKLMNOPQ\xF0\x90\x80", "NZL"), "NZL"));
    /* The edges of what is UTF-8: a name. */
    CHECK(!strcmp(PREFIX("ABC\xC2\x80               ", "NZL"), "ABC"));
    CHECK(!strcmp(PREFIX("ABC\xE0\xA0\x80              ", "NZL"), "ABC"));
    CHECK(!strcmp(PREFIX("ABC\xED\x9F\xBF              ", "NZL"), "ABC"));
    CHECK(!strcmp(PREFIX("ABC\xEE\x80\x80              ", "NZL"), "ABC"));
    CHECK(!strcmp(PREFIX("ABC\xF0\x90\x80\x80             ", "NZL"), "ABC"));
    CHECK(!strcmp(PREFIX("ABC\xF4\x8F\xBF\xBF             ", "NZL"), "ABC"));
    CHECK(!strcmp(PREFIX("ABCDEFGHIJKLMNOPQR\xC3\xA9", "NZL"), "ABCDEFGHIJKLMNOPQR"));

    /* The game id, from_utf8_lossy: a U+FFFD for each bad sequence, as long
     * as the bytes still fit one; "UNK" with a NUL in it. */
    CHECK(!strcmp(PREFIX(BLANK, "NSM"), "NSM"));
    CHECK(!strcmp(PREFIX(BLANK, "A\0B"), "UNK"));
    CHECK(!strcmp(PREFIX(BLANK, "\0\0\0"), "UNK"));
    CHECK(!strcmp(PREFIX(BLANK, "N-/"), "N-/"));
    CHECK(!strcmp(PREFIX(BLANK, "\xC3\xA9X"), "\xC3\xA9X"));
    CHECK(!strcmp(PREFIX(BLANK, "A\xFF" "B"), "A\xEF\xBF\xBD" "B"));
    CHECK(!strcmp(PREFIX(BLANK, "\xE0\x80" "A"), "\xEF\xBF\xBD\xEF\xBF\xBD" "A"));
    CHECK(!strcmp(PREFIX(BLANK, "\xE1\x80" "A"), "\xEF\xBF\xBD" "A"));
    CHECK(!strcmp(PREFIX(BLANK, "\xF0\x90\x80"), "\xEF\xBF\xBD"));
    CHECK(!strcmp(PREFIX(BLANK, "\xED\xA0\x80"), "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"));
    CHECK(!strcmp(PREFIX(BLANK, "\xC0\xAF" "A"), "\xEF\xBF\xBD\xEF\xBF\xBD" "A"));
    CHECK(!strcmp(PREFIX(BLANK, "AB\xC3"), "AB\xEF\xBF\xBD"));
    CHECK(!strcmp(PREFIX("ABC\xE0\x80\x80              ", "\xF4\x90\x80"),
                  "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"));

    /* A .zip: the first entry, in the zip's order, with one of gopher64's
     * ROM extensions exactly as it lists them (n64 v64 z64 bin, or in
     * capitals), whatever is in it. The zip's own extension in any case. */
    unsigned char *other = make_rom(ROM_SIZE, "SOMETHING ELSE      ", "NXX");
    put("other.z64", other, ROM_SIZE);
    put("readme.txt", "a readme", 8);
    {
        const char *files[] = {"readme.txt", "other.z64", "other.z64", "mario.n64", "other.z64"};
        const char *names[] = {"readme.txt", "Mixed.Bin", ".z64", "roms\\sub/./Mario.N64", "next.z64"};
        deflated_zip("pack.ZIP", files, names, 5);
        CHECK(!strcmp(name_of("pack.ZIP"), mario));
    }
    {
        const char *files[] = {"mario.v64", "other.z64"};
        const char *names[] = {"a/b/../game.v64", "next.z64"};
        deflated_zip("up.zip", files, names, 2);
        CHECK(!strcmp(name_of("up.zip"), mario));
    }
    /* Its pick isn't a ROM, or it climbs out of the zip (gopher64 stops on
     * both), or there's no pick: no name. */
    {
        const char *files[] = {"readme.txt", "mario.z64"};
        const char *names[] = {"notes.bin", "mario.z64"};
        deflated_zip("junk.zip", files, names, 2);
        CHECK(!strcmp(name_of("junk.zip"), "-1"));
    }
    {
        const char *files[] = {"readme.txt", "mario.z64"};
        const char *names[] = {"../readme.txt", "mario.z64"};
        deflated_zip("climb.zip", files, names, 2);
        CHECK(!strcmp(name_of("climb.zip"), "-1"));
    }
    {
        const char *files[] = {"readme.txt", "mario.z64"};
        const char *names[] = {"readme.txt", "mario.rom"};
        deflated_zip("none.zip", files, names, 2);
        CHECK(!strcmp(name_of("none.zip"), "-1"));
    }
    /* Stored, not deflated. */
    stored_zip("stored.zip", "Super Mario 64 (USA).z64", rom, ROM_SIZE);
    CHECK(!strcmp(name_of("stored.zip"), mario));
    /* A zip with "zip" in its name but not as its extension is read as a ROM. */
    put("mario.zip.z64", rom, ROM_SIZE);
    CHECK(!strcmp(name_of("mario.zip.z64"), mario));
    /* A .7z isn't read here. */
    put("mario.7z", rom, ROM_SIZE);
    CHECK(!strcmp(name_of("mario.7z"), "-1"));

    /* SRAM: gopher64's .sra has the console's byte order, the .srm each word
     * turned around; the other way and back gives the same .srm. Mupen64Plus's
     * .sra is the .srm's. (0x48800: EEPROM, four paks, SRAM, flash.) */
    {
        enum { BLOB = 0x48800, SRAM_AT = 0x800 + 4 * 0x8000, SRAM = 0x8000 };
        unsigned char *blob = malloc(BLOB);
        memset(blob, 0xFF, BLOB);
        for (size_t i = 0; i < SRAM; i++) blob[SRAM_AT + i] = (unsigned char)(i * 13 + (i >> 7));
        memcpy(blob + SRAM_AT, "\x98\x00\x00\x00\x5a\x21\x10\x09" "ADLE", 12);
        put("saves/game.srm", blob, BLOB);
        char dir[PATH_MAX_LEN], sra[PATH_MAX_LEN], srm[PATH_MAX_LEN];
        str_copy(dir, sizeof dir, at("split"));
        str_copy(srm, sizeof srm, at("saves/game.srm"));
        path_join(sra, sizeof sra, dir, "NAME.sra");
        CHECK(n64_unfold(dir, "NAME", srm, 1, 1) == 1);
        size_t len = 0;
        char *got = read_file(sra, &len);
        CHECK(got && len == SRAM && !memcmp(got, "\x00\x00\x00\x98\x09\x10\x21\x5a" "ELDA", 12));
        free(got);
        /* Saved again by the emulator: back into a .srm that isn't there yet. */
        str_copy(srm, sizeof srm, at("saves/back.srm"));
        CHECK(n64_fold(dir, "NAME", srm, 1) == 1);
        got = read_file(srm, &len);
        CHECK(got && len == BLOB && !memcmp(got + SRAM_AT, blob + SRAM_AT, SRAM));
        free(got);
        str_copy(srm, sizeof srm, at("saves/game.srm"));
        CHECK(n64_unfold(dir, "NAME", srm, 1, 0) == 1);
        got = read_file(sra, &len);
        CHECK(got && len == SRAM && !memcmp(got, blob + SRAM_AT, SRAM));
        free(got);
        /* Flash the same way (Majora's Mask): .fla turned, the .srm's back. */
        enum { FLASH_AT = SRAM_AT + SRAM, FLASH = 0x20000 };
        memset(blob, 0xFF, BLOB);
        memcpy(blob + FLASH_AT, "\x11\x22\x33\x44\x55\x66\x77\x88", 8);
        put("saves/flash.srm", blob, BLOB);
        str_copy(srm, sizeof srm, at("saves/flash.srm"));
        char fla[PATH_MAX_LEN];
        path_join(fla, sizeof fla, dir, "MM.fla");
        CHECK(n64_unfold(dir, "MM", srm, 1, 1) == 1);
        got = read_file(fla, &len);
        CHECK(got && len == FLASH && !memcmp(got, "\x44\x33\x22\x11\x88\x77\x66\x55", 8));
        free(got);
        str_copy(srm, sizeof srm, at("saves/flash-back.srm"));
        CHECK(n64_fold(dir, "MM", srm, 1) == 1);
        got = read_file(srm, &len);
        CHECK(got && len == BLOB && !memcmp(got + FLASH_AT, blob + FLASH_AT, FLASH));
        free(got);
        free(blob);
    }

    free(rom);
    free(v64);
    free(n64);
    free(other);
    char cmd[PATH_MAX_LEN + 16];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    if (system(cmd) != 0) fprintf(stderr, "could not remove %s\n", root);
    if (failures) fprintf(stderr, "%d failure(s)\n", failures);
    else printf("n64: ok\n");
    return failures != 0;
}
