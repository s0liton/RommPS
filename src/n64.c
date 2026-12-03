#include "n64.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "md5.h"
#include "n64_save.h" /* sigil: the regions, and the .srm in and out */
#include "util.h"
#include "zip.h"

/* The files, by region: .mpk holds the four paks, one after another. */
static const char *const EXTS[] = {".eep", ".sra", ".fla", ".mpk"};
#define NEXTS (sizeof EXTS / sizeof *EXTS)

/* A dump's byte order, from its first word: 0 .z64 (as the N64 reads it),
 * 2 .v64 (16-bit words swapped), 4 .n64 (32-bit words reversed), -1 none. */
static int rom_order(const unsigned char *b) {
    if (b[0] == 0x80 && b[1] == 0x37 && b[2] == 0x12 && b[3] == 0x40) return 0;
    if (b[0] == 0x37 && b[1] == 0x80 && b[2] == 0x40 && b[3] == 0x12) return 2;
    if (b[0] == 0x40 && b[1] == 0x12 && b[2] == 0x37 && b[3] == 0x80) return 4;
    return -1;
}

static void to_z64(unsigned char *b, size_t n, int order) {
    for (size_t i = 0; order && i + order <= n; i += (size_t)order)
        for (int k = 0; k < order / 2; k++) {
            const unsigned char t = b[i + k];
            b[i + k] = b[i + order - 1 - k];
            b[i + order - 1 - k] = t;
        }
}

int n64_rom_md5(const char *rom, char out[33]) {
    FILE *fp = fopen(rom, "rb");
    if (!fp) return -1;
    unsigned char *buf = malloc(1 << 16), sum[16];
    romm_md5_CTX ctx;
    romm_md5_Init(&ctx);
    int order = -2;
    size_t got;
    while (buf && (got = fread(buf, 1, 1 << 16, fp)) > 0) {
        if (order == -2 && (got < 4 || (order = rom_order(buf)) < 0)) break;
        to_z64(buf, got, order);
        romm_md5_Update(&ctx, buf, (unsigned long)got);
    }
    fclose(fp);
    free(buf);
    if (order < 0) return -1;
    romm_md5_Final(sum, &ctx);
    for (int i = 0; i < 16; i++) snprintf(out + i * 2, 3, "%02X", sum[i]);
    return 0;
}

/* SHA-256 (FIPS 180-4), for gopher64's names. */
typedef struct {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    size_t fill;
} sha256_ctx;

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))

static void sha256_block(sha256_ctx *c, const unsigned char *p) {
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(v, c->h, sizeof v);
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K256[i] + w[i];
        const uint32_t t2 = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof *v);
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) c->h[i] += v[i];
}

static void sha256_init(sha256_ctx *c) {
    static const uint32_t H0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(c->h, H0, sizeof H0);
    c->len = 0;
    c->fill = 0;
}

static void sha256_update(sha256_ctx *c, const unsigned char *p, size_t n) {
    c->len += n;
    while (n) {
        const size_t take = 64 - c->fill < n ? 64 - c->fill : n;
        memcpy(c->buf + c->fill, p, take);
        c->fill += take;
        p += take;
        n -= take;
        if (c->fill == 64) {
            sha256_block(c, c->buf);
            c->fill = 0;
        }
    }
}

static void sha256_final(sha256_ctx *c, unsigned char out[32]) {
    const uint64_t bits = c->len * 8;
    unsigned char pad = 0x80, zero = 0, len[8];
    sha256_update(c, &pad, 1);
    while (c->fill != 56) sha256_update(c, &zero, 1);
    for (int i = 0; i < 8; i++) len[i] = (unsigned char)(bits >> (56 - i * 8));
    sha256_update(c, len, 8);
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 4; k++) out[i * 4 + k] = (unsigned char)(c->h[i] >> (24 - k * 8));
}

/* The UTF-8 sequence at s (n bytes left, n > 0) as Rust reads them: Unicode's
 * well-formed ranges, so no overlongs (C0, C1, E0 80-9F, F0 80-8F), no
 * surrogates (ED A0-BF), nothing past U+10FFFF (F4 90-BF, F5-FF). Its length
 * and *ok 1; for a bad one *ok 0 and the bytes from_utf8_lossy turns into one
 * U+FFFD (the lead and the continuation bytes that still fit). */
