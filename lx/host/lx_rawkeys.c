/*
 * USB keyboards read directly (ABI 12): hid samples a keyboard 125 times a second, usb:hs hands over every report when it
 * comes. Only the standard keyboard interface (class 03/01/01) of one keyboard is taken; see lx_usb.c for the rest.
 *
 * Every change of the held keys is queued, so a key pressed and released between two polls isn't lost.
 */
#include "lx_usb.h"

#include "lx_hid_keys.h"
#include "lx_host.h"

#define QUEUE 256

static Mutex g_lock;
static struct { uint8_t keys[32]; u64 tick; } g_queue[QUEUE];
static u32 g_written; /* counts up for good */
static int g_connected;
static u64 g_delay_sum, g_delay_max; /* from a report's arrival until the program read it, ticks */
static u32 g_delays;
static volatile int g_on;
static volatile u64 g_on_since; /* tick */

static int enabled(void) { return g_on; }
/* Some tablets have a keyboard interface for their buttons: they are lx_tablet.c's. At the start the program may not have
   said yet which those are (it never does with tablets switched off). */
static int wanted(u16 vid, u16 pid) {
    if (!g_on || (!lx_tablet_list_known() && armTicksToNs(armGetSystemTick() - g_on_since) < 15 * SECOND)) return 0;
    return !lx_tablet_knows(vid, pid);
}

/* A receiver for a keyboard and a mouse would leave the console without its mouse. */
static const char *refuse(struct usb_dev *d, int listed) {
    for (int i = 0; i < listed; i++) {
        const u8 *itf = d->list[i].raw + 0x2a;
        if (profile_instance(&d->list[i]) == d->id && itf[5] == 3 && itf[6] == 1 && itf[7] == 2) return "it is a mouse too";
    }
    return NULL;
}

static void queue(const uint8_t keys[32]) {
    mutexLock(&g_lock);
    memcpy(g_queue[g_written % QUEUE].keys, keys, 32);
    g_queue[g_written % QUEUE].tick = armGetSystemTick();
    g_written++;
    mutexUnlock(&g_lock);
}

