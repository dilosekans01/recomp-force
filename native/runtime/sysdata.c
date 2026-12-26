/* The 3DS system data the game asks the system for, which is not part of its dump: the shared system font (APT
 * GetSharedFont). Read from user/sysdata/:
 *   shared_font.bin         the player's own font, dumped from a 3DS (the 0x80-byte header APT writes, then the BCFNT);
 *                           the file Azahar and Citra read from their sysdata folder
 *   shared_font.app.romfs   else the open-source replacement font (B3n30's citra_system_archives, as Azahar ships it):
 *                           a RomFS image holding cbf_std.bcfnt.lz (LZ11)
 * The font is laid out as the system lays it out in its memory block (status 2, region, size, then the font as "CFNU" at
 * +0x80) and its internal pointers moved to the address the game maps it at (Azahar's BCFNT::RelocateSharedFont). */
#include "kernel.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/stat.h>
#endif

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* A system file by its name: the player's own in user/sysdata/, else the copy shipped in sysdata/ beside the program
   (externals/open_source_archives). Its path in out and 1, 0 when neither is there. */
int sysdata_path(const char *name, char *out, size_t n) {
    snprintf(out, n, "user/sysdata/%s", name);
    FILE *f = fopen(out, "rb");
    if (f) { fclose(f); return 1; }
#ifdef __SWITCH__
    snprintf(out, n, "romfs:/sysdata/%s", name);   /* (inside the .nro; SDL knows no base path there) */
#else
    char *base = SDL_GetBasePath();
    snprintf(out, n, "%ssysdata/%s", base ? base : "", name);
    if (base) SDL_free(base);
#endif
    if ((f = fopen(out, "rb"))) { fclose(f); return 1; }
    return 0;
}

#ifdef __ANDROID__
/* The Android app: the archives are its APK's assets/sysdata/ (SDL reads assets by relative paths): copied once into
   user/sysdata/, where sysdata_path finds them (main.c, after it moves into the app's folder) */
void sysdata_android_unpack(void) {
    static const char *const names[] = { "bad_word_list.app.romfs", "shared_font.app.romfs" };
    mkdir("user", 0777); mkdir("user/sysdata", 0777);
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        char out[256], in[128];
        snprintf(out, sizeof out, "user/sysdata/%s", names[i]);
        FILE *f = fopen(out, "rb");
        if (f) { fclose(f); continue; }
        snprintf(in, sizeof in, "sysdata/%s", names[i]);
        SDL_RWops *rw = SDL_RWFromFile(in, "rb");
        if (!rw) { fprintf(stderr, "sysdata: %s is not in the app: %s\n", in, SDL_GetError()); continue; }
        const Sint64 n = SDL_RWsize(rw);
        uint8_t *buf = n > 0 ? malloc((size_t)n) : NULL;
        if (buf && SDL_RWread(rw, buf, 1, (size_t)n) == (size_t)n && (f = fopen(out, "wb"))) {
            fwrite(buf, 1, (size_t)n, f); fclose(f);
            fprintf(stderr, "sysdata: %s unpacked from the app (%lld bytes)\n", names[i], (long long)n);
        }
        free(buf); SDL_RWclose(rw);
    }
}
#endif

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = n > 0 ? malloc((size_t)n) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) *size = (size_t)n;
    return buf;
}

/* A file in a RomFS level-3 image's root folder by its name (ASCII), NULL if it is not there */
static const uint8_t *romfs_root_file(const uint8_t *img, size_t size, const char *name, uint32_t *out_size) {
    if (size < 0x28 || le32(img) != 0x28) return NULL;
    const uint32_t dir_meta = le32(img + 0x0C), file_meta = le32(img + 0x1C), file_meta_size = le32(img + 0x20), data = le32(img + 0x24);
    if (dir_meta + 0x18 > size || file_meta + file_meta_size > size) return NULL;
    uint32_t f = le32(img + dir_meta + 0x0C);   /* the root folder's first file */
    const size_t len = strlen(name);
    while (f != 0xFFFFFFFFu && f + 0x20 <= file_meta_size) {
        const uint8_t *e = img + file_meta + f;
        const uint32_t name_len = le32(e + 0x1C);
        int same = name_len == 2 * len && f + 0x20 + name_len <= file_meta_size;
        for (size_t i = 0; same && i < len; i++) same = le16(e + 0x20 + 2 * i) == (uint8_t)name[i];
        if (same) {
            const uint64_t off = data + (le32(e + 0x08) | (uint64_t)le32(e + 0x0C) << 32), n = le32(e + 0x10) | (uint64_t)le32(e + 0x14) << 32;
            if (off + n > size) return NULL;
            *out_size = (uint32_t)n;
            return img + off;
        }
        f = le32(e + 0x04);
    }
    return NULL;
}