static size_t utf8_seq(const unsigned char *s, size_t n, int *ok) {
    const unsigned char c = s[0];
    unsigned char lo = 0x80, hi = 0xBF;
    size_t need;
    *ok = c < 0x80;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) need = 2;
    else if (c >= 0xE0 && c <= 0xEF) need = 3, lo = c == 0xE0 ? 0xA0 : 0x80, hi = c == 0xED ? 0x9F : 0xBF;
    else if (c >= 0xF0 && c <= 0xF4) need = 4, lo = c == 0xF0 ? 0x90 : 0x80, hi = c == 0xF4 ? 0x8F : 0xBF;
    else return 1;
    if (n < 2 || s[1] < lo || s[1] > hi) return 1;
    for (size_t k = 2; k < need; k++)
        if (k >= n || (s[k] & 0xC0) != 0x80) return k;
    *ok = 1;
    return need;
}

/* Rust's str::from_utf8: whether n bytes are UTF-8. */
static int utf8_ok(const unsigned char *s, size_t n) {
    int ok = 1;
    for (size_t i = 0; i < n && ok;) i += utf8_seq(s + i, n - i, &ok);
    return ok;
}

/* Rust's String::from_utf8_lossy, into out (3 bytes in can be 9 out): a
 * U+FFFD for each bad sequence, as utf8_seq cuts them. */
static void utf8_lossy(const unsigned char *s, size_t n, char *out, size_t size) {
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        int ok;
        const size_t l = utf8_seq(s + i, n - i, &ok);
        const char *from = ok ? (const char *)s + i : "\xEF\xBF\xBD";
        const size_t fl = ok ? l : 3;
        if (o + fl < size) memcpy(out + o, from, fl), o += fl;
        i += l;
    }
    if (size) out[o] = 0;
}

/* Rust's Path::extension of a name's last part, into ext: the text after the
 * last dot, none for "name" or ".name". */
static void rust_ext(const char *part, size_t pl, char *ext, size_t size) {
    ext[0] = 0;
    const char *dot = NULL;
    for (size_t i = 0; i < pl; i++)
        if (part[i] == '.') dot = part + i;
    if (!dot || dot == part || (pl == 2 && part[0] == '.' && part[1] == '.')) return;
    snprintf(ext, size, "%.*s", (int)(pl - (size_t)(dot + 1 - part)), dot + 1);
}

/* What gopher64 takes out of a .zip: the first entry whose extension is one
 * of its ROM ones, as written (case and all). Its name goes through the zip
 * crate's enclosed_name first, which splits at "/" and "\", drops ".",
 * steps back for "..", and fails on a NUL, a climb out of the zip or a drive
 * ("c:") past the first part: gopher64 unwraps that and stops there, so -1. */
static int g64_rom_entry(const char *name, size_t nl) {
    static const char *const EXT[] = {"n64", "v64", "z64", "bin", "N64", "V64", "Z64", "BIN"};
    if (memchr(name, 0, nl)) return -1;
    size_t *at = malloc((nl / 2 + 2) * sizeof *at * 2), depth = 0;
    if (!at) return -1;
    for (size_t i = 0; i < nl;) {
        size_t e = i;
        while (e < nl && name[e] != '/' && name[e] != '\\') e++;
        size_t b = i;
        while (e - b >= 2 && ((name[b] | 0x20) >= 'a' && (name[b] | 0x20) <= 'z') && name[b + 1] == ':') b += 2;
        if (b > i && depth) {
            free(at);
            return -1;
        }
        const size_t l = e - b;
        if (l == 2 && name[b] == '.' && name[b + 1] == '.') {
            if (!depth) {
                free(at);
                return -1;
            }
            depth--;
        } else if (l && !(l == 1 && name[b] == '.')) {
            at[depth * 2] = b;
            at[depth * 2 + 1] = l;
            depth++;
        }
        i = e + 1;
    }
    char ext[8] = "";
    if (depth) rust_ext(name + at[depth * 2 - 2], at[depth * 2 - 1], ext, sizeof ext);
    free(at);
    for (size_t i = 0; i < sizeof EXT / sizeof *EXT; i++)
        if (!strcmp(ext, EXT[i])) return 1;
    return 0;
}

/* The ROM as it comes, hashed in .z64 order a buffer at a time. */
typedef struct {
    sha256_ctx sha;
    unsigned char *buf, head[0x40];
    size_t fill, total;
    int order; /* -2 until the first buffer, -1 not a ROM */
} g64_rom;

#define G64_BUF (1 << 16)

static int g64_flush(g64_rom *g) {
    if (g->order == -2 && (g->fill < sizeof g->head || (g->order = rom_order(g->buf)) < 0)) g->order = -1;
    /* gopher64 turns .v64 and .n64 dumps around a whole word at a time and
     * stops on one that ends part way through a word. */
    if (g->order < 0 || (g->order && g->fill % (size_t)g->order)) return g->order = -1;
    to_z64(g->buf, g->fill, g->order);
    if (!g->total) memcpy(g->head, g->buf, sizeof g->head);
    sha256_update(&g->sha, g->buf, g->fill);
    g->total += g->fill;
    g->fill = 0;
    return 0;
}

