/*
 * Which keys a keyboard's input report holds, from its HID report descriptor: key bitmaps (N-key rollover) and lists of
 * key codes (the 8-byte boot layout), with or without report ids. No console code: tools/test-hid-keys.c runs it on a PC.
 */
#ifndef LX_HID_KEYS_H
#define LX_HID_KEYS_H

#include <stdint.h>
#include <string.h>

#define HID_KEY_FIELDS 48
#define HID_KEY_REPORTS 8

struct hid_keys {
    int numbered; /* reports start with their id */
    int count;
    struct {
        uint8_t report;            /* index into ids */
        uint8_t list;              /* key codes, else one bit per key */
        uint8_t size;              /* bits per value */
        uint8_t first;             /* the first value's usage (bitmap), or the usage of `minimum` (list) */
        uint16_t values;
        uint32_t offset;           /* bits, after the id */
        int32_t minimum;           /* list: the lowest value */
        uint32_t bits;             /* the report needs to be at least this long */
    } field[HID_KEY_FIELDS];
    int reports;
    uint8_t ids[HID_KEY_REPORTS];
    uint32_t length[HID_KEY_REPORTS]; /* bits, without the id */
    uint8_t held[HID_KEY_REPORTS][32];
};

static int hid_keys_report(struct hid_keys *k, uint8_t id) {
    for (int i = 0; i < k->reports; i++)
        if (k->ids[i] == id) return i;
    if (k->reports == HID_KEY_REPORTS) return -1;
    k->ids[k->reports] = id;
    return k->reports++;
}

static void hid_keys_add(struct hid_keys *k, int report, int list, uint32_t offset, uint32_t size, uint32_t values,
                         uint32_t first, int32_t minimum) {
    if (k->count == HID_KEY_FIELDS || !values || first > 0xff || size > 32) return;
    if (!list && values > 0x100 - first) values = 0x100 - first;
    __typeof__(k->field[0]) *f = &k->field[k->count++];
    f->report = (uint8_t)report;
    f->list = (uint8_t)list;
    f->size = (uint8_t)size;
    f->first = (uint8_t)first;
    f->values = (uint16_t)values;
    f->offset = offset;
    f->minimum = minimum;
    f->bits = offset + size * values;
}

/* Returns the number of key fields: 0 = not a keyboard. */
static int hid_keys_parse(struct hid_keys *k, const uint8_t *d, uint32_t n) {
    struct { uint32_t page, size, count; int32_t minimum; uint8_t id; } g = { 0 }, stack[4];
    uint32_t usages[64], usage_count = 0, lo = 0, hi = 0;
    int depth = 0, range = 0;
    memset(k, 0, sizeof *k);
    for (uint32_t i = 0; i < n;) {
        const uint8_t tag = d[i++];
        if (tag == 0xfe) { /* long item: size, tag, data */
            if (i >= n) break;
            i += 2u + d[i];
            continue;
        }
        const uint32_t size = (tag & 3) == 3 ? 4 : tag & 3;
        if (size > n - i) break;
        uint32_t v = 0;
        for (uint32_t b = 0; b < size; b++) v |= (uint32_t)d[i + b] << 8 * b;
        const int32_t s = size == 1 ? (int8_t)v : size == 2 ? (int16_t)v : (int32_t)v;
        i += size;
        const uint32_t usage = size == 4 ? v : (g.page << 16 | v);
        switch (tag & 0xfc) {
        case 0x04: g.page = v & 0xffff; break;
        case 0x14: g.minimum = s; break;
        case 0x74: g.size = v; break;
        case 0x94: g.count = v; break;
        case 0x84: g.id = (uint8_t)v; k->numbered = 1; break;
        case 0xa4: if (depth < 4) stack[depth++] = g; break;
        case 0xb4: if (depth) g = stack[--depth]; break;
        case 0x08: if (usage_count < 64) usages[usage_count++] = usage; break;
        case 0x18: lo = usage; range = 1; break;
        case 0x28: hi = usage; break;
        case 0x80: { /* Input */
            const int r = hid_keys_report(k, g.id);
            if (r < 0 || g.size > 32 || g.count > 4096 || k->length[r] > 0x8000) {
                memset(k, 0, sizeof *k); /* nothing a keyboard sends */
                return 0;
            }
            const uint32_t at = k->length[r];
            k->length[r] += g.size * g.count;
            if (!(v & 1) && g.size) { /* data, not padding */
                if (!(v & 2)) { /* array: each value is a key code */
                    if (range && lo >> 16 == 7) hid_keys_add(k, r, 1, at, g.size, g.count, lo & 0xffff, g.minimum);
                } else if (range && lo >> 16 == 7 && hi >= lo) {
                    const uint32_t keys = hi - lo + 1;
                    hid_keys_add(k, r, 0, at, g.size, g.count < keys ? g.count : keys, lo & 0xffff, 0);
                } else {
                    for (uint32_t u = 0; !range && u < usage_count && u < g.count; u++)
                        if (usages[u] >> 16 == 7) hid_keys_add(k, r, 0, at + u * g.size, g.size, 1, usages[u] & 0xffff, 0);
                }
            }
        } /* fall through */
        case 0x90: case 0xb0: case 0xa0: case 0xc0: /* Output, Feature, collections: the usages are spent */
            usage_count = lo = hi = 0;
            range = 0;
            break;
        }
    }
    return k->count;
}

/* The longest input report in bytes, its id included. */
static uint32_t hid_keys_longest(const struct hid_keys *k) {
    uint32_t bits = 0;
    for (int i = 0; i < k->reports; i++)
        if (k->length[i] > bits) bits = k->length[i];
    return (bits + 7) / 8 + (k->numbered ? 1 : 0);
}

static uint32_t hid_keys_bits(const uint8_t *d, uint32_t at, uint32_t size) {
    uint32_t v = 0;
    for (uint32_t b = 0; b < size; b++) v |= (uint32_t)(d[(at + b) >> 3] >> ((at + b) & 7) & 1) << b;
    return v;
}

/* Takes in one report and writes every key held now, a bit per HID usage. Returns 0 (keys untouched) for a report that
   says nothing about keys. */
static int hid_keys_read(struct hid_keys *k, const uint8_t *report, uint32_t n, uint8_t keys[32]) {
    uint8_t held[32] = { 0 };
    int r = -1, seen = 0;
    const uint8_t id = k->numbered && n ? report[0] : 0;
    for (int i = 0; i < k->reports; i++)
        if (k->ids[i] == id) r = i;
    if (r < 0 || !n) return 0;
    if (k->numbered) {
        report++;
        n--;
    }
    for (int i = 0; i < k->count; i++) {
        const __typeof__(k->field[0]) *f = &k->field[i];
        if (f->report != r || f->bits > n * 8) continue;
        seen = 1;
        for (uint32_t v = 0; v < f->values; v++) {
            const uint32_t x = hid_keys_bits(report, f->offset + v * f->size, f->size);
            uint32_t usage = f->first + v;
            if (f->list) {
                if ((int64_t)x < f->minimum) continue;
                usage = f->first + (x - (uint32_t)f->minimum);
                if (usage >= 1 && usage <= 3) return 0; /* too many keys at once: the last state stands */
            } else if (!x) {
                continue;
            }
            if (usage >= 4 && usage <= 0xff) held[usage >> 3] |= (uint8_t)(1u << (usage & 7));
        }
    }
    if (!seen) return 0;
    memcpy(k->held[r], held, sizeof held);
    memset(keys, 0, 32);
    for (int i = 0; i < k->reports; i++)
        for (int b = 0; b < 32; b++) keys[b] |= k->held[i][b];
    return 1;
}

#endif
