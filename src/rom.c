/* ROM: found inside EBOOT.PBP (personal builds, DATA.PSAR entry ROM1) or as a file next to it,
 * recognised by its contents whatever its name and extension (.z64, .n64, .v64, .rom, .bin, .u64,
 * none...). Any byte order is accepted; it is stored word-swapped like RDRAM so PI DMA can copy
 * aligned words with memcpy. */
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

/* An entry of this EBOOT's DATA.PSAR (MEK1: mt_me.prx, src/plat_psp.c). */
int rom_psar_entry(const char* tag, uint32_t* off, uint32_t* size) {
    const char* eboot = plat_eboot_path();
    return eboot && psar_find(eboot, tag, off, size);
}

/* Is this file Mario Tennis (USA)? 16 MiB and an N64 header with the game code NM8E, in any of the
 * three byte orders (z64 big-endian, v64 byte-swapped, n64 little-endian words). Names don't count:
 * dumps come as .z64, .n64, .v64, .rom, .bin, .u64 or with no extension, and the other files in the
 * folder (EBOOT.PBP, mt_me.prx, eeprom.bin, macOS "._" files, other games) are passed over. */
static int is_mt_rom(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t h[0x40];
    int ok = fseek(f, 0, SEEK_END) == 0 && ftell(f) == (long)ROM_SIZE && fseek(f, 0, SEEK_SET) == 0 &&
             fread(h, 1, sizeof h, f) == sizeof h;
    fclose(f);
    if (!ok) return 0;
    uint32_t w = ((uint32_t)h[0] << 24) | (h[1] << 16) | (h[2] << 8) | h[3];
    int x = w == 0x80371240u ? 0 : w == 0x37804012u ? 1 : w == 0x40123780u ? 3 : -1;   /* z64 byte i is at i ^ x */
    if (x < 0) return 0;
    static const char code[4] = { 'N', 'M', '8', 'E' };
    for (int i = 0; i < 4; i++) if (h[(0x3B + i) ^ x] != (uint8_t)code[i]) return 0;
    return 1;
}

/* The ROM is kept in memory when 16 MiB are free; otherwise it is read from the Memory Stick on each
 * PI DMA (stdio buffered), which costs little: the game reads about 1 MB per 5 seconds after boot. */
static plat_file* rom_f;         /* streaming mode */
static uint32_t rom_f_off;       /* where the ROM starts in that file */
static char rom_path[512];       /* to open it again after a failed read */
static int rom_order;            /* 0 z64, 1 v64, 2 n64 */

/* ROM cache for streaming mode: 16 KiB blocks, least recently used out. Measured on the Mac over
 * 3 emulated minutes: 45,000 reads (98% are the audio thread's 1 KB sample reads) touch 3 MB in all;
 * a 2 MiB cache serves 99.3% of them and reads the Memory Stick about once every 2 s after boot. */
#define CBLK      0x4000u
#define NBLK      (ROM_SIZE / CBLK)
#define MAX_SLOTS 256
static uint8_t* cache;
static uint32_t n_slots, use_clock;
static int16_t blk_slot[NBLK];
static int16_t slot_blk[MAX_SLOTS];
static uint32_t slot_used[MAX_SLOTS];

/* Converts n bytes (n % 4 == 0) read from the file to our word-swapped layout. */
static void to_wordswapped(uint8_t* b, uint32_t n) {
    uint32_t* p = (uint32_t*)b;
    if (rom_order == 0) for (uint32_t i = 0; i < n / 4; i++) p[i] = __builtin_bswap32(p[i]);
    else if (rom_order == 1) for (uint32_t i = 0; i < n / 4; i++) p[i] = (p[i] << 16) | (p[i] >> 16);
}

/* CRC1 entry: the ROM's CRC32, computed by tools/make_psar.py when the EBOOT was built. */
static int psar_crc(const char* eboot, uint32_t* crc) {
    uint32_t off, size;
    uint8_t b[4];
    if (!psar_find(eboot, "CRC1", &off, &size) || size != 4) return 0;
    FILE* f = fopen(eboot, "rb");
    if (!f) return 0;
    int ok = fseek(f, off, SEEK_SET) == 0 && fread(b, 1, 4, f) == 4;
    fclose(f);
    *crc = b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24);
    return ok;
}