static int g64_put(void *ctx, const unsigned char *p, size_t n) {
    g64_rom *g = ctx;
    while (n) {
        const size_t take = G64_BUF - g->fill < n ? G64_BUF - g->fill : n;
        memcpy(g->buf + g->fill, p, take);
        g->fill += take;
        p += take;
        n -= take;
        if (g->fill == G64_BUF && g64_flush(g) != 0) return -1;
    }
    return 0;
}

int n64_gopher_name(const char *rom, char *out, size_t n) {
    g64_rom g = {.order = -2, .buf = malloc(G64_BUF)};
    if (!g.buf) return -1;
    sha256_init(&g.sha);
    /* A .zip (by its extension, any case) is the first ROM in it; a .7z
     * isn't read here. */
    const char *base = path_basename(rom);
    char ext[8];
    rust_ext(base, strlen(base), ext, sizeof ext);
    int rc = -1;
    if (!strcasecmp(ext, "zip")) {
        rc = zip_stream_first(rom, g64_rom_entry, g64_put, &g);
    } else if (strcasecmp(ext, "7z") != 0) {
        FILE *fp = fopen(rom, "rb");
        size_t got;
        rc = fp ? 0 : -1;
        while (fp && rc == 0 && (got = fread(g.buf + g.fill, 1, G64_BUF - g.fill, fp)) > 0)
            if ((g.fill += got) == G64_BUF) rc = g64_flush(&g);
        if (fp && ferror(fp)) rc = -1;
        if (fp) fclose(fp);
    }
    if (rc == 0 && (g.fill || !g.total)) rc = g64_flush(&g);
    free(g.buf);
    if (rc != 0) return -1;
    unsigned char sum[32];
    sha256_final(&g.sha, sum);
    const unsigned char *head = g.head;
    /* The header's name, only [a-zA-Z0-9_ -] kept (ASCII, whatever the
     * locale), trimmed; nothing when it isn't UTF-8. */
    char name[24] = "";
    size_t k = 0;
    if (utf8_ok(head + 0x20, 20))
        for (int i = 0x20; i < 0x34; i++) {
            const unsigned char c = head[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == ' ' || c == '-')
                name[k++] = (char)c;
        }
    name[k] = 0;
    while (k && name[k - 1] == ' ') name[--k] = 0;
    const char *prefix = name + strspn(name, " ");
    /* Else the game id at 0x3B, from_utf8_lossy (PSGopher; gopher64 itself
     * won't start a game whose id isn't UTF-8), "UNK" with a NUL in it, the
     * rest kept as it is. */
    if (!*prefix) {
        if (memchr(head + 0x3B, 0, 3)) snprintf(name, sizeof name, "UNK");
        else utf8_lossy(head + 0x3B, 3, name, sizeof name);
        prefix = name;
    }
    int o = snprintf(out, n, "%s-", prefix);
    for (int i = 0; i < 32 && o > 0 && (size_t)o + 2 < n; i++) o += snprintf(out + o, n - (size_t)o, "%02X", sum[i]);
    return o > 0 && (size_t)o < n && strlen(out) == strlen(prefix) + 65 ? 0 : -1;
}

/* The header's CRCs ("XXXXXXXX YYYYYYYY", as the database writes them) and
 * its name, trailing spaces off. */
static int rom_header(const char *rom, char crc[18], char name[21]) {
    unsigned char h[0x40];
    FILE *fp = fopen(rom, "rb");
    const size_t got = fp ? fread(h, 1, sizeof h, fp) : 0;
    if (fp) fclose(fp);
    const int order = got == sizeof h ? rom_order(h) : -1;
    if (order < 0) return -1;
    to_z64(h, sizeof h, order);
    snprintf(crc, 18, "%02X%02X%02X%02X %02X%02X%02X%02X", h[0x10], h[0x11], h[0x12], h[0x13], h[0x14], h[0x15],
             h[0x16], h[0x17]);
    memcpy(name, h + 0x20, 20);
    name[20] = 0;
    for (int i = 19; i >= 0 && (name[i] == ' ' || name[i] == 0); i--) name[i] = 0;
    return 0;
}

/* The body of a database section, "[key]" on a line of its own. */
static const char *section(const char *ini, const char *key) {
    const size_t kl = strlen(key);
    for (const char *p = strchr(ini, '['); p; p = strchr(p + 1, '['))
        if ((p == ini || p[-1] == '\n') && !strncmp(p + 1, key, kl) && p[1 + kl] == ']') return p;
    return NULL;
}

