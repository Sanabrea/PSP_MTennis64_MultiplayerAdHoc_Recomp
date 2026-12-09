/* ROM: found inside EBOOT.PBP (personal builds, DATA.PSAR entry ROM1) or as a file next to it.
 * Any byte order (.z64 / .v64 / .n64) is accepted; it is stored word-swapped like RDRAM so PI DMA
 * can copy aligned words with memcpy. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

#define ROM_SIZE      0x1000000u
#define ROM_CRC32     0x4E9560F6u   /* Mario Tennis (USA) as .z64 */

uint8_t* g_rom;
uint32_t g_rom_size;

static uint32_t crc32_buf(const uint8_t* p, uint32_t n, int swapped) {
    static uint32_t table[256];
    if (!table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    }
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) c = table[(c ^ p[swapped ? i ^ 3 : i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* PBP header: "\0PBP", version, then 8 offsets; the last is DATA.PSAR. Our PSAR (tools/make_psar.py):
 * "MTENPSAR" | u32 count | count x { char tag[4]; u32 off; u32 size } | payloads */
static int psar_find(const char* eboot, const char* tag, uint32_t* off, uint32_t* size) {
    FILE* f = fopen(eboot, "rb");
    if (!f) return 0;
    uint32_t hdr[10];
    int ok = 0;
    if (fread(hdr, 4, 10, f) == 10 && memcmp(hdr, "\0PBP", 4) == 0) {
        uint32_t psar = hdr[9];
        char magic[8]; uint32_t count;
        if (fseek(f, psar, SEEK_SET) == 0 && fread(magic, 1, 8, f) == 8 && memcmp(magic, "MTENPSAR", 8) == 0 &&
            fread(&count, 4, 1, f) == 1) {
            for (uint32_t i = 0; i < count && i < 16; i++) {
                struct { char tag[4]; uint32_t off, size; } e;
                if (fread(&e, 12, 1, f) != 1) break;
                if (memcmp(e.tag, tag, 4) == 0) { *off = psar + e.off; *size = e.size; ok = 1; break; }
            }
        }
    }
    fclose(f);
    return ok;
}

static int has_rom_ext(const char* name) {
    const char* dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".z64") || !strcasecmp(dot, ".n64") || !strcasecmp(dot, ".v64"));
}

static int read_rom(const char* file, uint32_t off, uint32_t size) {
    if (size != ROM_SIZE) { LOGE(LOG_ROM, "%s: %u bytes, a 16 MiB ROM is expected", file, (unsigned)size); return 0; }
    FILE* f = fopen(file, "rb");
    if (!f) { LOGE(LOG_ROM, "cannot open %s", file); return 0; }
    uint64_t t = plat_time_us();
    fseek(f, off, SEEK_SET);
    size_t got = fread(g_rom, 1, size, f);
    fclose(f);
    if (got != size) { LOGE(LOG_ROM, "%s: read %u of %u bytes", file, (unsigned)got, (unsigned)size); return 0; }
    LOGI(LOG_ROM, "read %u bytes in %u ms", (unsigned)size, (unsigned)((plat_time_us() - t) / 1000));
    return 1;
}

int rom_load(const char* dir) {
    char file[512] = "";
    uint32_t off = 0, size = 0;
    const char* eboot = plat_eboot_path();
    g_rom = (uint8_t*)malloc(ROM_SIZE);
    if (!g_rom) { LOGE(LOG_ROM, "no memory for the ROM (16 MiB)"); return 0; }
    if (eboot && psar_find(eboot, "ROM1", &off, &size)) {
        snprintf(file, sizeof(file), "%s", eboot);
        LOGI(LOG_ROM, "source: ROM inside EBOOT.PBP (offset 0x%X)", (unsigned)off);
    } else {
        const char* env = getenv("MT_ROM");
        if (env) snprintf(file, sizeof(file), "%s", env);
        DIR* d = env ? NULL : opendir(dir);
        if (d) {
            struct dirent* e;
            while ((e = readdir(d)) != NULL) {
                if (has_rom_ext(e->d_name)) { snprintf(file, sizeof(file), "%s/%s", dir, e->d_name); break; }
            }
            closedir(d);
        }
        if (!file[0]) { LOGE(LOG_ROM, "no ROM: put Mario Tennis (USA) (.z64/.n64/.v64) in %s", dir); return 0; }
        FILE* f = fopen(file, "rb");
        if (f) { fseek(f, 0, SEEK_END); size = (uint32_t)ftell(f); fclose(f); }
        LOGI(LOG_ROM, "source: file %s", file);
    }
    if (!read_rom(file, off, size)) return 0;

    /* Byte order from the first word, then to word-swapped (byte i at [i ^ 3]). */
    uint32_t w = ((uint32_t)g_rom[0] << 24) | (g_rom[1] << 16) | (g_rom[2] << 8) | g_rom[3];
    const char* order;
    uint32_t* p = (uint32_t*)g_rom;
    if (w == 0x80371240u) {             /* .z64 big-endian: reverse each word */
        order = "z64 (big-endian)";
        for (uint32_t i = 0; i < size / 4; i++) p[i] = __builtin_bswap32(p[i]);
    } else if (w == 0x37804012u) {      /* .v64 byte-swapped halves: swap the halves */
        order = "v64 (byte-swapped)";
        for (uint32_t i = 0; i < size / 4; i++) p[i] = (p[i] << 16) | (p[i] >> 16);
    } else if (w == 0x40123780u) {      /* .n64 little-endian words: already in our layout */
        order = "n64 (little-endian)";
    } else {
        LOGE(LOG_ROM, "not an N64 ROM (first word %08X)", (unsigned)w);
        return 0;
    }
    g_rom_size = size;
    char name[21], code[5];
    for (int i = 0; i < 20; i++) name[i] = (char)g_rom[(0x20 + i) ^ 3];
    name[20] = 0;
    for (int i = 0; i < 4; i++) code[i] = (char)g_rom[(0x3B + i) ^ 3];
    code[4] = 0;
    uint64_t t = plat_time_us();
    uint32_t crc = crc32_buf(g_rom, size, 1);
    LOGI(LOG_ROM, "byte order %s, title \"%s\", code %s, CRC32 %08X (%u ms)", order, name, code, (unsigned)crc,
         (unsigned)((plat_time_us() - t) / 1000));
    if (strcmp(code, "NM8E") != 0) { LOGE(LOG_ROM, "this is not Mario Tennis (USA) [NM8E]"); return 0; }
    if (crc != ROM_CRC32) LOGW(LOG_ROM, "CRC32 differs from the known good dump (%08X): a bad or modified ROM may crash", ROM_CRC32);
    else LOGI(LOG_ROM, "CRC32 matches Mario Tennis (USA)");
    return 1;
}

/* PI DMA cartridge -> RDRAM. vaddr is a CPU address (KSEG0/KSEG1, a TLB-mapped one, or physical). */
void rom_to_rdram(uint32_t vaddr, uint32_t rom_off, uint32_t len) {
    if (rom_off >= g_rom_size || len > g_rom_size - rom_off) {
        LOG_N(10, LV_ERROR, LOG_PI, "DMA past the end of the ROM: rom 0x%08X len 0x%X -> 0x%08X", (unsigned)rom_off, (unsigned)len, (unsigned)vaddr);
        len = rom_off < g_rom_size ? g_rom_size - rom_off : 0;
    }
    if (vaddr < RDRAM_SIZE) vaddr |= 0x80000000u;
    while (len) {
        uint32_t chunk = 0x1000 - (vaddr & 0xFFF);   /* never cross a TLB page */
        if (chunk > len) chunk = len;
        uint32_t phys = (uint32_t)mt_xlat(A(vaddr)) & 0x1FFFFFFFu;
        if (phys + chunk > RDRAM_SIZE + RDRAM_EXTRA) {
            LOG_N(10, LV_ERROR, LOG_PI, "DMA outside RDRAM: 0x%08X (phys 0x%08X) len 0x%X", (unsigned)vaddr, (unsigned)phys, (unsigned)chunk);
            return;
        }
        uint32_t i = 0;
        if (((phys ^ rom_off) & 3) == 0) {
            while (i < chunk && ((phys + i) & 3)) { g_rdram[(phys + i) ^ 3] = g_rom[(rom_off + i) ^ 3]; i++; }
            uint32_t words = (chunk - i) & ~3u;
            memcpy(g_rdram + phys + i, g_rom + rom_off + i, words);
            i += words;
        }
        for (; i < chunk; i++) g_rdram[(phys + i) ^ 3] = g_rom[(rom_off + i) ^ 3];
        vaddr += chunk; rom_off += chunk; len -= chunk;
    }
}