int rom_load(const char* dir) {
    char file[512] = "";
    uint32_t off = 0, size = 0, build_crc = 0;
    int have_build_crc = 0;
    const char* eboot = plat_eboot_path();
    LOGI(LOG_ROM, "looking for the ROM (EBOOT %s, folder %s)", eboot ? eboot : "(unknown)", dir);
    if (eboot && psar_find(eboot, "ROM1", &off, &size)) {
        snprintf(file, sizeof(file), "%s", eboot);
        LOGI(LOG_ROM, "source: ROM inside EBOOT.PBP (offset 0x%X, %u bytes)", (unsigned)off, (unsigned)size);
        have_build_crc = psar_crc(eboot, &build_crc);
    } else {
        if (eboot) LOGI(LOG_ROM, "no ROM inside %s, looking for a file", eboot);
        const char* env = getenv("MT_ROM");
        if (env) snprintf(file, sizeof(file), "%s", env);
        DIR* d = env ? NULL : opendir(dir);
        if (!env && !d) LOGE(LOG_ROM, "cannot list the folder %s", dir);
        if (d) {
            struct dirent* e;
            char cand[512];
            while ((e = readdir(d)) != NULL) {
                if (e->d_name[0] == '.') continue;
                snprintf(cand, sizeof(cand), "%s/%s", dir, e->d_name);
                if (is_mt_rom(cand)) { snprintf(file, sizeof(file), "%s", cand); break; }
            }
            closedir(d);
        }
        if (!file[0]) { LOGE(LOG_ROM, "no ROM: put your Mario Tennis (USA) ROM file (any name or extension) in %s", dir); return 0; }
        FILE* f = fopen(file, "rb");
        if (f) { fseek(f, 0, SEEK_END); size = (uint32_t)ftell(f); fclose(f); }
        LOGI(LOG_ROM, "source: file %s (%u bytes)", file, (unsigned)size);
    }
    if (size != ROM_SIZE) { LOGE(LOG_ROM, "%s: %u bytes, a 16 MiB ROM is expected", file, (unsigned)size); return 0; }
    FILE* f = fopen(file, "rb");
    if (!f) { LOGE(LOG_ROM, "cannot open %s", file); return 0; }

    if (fseek(f, 0, SEEK_END) == 0 && (uint32_t)ftell(f) < off + size) {
        LOGE(LOG_ROM, "%s is cut short (%u bytes, the ROM ends at %u): copy it again", file, (unsigned)ftell(f), (unsigned)(off + size));
        fclose(f); return 0;
    }
    uint8_t hdr[0x40];
    if (fseek(f, off, SEEK_SET) != 0 || fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        LOGE(LOG_ROM, "cannot read the ROM header from %s", file); fclose(f); return 0;
    }
    uint32_t w = ((uint32_t)hdr[0] << 24) | (hdr[1] << 16) | (hdr[2] << 8) | hdr[3];
    const char* order;
    if (w == 0x80371240u) { rom_order = 0; order = "z64 (big-endian)"; }
    else if (w == 0x37804012u) { rom_order = 1; order = "v64 (byte-swapped)"; }
    else if (w == 0x40123780u) { rom_order = 2; order = "n64 (little-endian)"; }
    else { LOGE(LOG_ROM, "not an N64 ROM (first word %08X)", (unsigned)w); fclose(f); return 0; }
    to_wordswapped(hdr, sizeof(hdr));
    char name[21], code[5];
    for (int i = 0; i < 20; i++) name[i] = (char)hdr[(0x20 + i) ^ 3];
    name[20] = 0;
    for (int i = 0; i < 4; i++) code[i] = (char)hdr[(0x3B + i) ^ 3];
    code[4] = 0;
    LOGI(LOG_ROM, "byte order %s, title \"%s\", code %s", order, name, code);
    if (strcmp(code, "NM8E") != 0) { LOGE(LOG_ROM, "this is not Mario Tennis (USA) [NM8E]"); fclose(f); return 0; }

    uint64_t t = plat_time_us();
    uint32_t crc = 0;
#ifdef MT_HOST
    g_rom = getenv("MT_ROM_STREAM") ? NULL : (uint8_t*)plat_alloc_big(ROM_SIZE, "ROM");   /* MT_ROM_STREAM: as on the PSP */
#else
    g_rom = (uint8_t*)plat_alloc_big(ROM_SIZE, "ROM");
#endif
    if (g_rom) {
        fseek(f, off, SEEK_SET);
        size_t got = fread(g_rom, 1, size, f);
        fclose(f);
        if (got != size) { LOGE(LOG_ROM, "%s: read %u of %u bytes", file, (unsigned)got, (unsigned)size); return 0; }
        to_wordswapped(g_rom, size);
        crc = crc32_buf(g_rom, size, 1);
        LOGI(LOG_ROM, "ROM kept in memory: read and checked in %u ms", (unsigned)((plat_time_us() - t) / 1000));
    } else {
        fclose(f);
        LOGW(LOG_ROM, "not enough memory to keep the ROM (16 MiB): reading it from the Memory Stick through a cache");
        static const uint32_t sizes_kb[] = { 2048, 1024, 512, 256 };
        for (unsigned i = 0; i < sizeof(sizes_kb) / sizeof(sizes_kb[0]) && !cache; i++) {
            cache = (uint8_t*)plat_alloc_big(sizes_kb[i] * 1024, "ROM cache");
            if (cache) n_slots = sizes_kb[i] * 1024 / CBLK;
        }
        if (!cache) { LOGE(LOG_ROM, "no memory even for a 256 KB ROM cache"); return 0; }
        for (uint32_t i = 0; i < NBLK; i++) blk_slot[i] = -1;
        for (uint32_t i = 0; i < MAX_SLOTS; i++) slot_blk[i] = -1;
        rom_f = plat_file_open(file);
        if (!rom_f) { LOGE(LOG_ROM, "cannot open %s", file); return 0; }
        snprintf(rom_path, sizeof(rom_path), "%s", file);
        rom_f_off = off;
        /* CRC over the whole ROM, read sequentially in 64 KB pieces into the (still empty) cache.
         * Skipped for a ROM inside the EBOOT: make_psar.py stored its CRC when the EBOOT was built
         * (3 s and 16 MiB of Memory Stick reads less at every start). */
        static uint32_t table[256];
        for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; table[i] = c; }
        uint32_t c = 0xFFFFFFFFu, piece = 0x10000;
        if (piece > n_slots * CBLK) piece = n_slots * CBLK;
        for (uint32_t done = 0; !have_build_crc && done < size; done += piece) {
            plat_io_lock();
            int got = plat_file_read_at(rom_f, off + done, cache, piece);
            plat_io_unlock();
            if (got != (int)piece) { LOGE(LOG_ROM, "%s: read failed at 0x%X (%d of %u bytes)", file, (unsigned)done, got, (unsigned)piece); return 0; }
            to_wordswapped(cache, piece);
            for (uint32_t i = 0; i < piece; i++) c = table[(c ^ cache[i ^ 3]) & 0xFF] ^ (c >> 8);
        }
        crc = c ^ 0xFFFFFFFFu;
        if (have_build_crc) crc = build_crc;
        LOGI(LOG_ROM, "ROM read from %s as needed, %u KB cache in %u KB blocks; %s in %u ms", file,
             (unsigned)(n_slots * CBLK / 1024), (unsigned)(CBLK / 1024),
             have_build_crc ? "CRC taken from the EBOOT (computed when it was built)" : "checked",
             (unsigned)((plat_time_us() - t) / 1000));
    }
    g_rom_size = size;
    LOGI(LOG_ROM, "CRC32 %08X", (unsigned)crc);
    if (crc != ROM_CRC32) LOGW(LOG_ROM, "CRC32 differs from the known good dump (%08X): a bad or modified ROM may crash", ROM_CRC32);
    else LOGI(LOG_ROM, "CRC32 matches Mario Tennis (USA)");
    return 1;
}