/* A key's value in a section, up to the next one. */
static int value(const char *sec, const char *key, char *out, size_t n) {
    const size_t kl = strlen(key);
    for (const char *l = strchr(sec, '\n'); l && l[1] && l[1] != '['; l = strchr(l + 1, '\n')) {
        if (strncmp(l + 1, key, kl) || l[1 + kl] != '=') continue;
        const char *v = l + 2 + kl;
        size_t k = 0;
        while (v[k] && v[k] != '\r' && v[k] != '\n' && k + 1 < n) k++;
        memcpy(out, v, k);
        out[k] = 0;
        return 0;
    }
    return -1;
}

/* GoodName, its own or the one of the entry it refers to (RefMD5). */
static int good_name(const char *ini, const char *sec, char *out, size_t n) {
    char ref[40];
    if (value(sec, "GoodName", out, n) == 0) return 0;
    if (value(sec, "RefMD5", ref, sizeof ref) != 0 || !(sec = section(ini, ref))) return -1;
    return value(sec, "GoodName", out, n);
}

/* mupen64plus's get_save_filename(), save file name format 1. */
static int made_name(const char *ini_path, const char *rom, const char *md5, char *out, size_t n) {
    char *ini = read_file(ini_path, NULL);
    if (!ini) return -1;
    char good[256] = "", crc[18], header[21] = "", line[40];
    const char *sec = section(ini, md5);
    if (rom_header(rom, crc, header) != 0) crc[0] = 0;
    if (!sec && crc[0]) { /* by the header's CRCs, as it falls back to */
        snprintf(line, sizeof line, "\nCRC=%s", crc);
        const char *at = strstr(ini, line);
        while (at && at > ini && !(at[0] == '\n' && at[1] == '[')) at--;
        if (at && at[0] == '\n') sec = at + 1;
    }
    if (!sec || good_name(ini, sec, good, sizeof good) != 0) good[0] = 0;
    free(ini);
    if (good[0] && !strstr(good, "(unknown rom)"))
        snprintf(out, n, "%.32s-%.8s", good, md5);
    else if (header[0])
        snprintf(out, n, "%s-%.8s", header, md5);
    else
        snprintf(out, n, "unknown-%.8s", md5);
    for (char *c = out; *c; c++)
        if (strchr(":<>\"/\\|?*", *c)) *c = '_';
    return 0;
}

int n64_mupen_name(const char *dir, const char *ini, const char *rom, const char *md5, char *out, size_t n) {
    char tail[16];
    snprintf(tail, sizeof tail, "-%.8s", md5);
    DIR *d = opendir(dir);
    struct dirent *de;
    int found = 0;
    while (d && !found && (de = readdir(d))) {
        const char *dot = strrchr(de->d_name, '.');
        if (!dot || (size_t)(dot - de->d_name) < strlen(tail) || strncmp(dot - strlen(tail), tail, strlen(tail))) continue;
        for (size_t i = 0; i < NEXTS && !found; i++)
            if (!strcmp(dot, EXTS[i]) && (size_t)(dot - de->d_name) < n) {
                snprintf(out, n, "%.*s", (int)(dot - de->d_name), de->d_name);
                found = 1;
            }
    }
    if (d) closedir(d);
    return found ? 0 : made_name(ini, rom, md5, out, n);
}

/* The newest of the game's files, 0 when there's none. */
static time_t files_mtime(const char *dir, const char *name) {
    time_t newest = 0;
    for (size_t i = 0; i < NEXTS; i++) {
        char p[PATH_MAX_LEN];
        snprintf(p, sizeof p, "%s/%s%s", dir, name, EXTS[i]);
        const time_t t = file_mtime(p);
        if (t > newest) newest = t;
    }
    return newest;
}

/* gopher64 keeps SRAM and flash as the console has them; mupen64plus, and
 * so the .srm, keeps each 32-bit word of both turned around. EEPROM and the
 * paks are the same bytes in both. */
static void words_around(uint8_t *d, size_t len) {
    for (size_t i = 0; i + 4 <= len; i += 4) {
        const uint8_t a = d[i], b = d[i + 1];
        d[i] = d[i + 3];
        d[i + 1] = d[i + 2];
        d[i + 2] = b;
        d[i + 3] = a;
    }
}

