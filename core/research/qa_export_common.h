/* phangrade.emu_export.v1. Wire structs are for little-endian hosts.
 * Guest RAM remains in guest byte order. Offsets are absolute file offsets. */
#ifndef QA_EXPORT_COMMON_H
#define QA_EXPORT_COMMON_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define QA_EXPORT_SCHEMA "phangrade.emu_export.v1"
#define QA_DRAW_MAGIC UINT32_C(0x57524450)
#define QA_PAGE_BYTES 4096u
enum { QA_DC = 1, QA_GC, QA_XBOX, QA_X360 };
enum { QA_TRI_LIST, QA_TRI_STRIP, QA_QUADS, QA_LINES, QA_POINTS };
enum { QA_MATRICES = 1, QA_VS = 2, QA_PS = 4, QA_PRE = 8, QA_POST = 16,
       QA_INDICES = 32, QA_SCREEN_INV_W = 64 };

#pragma pack(push, 1)
typedef struct QaGeomHeader {
    char magic[8];
    uint32_t version, console_id, flags, reserved[3];
} QaGeomHeader;

typedef struct QaDraw {
    uint32_t record_magic, vblank, draw_n;
    uint16_t topo, flags;
    uint32_t matrix_floats, pre_vtx_count;
    uint16_t pre_vtx_stride_floats, active_slot_count;
    uint32_t post_vtx_count;
    uint16_t post_vtx_stride_floats, index_stride_bytes;
    uint32_t index_count, payload_fnv1a64_lo, payload_fnv1a64_hi;
} QaDraw;

typedef struct QaPostVertex {
    float x, y, z, w, u, v;
    uint32_t base, offset;
} QaPostVertex;

typedef struct QaRamHeader {
    char magic[8];
    uint32_t version, region_count;
} QaRamHeader;

typedef struct QaRamPacket {
    uint32_t vblank;
    uint16_t region_id, mode;
    uint32_t entry_count, reserved;
} QaRamPacket;

typedef struct QaRamDelta {
    uint32_t page_index;
    uint64_t page_fnv1a64;
} QaRamDelta;

typedef struct QaPad {
    uint32_t read_index, vblank, buttons;
    uint8_t left, right;
    int8_t x, y;
} QaPad;

typedef struct QaOtherPad {
    QaPad pad;
    uint8_t player, connected;
    int8_t rx, ry;
} QaOtherPad;

typedef struct QaWav {
    char riff[4];
    uint32_t file_bytes_minus_8;
    char wave_fmt[8];
    uint32_t fmt_size;
    uint16_t format, channels;
    uint32_t rate, bytes_per_second;
    uint16_t block_align, bits;
    char data[4];
    uint32_t data_bytes;
} QaWav;
#pragma pack(pop)

#if defined(__cplusplus)
#define QA_ASSERT static_assert
#else
#define QA_ASSERT _Static_assert
#endif
QA_ASSERT(sizeof(QaGeomHeader) == 32 && sizeof(QaDraw) == 48 && sizeof(QaPostVertex) == 32, "PGEOM001");
QA_ASSERT(sizeof(QaRamHeader) == 16 && sizeof(QaRamPacket) == 16 && sizeof(QaRamDelta) == 12, "PRAM4K01");
QA_ASSERT(sizeof(QaWav) == 44 && sizeof(QaPad) == 16 && sizeof(QaOtherPad) == 20, "WAV/PORTREC1");
#undef QA_ASSERT

/* Match dc_state.c hash64, including its nonstandard decimal offset basis. */
static inline uint64_t qa_fnv1a64(const void *data, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = UINT64_C(1469598103934665603), word;
    const uint64_t prime = UINT64_C(1099511628211);
    for (; bytes >= 8; bytes -= 8, p += 8) {
        memcpy(&word, p, 8);
        h = (h ^ word) * prime;
    }
    for (; bytes; --bytes) h = (h ^ *p++) * prime;
    return h;
}

static inline uint64_t qa_page_fold(uint64_t hash, uint32_t page)
{
    unsigned n = page & 63;
    return n ? (hash << n) | (hash >> (64 - n)) : hash;
}

static inline int qa_geom_begin(FILE *f, uint32_t console_id)
{
    QaGeomHeader h = {{'P','G','E','O','M','0','0','1'}, 1, console_id, 0, {0,0,0}};
    return fwrite(&h, sizeof h, 1, f) == 1;
}

/* Payload includes the internal slot/index padding, excludes inter-record padding. */
static inline int qa_geom_write(FILE *f, QaDraw h, const void *payload, size_t bytes)
{
    static const uint8_t zeros[16] = {0};
    size_t pad = (16 - (bytes & 15)) & 15;
    uint64_t hash = qa_fnv1a64(payload, bytes);
    h.record_magic = QA_DRAW_MAGIC;
    h.payload_fnv1a64_lo = (uint32_t)hash;
    h.payload_fnv1a64_hi = (uint32_t)(hash >> 32);
    return fwrite(&h, sizeof h, 1, f) == 1 && (!bytes || fwrite(payload, 1, bytes, f) == bytes)
        && fwrite(zeros, 1, pad, f) == pad;
}

static inline int qa_ram_begin(FILE *f, uint32_t regions)
{
    QaRamHeader h = {{'P','R','A','M','4','K','0','1'}, 1, regions};
    return fwrite(&h, sizeof h, 1, f) == 1;
}

/* Entries are uint64_t[] for mode 0 and QaRamDelta[] for mode 1. */
static inline int qa_ram_write(FILE *f, QaRamPacket packet, const void *entries)
{
    size_t stride = packet.mode ? sizeof(QaRamDelta) : sizeof(uint64_t);
    return packet.mode <= 1 && fwrite(&packet, sizeof packet, 1, f) == 1
        && (!packet.entry_count || fwrite(entries, stride, packet.entry_count, f) == packet.entry_count);
}

/* Write once with zero frames and again at close, after streaming stereo s16le. */
static inline int qa_wav_header(FILE *f, uint32_t rate, uint64_t frames)
{
    uint32_t bytes = (uint32_t)frames * 4;
    QaWav h = {{'R','I','F','F'}, 36 + bytes, {'W','A','V','E','f','m','t',' '},
               16, 1, 2, rate, rate * 4, 4, 16, {'d','a','t','a'}, bytes};
    return frames <= (UINT32_MAX - 36) / 4 && fseek(f, 0, SEEK_SET) == 0 && fwrite(&h, sizeof h, 1, f) == 1;
}
#endif