/* One block from the file: CBLK on success, else what the Memory Stick said. */
static int rom_read(uint32_t k, uint8_t* p) {
#ifdef MT_HOST
    static int fail_blk = -2, fail_n;     /* MT_ROM_FAIL=block:count: that many reads of it fail */
    if (fail_blk == -2) {
        const char* e = getenv("MT_ROM_FAIL");
        fail_blk = e ? atoi(e) : -1;
        fail_n = e && strchr(e, ':') ? atoi(strchr(e, ':') + 1) : 0;
    }
    if ((int)k == fail_blk && fail_n > 0) { fail_n--; return (int)0x80220183u; }
#endif
    return plat_file_read_at(rom_f, rom_f_off + k * CBLK, p, CBLK);
}

/* Block k of the ROM (word-swapped), from the cache or read now from the Memory Stick. */
static const uint8_t* rom_block(uint32_t k) {
    int s = blk_slot[k];
    if (s >= 0) { slot_used[s] = ++use_clock; g_perf.rom_hits++; return cache + (uint32_t)s * CBLK; }
    uint32_t best = 0;
    for (uint32_t i = 0; i < n_slots; i++) {
        if (slot_blk[i] < 0) { best = i; break; }
        if (slot_used[i] < slot_used[best]) best = i;
    }
    if (slot_blk[best] >= 0) blk_slot[slot_blk[best]] = -1;
    uint8_t* p = cache + best * CBLK;
    uint64_t t = plat_time_us();
    /* The Memory Stick can fail a read: try again, then after a pause with the file opened again.
     * If it still fails, stop with a message: the game run on zeros executes garbage and hangs
     * (seen on the PSP after error 80220183), and the console then froze on the way out. */
    plat_io_lock();
    int got = rom_read(k, p), first = got, tries = 1;
    for (; got != (int)CBLK && tries < 5 && rom_f; tries++) {
        if (tries >= 2) {
            plat_sleep_us(100000u * (uint32_t)tries);
            plat_file_close(rom_f);
            rom_f = plat_file_open(rom_path);
            if (!rom_f) break;
        }
        got = rom_read(k, p);
    }
    plat_io_unlock();
    if (got != (int)CBLK) {
        LOGE(LOG_PI, "ROM read failed %d times at 0x%08X (result %08X, first %08X): copy EBOOT.PBP to the Memory Stick again; if it happens again, the Memory Stick has a problem",
             tries, (unsigned)(k * CBLK), (unsigned)got, (unsigned)first);
        rt_fatal("Memory Stick read error %08X (ROM 0x%06X)", (unsigned)got, (unsigned)(k * CBLK));
    }
    if (tries > 1) LOG_N(10, LV_WARN, LOG_PI, "ROM read at 0x%08X failed (result %08X) and worked on try %d", (unsigned)(k * CBLK), (unsigned)first, tries);
    to_wordswapped(p, CBLK);
    slot_blk[best] = (int16_t)k;
    blk_slot[k] = (int16_t)best;
    slot_used[best] = ++use_clock;
    g_perf.rom_misses++;
    g_perf.rom_miss_us += plat_time_us() - t;
    return p;
}

