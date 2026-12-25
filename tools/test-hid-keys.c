/* PC test of lx/host/lx_hid_keys.h: cc -fsanitize=address,undefined -I lx/host tools/test-hid-keys.c -o /tmp/t && /tmp/t */
#include <stdio.h>
#include <stdlib.h>

#include "lx_hid_keys.h"

static int failed;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); failed = 1; } } while (0)
#define ON(k, u) ((k)[(u) >> 3] >> ((u) & 7) & 1)

static uint32_t hex(const char *s, uint8_t *out) {
    uint32_t n = 0;
    for (; s[0] && s[1]; s += 2) { char b[3] = { s[0], s[1], 0 }; out[n++] = (uint8_t)strtoul(b, NULL, 16); }
    return n;
}
static int held(const uint8_t *k) { int n = 0; for (int i = 0; i < 256; i++) n += ON(k, i); return n; }

int main(void) {
    static const char *boot = "05010906a101050719e029e71500250175019508810295017508810195057501050819012905910295017503910195067508150025650507190029658100c0";
    static const char *wooting = "05010906a101050815002501750195051901290591027503950191010507150025017501950819e029e781027501952e190429318102750295018101750195691933299b810275079501810175019508199d29a481027501952e19b029dd8102750295018101c0";
    static const char *analog = "0653ff0901a1010902150026ff00750895408102c0";
    static const char *numbered = "05010906a1018501050719e029e71500250175019508810295067508256519002965810085021904297325017501957081027508950181 01c0";
    uint8_t d[512], r[64], k[32], clean[512];
    struct hid_keys p;
    uint32_t n;

    n = hex(boot, d);
    CHECK(hid_keys_parse(&p, d, n) == 2 && hid_keys_longest(&p) == 8 && !p.numbered);
    memset(r, 0, 64); r[0] = 0x02; r[2] = 0x1d; r[3] = 0x1b;
    CHECK(hid_keys_read(&p, r, 8, k) && ON(k, 0xe1) && ON(k, 0x1d) && ON(k, 0x1b) && held(k) == 3);
    memset(r + 2, 1, 6);
    CHECK(!hid_keys_read(&p, r, 8, k) && held(k) == 3); /* rollover error */
    memset(r, 0, 64);
    CHECK(hid_keys_read(&p, r, 8, k) && !held(k));

    n = hex(wooting, d);
    CHECK(hid_keys_parse(&p, d, n) >= 5 && hid_keys_longest(&p) == 28);
    static const int bit[][2] = { { 0xe0, 0 }, { 0xe7, 7 }, { 0x04, 8 }, { 0x1d, 33 }, { 0x1b, 31 }, { 0x31, 53 }, { 0x33, 56 }, { 0x9b, 160 }, { 0x9d, 168 }, { 0xa4, 175 }, { 0xb0, 176 }, { 0xdd, 221 } };
    for (size_t i = 0; i < sizeof bit / sizeof *bit; i++) {
        memset(r, 0, 64); r[bit[i][1] >> 3] = (uint8_t)(1 << (bit[i][1] & 7));
        CHECK(hid_keys_read(&p, r, 28, k) && ON(k, bit[i][0]) && held(k) == 1);
    }
    CHECK(!hid_keys_read(&p, r, 0, k));

    n = hex(analog, d);
    CHECK(hid_keys_parse(&p, d, n) == 0);

    snprintf((char *)clean, sizeof clean, "%s", numbered);
    char *sp = strchr((char *)clean, ' '); memmove(sp, sp + 1, strlen(sp));
    n = hex((char *)clean, d);
    CHECK(hid_keys_parse(&p, d, n) == 3 && p.numbered && hid_keys_longest(&p) == 16);
    memset(r, 0, 64); r[0] = 1; r[2] = 0x1d;
    CHECK(hid_keys_read(&p, r, 8, k) && ON(k, 0x1d) && held(k) == 1);
    memset(r, 0, 64); r[0] = 2; r[1] = 1;
    CHECK(hid_keys_read(&p, r, 16, k) && ON(k, 0x04) && ON(k, 0x1d) && held(k) == 2); /* both reports count */
    r[0] = 9;
    CHECK(!hid_keys_read(&p, r, 16, k));

    srand(1); /* damaged descriptors: no crash, nothing out of bounds */
    for (int i = 0; i < 300000; i++) {
        n = hex(i & 1 ? wooting : boot, d);
        for (int c = rand() % 6; c >= 0; c--) d[rand() % n] = (uint8_t)rand();
        n -= (uint32_t)(rand() % 20);
        uint8_t *h = malloc(n), *q = malloc(28);
        memcpy(h, d, n);
        for (int b = 0; b < 28; b++) q[b] = (uint8_t)rand();
        hid_keys_parse(&p, h, n);
        for (uint32_t len = 0; len <= 28; len += 7) hid_keys_read(&p, q, len, k);
        free(h); free(q);
    }
    puts(failed ? "FAILED" : "all passed");
    return failed;
}