int n64_fold(const char *dir, const char *name, const char *shadow, int console_order) {
    const time_t files = files_mtime(dir, name), had = file_mtime(shadow);
    if (!files || files <= had) return 0;
    n64_save *s = calloc(1, sizeof *s);
    uint8_t *blob = malloc(N64_BLOB_SIZE);
    size_t old_len = 0;
    char *old = read_file(shadow, &old_len);
    int rc = -1;
    if (s && blob) {
        for (size_t i = 0; i < NEXTS; i++) {
            char p[PATH_MAX_LEN];
            size_t len = 0;
            snprintf(p, sizeof p, "%s/%s%s", dir, name, EXTS[i]);
            char *data = read_file(p, &len);
            if (!data) continue;
            if (i == 3) /* the paks, one after another */
                for (size_t k = 0; k < N64_PAKS && len >= (k + 1) * N64_PAK_SIZE; k++)
                    n64_take(s, N64_PAK1 + (int)k, (const uint8_t *)data + k * N64_PAK_SIZE, N64_PAK_SIZE);
            else {
                if ((i == 1 || i == 2) && console_order) words_around((uint8_t *)data, len);
                n64_take(s, i == 0 ? N64_EEPROM : i == 1 ? N64_SRAM : N64_FLASH, (const uint8_t *)data, len);
            }
            free(data);
        }
        n64_give_blob(s, (const uint8_t *)old, old_len, blob);
        if (old && old_len == N64_BLOB_SIZE && !memcmp(old, blob, N64_BLOB_SIZE))
            rc = 0; /* the same save, written again */
        else if (mkdir_parent(shadow) == 0 && write_file_atomic(shadow, blob, N64_BLOB_SIZE) == 0)
            rc = 1;
        if (rc == 1) set_file_mtime(shadow, files);
    }
    free(old);
    free(blob);
    free(s);
    return rc;
}

/* One file of the game's: written whole and dated as the shadow. */
static int put(const char *dir, const char *name, const char *ext, const uint8_t *data, size_t len, time_t t) {
    char p[PATH_MAX_LEN];
    snprintf(p, sizeof p, "%s/%s%s", dir, name, ext);
    if (mkdir_parent(p) != 0 || write_file_atomic(p, data, len) != 0) return -1;
    set_file_mtime(p, t);
    return 0;
}

int n64_unfold(const char *dir, const char *name, const char *shadow, int force, int console_order) {
    const time_t had = file_mtime(shadow);
    if (!had || (!force && files_mtime(dir, name) >= had)) return 0;
    size_t len = 0;
    char *blob = read_file(shadow, &len);
    n64_save *s = calloc(1, sizeof *s);
    uint8_t *buf = malloc(N64_PAKS * N64_PAK_SIZE);
    int rc = blob && s && buf ? 0 : -1, wrote = 0;
    if (rc == 0) {
        n64_take_blob(s, (const uint8_t *)blob, len);
        /* EEPROM at its largest (mupen64plus reads 0x800), SRAM and flash whole. */
        static const struct { int region; const char *ext; } ONE[] = {
            {N64_EEPROM, ".eep"}, {N64_SRAM, ".sra"}, {N64_FLASH, ".fla"}};
        for (size_t i = 0; i < sizeof ONE / sizeof *ONE && rc == 0; i++) {
            if (!s->present[ONE[i].region]) continue;
            const size_t n = n64_give(s, ONE[i].region, buf);
            if ((ONE[i].region == N64_SRAM || ONE[i].region == N64_FLASH) && console_order) words_around(buf, n);
            rc = put(dir, name, ONE[i].ext, buf, n, had);
            wrote += rc == 0;
        }
        int paks = 0;
        for (int k = 0; k < (int)N64_PAKS; k++) paks |= s->present[N64_PAK1 + k];
        if (paks && rc == 0) {
            /* The paks the save doesn't use keep what the file has, else come formatted. */
            char p[PATH_MAX_LEN];
            size_t have = 0;
            snprintf(p, sizeof p, "%s/%s.mpk", dir, name);
            char *mpk = read_file(p, &have);
            for (size_t k = 0; k < N64_PAKS; k++) {
                uint8_t *at = buf + k * N64_PAK_SIZE;
                if (s->present[N64_PAK1 + k]) n64_give(s, N64_PAK1 + (int)k, at);
                else if (mpk && have >= (k + 1) * N64_PAK_SIZE) memcpy(at, mpk + k * N64_PAK_SIZE, N64_PAK_SIZE);
                else n64_pak_formatted(at);
            }
            free(mpk);
            rc = put(dir, name, ".mpk", buf, N64_PAKS * N64_PAK_SIZE, had);
            wrote += rc == 0;
        }
    }
    free(blob);
    free(s);
    free(buf);
    return rc < 0 ? -1 : wrote > 0;
}