void rom_close(void) {
    if (rom_f) { plat_file_close(rom_f); rom_f = NULL; }
}

/* PI DMA cartridge -> RDRAM. vaddr is a CPU address (KSEG0/KSEG1, a TLB-mapped one, or physical). */
void rom_to_rdram(uint32_t vaddr, uint32_t rom_off, uint32_t len) {
#ifdef MT_HOST
    static FILE* tr;                      /* MT_DMA_TRACE=file: one line per DMA, to size the ROM cache */
    if (!tr && getenv("MT_DMA_TRACE")) tr = fopen(getenv("MT_DMA_TRACE"), "w");
    if (tr) fprintf(tr, "%u %u %u %d\n", (unsigned)g_vi_count, (unsigned)rom_off, (unsigned)len, sched_current_id());
#endif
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
        /* src[x - base] holds ROM byte x ^ 3 (base is a multiple of 4) */
        const uint8_t* src = g_rom;
        uint32_t base = 0;
        if (!g_rom) {
            uint32_t k = rom_off / CBLK, left = (k + 1) * CBLK - rom_off;
            if (chunk > left) chunk = left;      /* never cross a cache block */
            src = rom_block(k);
            base = k * CBLK;
        }
        /* Word-swapped storage: a native u32 at 4k is the N64 word at 4k. Bytes until the RDRAM side
         * is word-aligned, then whole words: a memcpy when the ROM side is aligned too, else each
         * word put together from two ROM words (audio sample DMAs are 2-byte aligned). */
        uint32_t i = 0;
        while (i < chunk && ((phys + i) & 3)) { g_rdram[(phys + i) ^ 3] = src[((rom_off + i) ^ 3) - base]; i++; }
        uint32_t words = (chunk - i) / 4, d = (rom_off + i) & 3;
        const uint8_t* s0 = src + (rom_off + i - d - base);          /* word-aligned */
        if (d == 0) {
            memcpy(g_rdram + phys + i, s0, words * 4);
        } else {
            uint32_t* dst = (uint32_t*)(g_rdram + phys + i);
            const uint32_t* s = (const uint32_t*)s0;
            uint32_t sh = 8 * d;
            for (uint32_t j = 0; j < words; j++) dst[j] = (s[j] << sh) | (s[j + 1] >> (32 - sh));
        }
        i += words * 4;
        for (; i < chunk; i++) g_rdram[(phys + i) ^ 3] = src[((rom_off + i) ^ 3) - base];
        vaddr += chunk; rom_off += chunk; len -= chunk;
    }
}