static const char *run(struct usb_dev *d, u32 *reports) {
    static struct hid_keys parsers[USB_IFACES];
    uint8_t held[USB_IFACES][32] = { 0 }, last[32] = { 0 };
    u32 changes = 0, quick = 0;
    u64 previous = 0, shortest = ~0ull;
    int reading[USB_IFACES], count = 0;
    const char *why = "exit";

    for (int i = 0; i < d->open; i++) {
        struct iface *f = &d->iface[i];
        if (!f->in_address || !f->in_mps || !hid_keys_parse(&parsers[i], f->descriptor, f->descriptor_size)) continue;
        u32 size = (hid_keys_longest(&parsers[i]) + f->in_mps - 1) / f->in_mps * f->in_mps; /* whole packets */
        if (!size || size > PAGE || !usb_open_pipe(f, &f->in, f->in_address)) continue;
        f->in.size = size;
        reading[count++] = i;
        lx_logf("lx-rawkeys: interface %u: %d key fields, reports up to %u bytes", f->number, parsers[i].count,
                hid_keys_longest(&parsers[i]));
    }
    if (!count) return "no keys in its reports";
    mutexLock(&g_lock);
    g_connected = 1;
    g_delay_sum = g_delay_max = g_delays = 0;
    mutexUnlock(&g_lock);

    while (!d->quit) {
        Waiter waits[2 + USB_IFACES];
        if (!wanted(d->vid, d->pid)) {
            why = "no longer wanted";
            break;
        }
        waits[0] = waiterForUEvent(&d->change);
        waits[1] = waiterForHandle(d->available);
        int refused = 0;
        for (int i = 0; i < count; i++) {
            struct pipe *p = &d->iface[reading[i]].in;
            if (!p->pending && R_FAILED(usb_submit(p, p->size))) refused = 1;
            waits[2 + i] = waiterForHandle(p->event);
        }
        if (refused) {
            why = "a read was refused";
            break;
        }
        s32 which = -1;
        Result rc = waitObjects(&which, waits, 2 + count, 2 * SECOND);
        if (R_FAILED(rc) || which == 1) { /* no key for a while, or the set of devices changed */
            if (R_SUCCEEDED(rc)) svcResetSignal(d->available);
            if (!usb_still_attached(d)) {
                why = "unplugged";
                break;
            }
            continue;
        }
        if (which == 0) continue;
        const int i = reading[which - 2];
        struct pipe *p = &d->iface[i].in;
        XferReport rep;
        svcResetSignal(p->event);
        armDCacheFlush(p->data, p->size);
        if (!usb_reap(p, &rep)) continue;
        if (rep.result || rep.id != p->xfer || rep.transferred > p->size) {
            lx_logf("lx-rawkeys: read result 0x%x", rep.result);
            why = "a read failed";
            break;
        }
        ++*reports;
        if (!hid_keys_read(&parsers[i], p->data, (u32)rep.transferred, held[i])) continue;
        uint8_t now[32] = { 0 };
        for (int k = 0; k < USB_IFACES; k++)
            for (int b = 0; b < 32; b++) now[b] |= held[k][b];
        if (!memcmp(now, last, sizeof now)) continue;
        memcpy(last, now, sizeof now);
        queue(now);
        const u64 tick = armGetSystemTick(), gap = tick - previous;
        if (previous && gap < shortest) shortest = gap;
        if (previous && armTicksToNs(gap) < 7 * MS) quick++;
        previous = tick;
        changes++;
    }

    mutexLock(&g_lock);
    const u64 average = g_delays ? armTicksToNs(g_delay_sum / g_delays) / 1000 : 0, max = armTicksToNs(g_delay_max) / 1000;
    mutexUnlock(&g_lock);
    lx_logf("lx-rawkeys: %u key changes, %u of them within 7 ms of the last one (shortest %lu us); read by the game after "
            "%lu us on average, %lu us at most", changes, quick, changes > 1 ? (unsigned long)(armTicksToNs(shortest) / 1000) : 0ul,
            (unsigned long)average, (unsigned long)max);
    return why;
}

static void closing(void) {
    static const uint8_t none[32];
    queue(none); /* nothing stays held */
    mutexLock(&g_lock);
    g_connected = 0;
    mutexUnlock(&g_lock);
}

static struct usb_dev g_keyboard = {
    .name = "lx-rawkeys", .boot_keyboards = 1, .enabled = enabled, .wanted = wanted, .refuse = refuse, .run = run,
    .closing = closing,
};

void lx_rawkeys_watch(int on) {
    static Mutex lock;
    mutexLock(&lock);
    if (g_on != !!on) {
        g_on_since = armGetSystemTick();
        g_on = !!on;
        lx_logf("lx-rawkeys: reading USB keyboards directly: %s", on ? "on" : "off");
        if (on) usb_dev_start(&g_keyboard);
        else usb_dev_changed(&g_keyboard);
    }
    mutexUnlock(&lock);
}

/* The held keys after the next change since *position (start with 0). 1: there was one; 0: no change; -1: no change and no
   keyboard is open. */
int lx_rawkeys_read(uint32_t *position, uint8_t keys[32]) {
    int r = 1;
    mutexLock(&g_lock);
    u32 behind = g_written - *position;
    if (behind) {
        if (behind > QUEUE) *position = g_written - QUEUE;
        const __typeof__(g_queue[0]) *q = &g_queue[*position % QUEUE];
        memcpy(keys, q->keys, 32);
        const u64 delay = armGetSystemTick() - q->tick;
        g_delay_sum += delay;
        if (delay > g_delay_max) g_delay_max = delay;
        g_delays++;
        ++*position;
    } else {
        r = g_connected ? 0 : -1;
    }
    mutexUnlock(&g_lock);
    lx_exit_check();
    return r;
}