/* Nintendo's LZ11 (header 0x11 and the 24-bit size, or 0 and a 32-bit size after it); the bytes written, 0 on failure */
static uint32_t lz11(const uint8_t *in, uint32_t in_size, uint8_t *out, uint32_t cap) {
    if (in_size < 4 || in[0] != 0x11) return 0;
    uint32_t total = le32(in) >> 8, i = 4, o = 0;
    if (!total) { if (in_size < 8) return 0; total = le32(in + 4); i = 8; }
    if (total > cap) return 0;
    while (o < total && i < in_size) {
        uint8_t flags = in[i++];
        for (int b = 0; b < 8 && o < total; b++, flags <<= 1) {
            if (!(flags & 0x80)) { if (i >= in_size) return 0; out[o++] = in[i++]; continue; }
            if (i + 1 >= in_size) return 0;
            uint32_t len, disp; const uint8_t hi = in[i] >> 4;
            if (hi == 0) {   /* 8-bit length + 0x11 */
                if (i + 2 >= in_size) return 0;
                len = (uint32_t)(((in[i] & 0xF) << 4) | (in[i + 1] >> 4)) + 0x11;
                disp = (uint32_t)(((in[i + 1] & 0xF) << 8) | in[i + 2]) + 1; i += 3;
            } else if (hi == 1) {   /* 16-bit length + 0x111 */
                if (i + 3 >= in_size) return 0;
                len = (uint32_t)(((in[i] & 0xF) << 12) | (in[i + 1] << 4) | (in[i + 2] >> 4)) + 0x111;
                disp = (uint32_t)(((in[i + 2] & 0xF) << 8) | in[i + 3]) + 1; i += 4;
            } else {
                len = (uint32_t)hi + 1;
                disp = (uint32_t)(((in[i] & 0xF) << 8) | in[i + 1]) + 1; i += 2;
            }
            if (disp > o || o + len > total) return 0;
            for (uint32_t k = 0; k < len; k++, o++) out[o] = out[o - disp];
        }
    }
    return o == total ? total : 0;
}

/* The font's pointers (FINF's to its TGLP, CWDH and CMAP; the CMAP and CWDH chains; the TGLP's sheets) moved so that
   they point into the memory block mapped at new_base (the font at +0x80). The base it was made for is worked out from
   the first CMAP's place, as Azahar does. 0 on success. */
static int relocate(uint8_t *mem, uint32_t size, uint32_t new_base) {
    const uint8_t *cfnt = mem + 0x80;
    const uint32_t header = le16(cfnt + 6), blocks = le32(cfnt + 0x10);
    uint32_t first_cmap = 0, first_cwdh = 0, first_tglp = 0, cmap = 0, cwdh = 0, tglp = 0;
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint32_t at = 0x80 + header, delta = 0;
        if (pass == 1) {
            const uint32_t base = cmap - first_cmap;
            if (!first_cmap || base != cwdh - first_cwdh || base != tglp - first_tglp) return -1;
            delta = new_base - base;
        }
        for (uint32_t b = 0; b < blocks; b++) {
            if (at + 0x20 > size) return -1;
            uint8_t *s = mem + at; const uint32_t len = le32(s + 4);
            if (pass == 0) {
                if (!memcmp(s, "CMAP", 4) && !first_cmap) first_cmap = at;
                else if (!memcmp(s, "CWDH", 4) && !first_cwdh) first_cwdh = at;
                else if (!memcmp(s, "TGLP", 4) && !first_tglp) first_tglp = at;
                else if (!memcmp(s, "FINF", 4)) { tglp = le32(s + 0x10) - 8; cwdh = le32(s + 0x14) - 8; cmap = le32(s + 0x18) - 8; }
            } else {
                if (!memcmp(s, "FINF", 4)) { put32(s + 0x10, le32(s + 0x10) + delta); put32(s + 0x14, le32(s + 0x14) + delta); put32(s + 0x18, le32(s + 0x18) + delta); }
                else if (!memcmp(s, "CMAP", 4)) { if (le32(s + 0x10)) put32(s + 0x10, le32(s + 0x10) + delta); }
                else if (!memcmp(s, "CWDH", 4)) { if (le32(s + 0x0C)) put32(s + 0x0C, le32(s + 0x0C) + delta); }
                else if (!memcmp(s, "TGLP", 4)) put32(s + 0x1C, le32(s + 0x1C) + delta);
            }
            if (!len) return -1;
            at += len;
        }
    }
    return 0;
}

int sysdata_shared_font(uint8_t *mem, uint32_t size, uint32_t base) {
    size_t n = 0; uint8_t *file; char path[4096];
    memset(mem, 0, size);
    if ((file = read_file("user/sysdata/shared_font.bin", &n))) {   /* the player's own, already laid out */
        if (n > size || n < 0x100 || memcmp(file + 0x80, "CFN", 3)) { free(file); fprintf(stderr, "sysdata: user/sysdata/shared_font.bin is not a 3DS system font dump\n"); return -1; }
        memcpy(mem, file, n); free(file);
        fprintf(stderr, "sysdata: the system font: your own (user/sysdata/shared_font.bin)\n");
    } else if (sysdata_path("shared_font.app.romfs", path, sizeof path) && (file = read_file(path, &n))) {   /* the open-source one */
        uint32_t lz_size = 0; const uint8_t *lz = romfs_root_file(file, n, "cbf_std.bcfnt.lz", &lz_size);
        const uint32_t got = lz ? lz11(lz, lz_size, mem + 0x80, size - 0x80) : 0;
        free(file);
        if (!got) { fprintf(stderr, "sysdata: %s holds no readable cbf_std.bcfnt.lz\n", path); return -1; }
        put32(mem, 2); put32(mem + 4, 1); put32(mem + 8, got);   /* loaded; JPN/EUR/USA; its size */
        mem[0x83] = 'U';   /* "CFNT" -> "CFNU", as the system marks it */
        fprintf(stderr, "sysdata: the system font: the open-source replacement (%u bytes, %s)\n", got, strncmp(path, "user/", 5) ? "shipped with the program" : "user/sysdata");
    } else {
        fprintf(stderr, "sysdata: no system font: neither user/sysdata/shared_font.bin nor sysdata/shared_font.app.romfs beside the program\n");
        return -1;
    }
    if (relocate(mem, size, base)) { fprintf(stderr, "sysdata: the system font's sections could not be read\n"); return -1; }
    return 0;
}
