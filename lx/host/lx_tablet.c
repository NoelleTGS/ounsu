/*
 * USB drawing tablets (ABI 11): the HID interfaces of one USB device, for OpenTabletDriver inside osu-framework, which
 * knows the tablets (which VID:PID, how to switch them on, what their reports mean) but has no USB access here.
 *
 * The first device whose VID:PID the program asked for is taken with all its HID interfaces (lx_usb.c). The program's
 * threads hand the device's thread their requests (g_req) and empty the queues.
 */
#include <stdlib.h>

#include "lx_usb.h"

#include "lx_host.h"

#define MAX_IDS 512
#define QUEUE 512 /* reports: half a second at 1 kHz */

/* Shared with the program's threads, under g_lock. */
static Mutex g_lock;
static CondVar g_cond; /* a report came, a request is done, the device is gone */
static uint32_t g_ids[MAX_IDS];
static int g_id_count, g_known_count; /* known: kept when the program stops looking */
static uint32_t g_generation; /* of the open device; 0 is never used */
static int g_count;           /* its interfaces, 0 = none open */
static struct lx_tablet_iface g_info[LX_TABLET_IFACES];
static struct {
    u8 *data;     /* QUEUE reports of `size` bytes */
    u16 length[QUEUE];
    u32 size, written; /* written counts up for good, so every reader has a position of its own */
} g_queue[LX_TABLET_IFACES];
static struct {
    int waiting, done, result;
    uint32_t generation;
    int index, op, size;
    u8 data[PAGE];
} g_req;
static Mutex g_req_lock; /* one request at a time */

static Mutex g_thread_lock;
static int enabled(void);
static int wanted(u16 vid, u16 pid);
static void serve_request(void);
static const char *read_reports(struct usb_dev *d, u32 *reports);
static void closing(void);
static struct usb_dev g_tablet = {
    .name = "lx-tablet", .enabled = enabled, .wanted = wanted, .idle = serve_request, .run = read_reports, .closing = closing,
};
_Static_assert(USB_IFACES == LX_TABLET_IFACES, "interfaces");

/* ---- the program's requests ------------------------------------------------------------------------------------- */

static int start_reading(int index, int size) {
    struct iface *f = &g_tablet.iface[index];
    if (g_queue[index].data) return 0; /* already on */
    if (!f->in_address || !f->in_mps || size < 1) return -1;
    size = (size + f->in_mps - 1) / f->in_mps * f->in_mps; /* whole packets: a longer one than asked for is an error */
    if (size > PAGE) return -1;
    u8 *data = malloc((size_t)size * QUEUE);
    if (!data || !usb_open_pipe(f, &f->in, f->in_address)) {
        free(data);
        return -1;
    }
    f->in.size = size;
    mutexLock(&g_lock);
    g_queue[index].size = size;
    g_queue[index].written = 0;
    g_queue[index].data = data;
    mutexUnlock(&g_lock);
    return 0;
}

static int serve(int index, int op, u8 *data, int size) {
    struct iface *f = &g_tablet.iface[index];
    const int skip = size && data[0] == 0;
    int n;
    switch (op) {
    case LX_TABLET_START:
        return start_reading(index, size);
    case LX_TABLET_WRITE:
        return size ? usb_write_report(f, data, size) : -1;
    case LX_TABLET_SET_FEATURE:
        if (!size) return -1;
        return usb_control(f, (SetupPacket){ 0x21, 0x09, (u16)(0x0300 | data[0]), f->number, (u16)(size - skip) }, data + skip);
    case LX_TABLET_GET_FEATURE:
        if (!size) return -1;
        return usb_control(f, (SetupPacket){ 0xa1, 0x01, (u16)(0x0300 | data[0]), f->number, (u16)(size - skip) }, data + skip);
    case LX_TABLET_STRING: /* in: the index; out: UTF-16 without the descriptor's header */
        n = usb_control(f, (SetupPacket){ 0x80, 0x06, (u16)(0x0300 | data[0]), 0x0409, 255 }, data);
        if (n < 2 || data[1] != 3) return -1;
        memmove(data, data + 2, n - 2);
        return n - 2;
    }
    return -1;
}

static void serve_request(void) {
    static u8 data[PAGE];
    mutexLock(&g_lock);
    if (!g_req.waiting) {
        mutexUnlock(&g_lock);
        return;
    }
    const int index = g_req.index, op = g_req.op, size = g_req.size;
    const int ok = g_count && g_req.generation == g_generation && index >= 0 && index < g_count;
    memcpy(data, g_req.data, sizeof data);
    mutexUnlock(&g_lock);
    int result = ok ? serve(index, op, data, size) : -1;
    mutexLock(&g_lock);
    memcpy(g_req.data, data, sizeof data);
    g_req.result = result;
    g_req.waiting = 0;
    g_req.done = 1;
    condvarWakeAll(&g_cond);
    mutexUnlock(&g_lock);
}

static int wanted(u16 vid, u16 pid) {
    int found = 0;
    mutexLock(&g_lock);
    for (int i = 0; i < g_id_count && !found; i++) found = g_ids[i] == ((uint32_t)vid << 16 | pid);
    mutexUnlock(&g_lock);
    return found;
}

static int enabled(void) {
    mutexLock(&g_lock);
    int n = g_id_count;
    mutexUnlock(&g_lock);
    return n;
}

/* The program has said which devices are tablets. */
int lx_tablet_list_known(void) {
    mutexLock(&g_lock);
    int n = g_known_count;
    mutexUnlock(&g_lock);
    return n > 0;
}

int lx_tablet_knows(uint16_t vid, uint16_t pid) {
    int found = 0;
    mutexLock(&g_lock);
    for (int i = 0; i < g_known_count && !found; i++) found = g_ids[i] == ((uint32_t)vid << 16 | pid);
    mutexUnlock(&g_lock);
    return found;
}

/* ---- reading ---------------------------------------------------------------------------------------------------- */

/* Reads until the device is gone or no longer wanted, and serves the program's requests meanwhile. */
static const char *read_reports(struct usb_dev *d, u32 *reports) {
    mutexLock(&g_lock);
    if (!++g_generation) g_generation = 1;
    for (int i = 0; i < d->open; i++) {
        const struct iface *f = &d->iface[i];
        struct lx_tablet_iface *info = &g_info[i];
        *info = (struct lx_tablet_iface){ .generation = g_generation, .vid = d->vid, .pid = d->pid, .number = f->number };
        info->descriptor_size = f->descriptor_size;
        memcpy(info->descriptor, f->descriptor, f->descriptor_size);
    }
    g_count = d->open;
    mutexUnlock(&g_lock);

    while (!d->quit) {
        Waiter waits[2 + USB_IFACES];
        int reading[USB_IFACES], n = 0;
        if (!wanted(d->vid, d->pid)) return "no longer wanted";
        waits[0] = waiterForUEvent(&d->change);
        waits[1] = waiterForHandle(d->available);
        for (int i = 0; i < d->open; i++) {
            struct pipe *p = &d->iface[i].in;
            if (!g_queue[i].data) continue;
            if (!p->pending && R_FAILED(usb_submit(p, p->size))) return "a read was refused";
            waits[2 + n] = waiterForHandle(p->event);
            reading[n++] = i;
        }
        s32 which = -1;
        Result rc = waitObjects(&which, waits, 2 + n, 2 * SECOND);
        if (R_FAILED(rc) || which == 1) { /* quiet for a while, or the set of devices changed */
            if (R_SUCCEEDED(rc)) svcResetSignal(d->available);
            if (!usb_still_attached(d)) return "unplugged";
            continue;
        }
        if (which == 0) {
            serve_request();
            continue;
        }
        const int i = reading[which - 2];
        struct pipe *p = &d->iface[i].in;
        XferReport rep;
        svcResetSignal(p->event);
        armDCacheFlush(p->data, p->size);
        if (!usb_reap(p, &rep)) continue;
        if (rep.result || rep.id != p->xfer || rep.transferred > p->size) {
            lx_logf("%s: read result 0x%x", d->name, rep.result);
            return "a read failed";
        }
        mutexLock(&g_lock);
        u32 slot = g_queue[i].written % QUEUE;
        memcpy(g_queue[i].data + (size_t)slot * p->size, p->data, rep.transferred);
        g_queue[i].length[slot] = (u16)rep.transferred;
        g_queue[i].written++;
        condvarWakeAll(&g_cond);
        mutexUnlock(&g_lock);
        ++*reports;
    }
    return "exit";
}

static void closing(void) {
    mutexLock(&g_lock);
    g_count = 0;
    for (int i = 0; i < LX_TABLET_IFACES; i++) {
        free(g_queue[i].data);
        memset(&g_queue[i], 0, sizeof g_queue[i]);
    }
    condvarWakeAll(&g_cond);
    mutexUnlock(&g_lock);
}

/* ---- the program's side ----------------------------------------------------------------------------------------- */

void lx_tablet_watch(const uint32_t *ids, int count) {
    mutexLock(&g_thread_lock);
    if (count > MAX_IDS) count = MAX_IDS;
    mutexLock(&g_lock);
    if (count > 0) memcpy(g_ids, ids, (size_t)count * sizeof *ids);
    if (count > 0) g_known_count = count;
    g_id_count = count > 0 ? count : 0;
    mutexUnlock(&g_lock);
    if (count > 0) usb_dev_start(&g_tablet);
    else usb_dev_changed(&g_tablet);
    mutexUnlock(&g_thread_lock);
    lx_logf("lx-tablet: looking for %d kinds of tablet", count);
}

int lx_tablet_interfaces(struct lx_tablet_iface *out, int max) {
    mutexLock(&g_lock);
    int n = g_count < max ? g_count : max;
    if (n > 0) memcpy(out, g_info, (size_t)n * sizeof *out);
    mutexUnlock(&g_lock);
    lx_exit_check();
    return n;
}

int lx_tablet_request(uint32_t generation, int index, int op, uint8_t *data, int size, int max) {
    int result = -1;
    if (size < 0 || max < 0 || (op != LX_TABLET_START && size > PAGE)) return -1;
    mutexLock(&g_req_lock);
    mutexLock(&g_lock);
    if (g_tablet.thread_state == 1 && g_count && generation == g_generation) {
        memset(g_req.data, 0, sizeof g_req.data);
        if (op != LX_TABLET_START && data) memcpy(g_req.data, data, (size_t)size);
        g_req.generation = generation;
        g_req.index = index;
        g_req.op = op;
        g_req.size = size;
        g_req.done = 0;
        g_req.waiting = 1;
        usb_dev_changed(&g_tablet);
        for (int i = 0; i < 50 && !g_req.done && !lx_exiting(); i++) condvarWaitTimeout(&g_cond, &g_lock, 100 * MS);
        if (g_req.done) {
            result = g_req.result;
            if (result > 0 && data && (op == LX_TABLET_GET_FEATURE || op == LX_TABLET_STRING))
                memcpy(data, g_req.data, (size_t)(result < max ? result : max));
        }
        g_req.waiting = 0;
    }
    mutexUnlock(&g_lock);
    mutexUnlock(&g_req_lock);
    lx_exit_check();
    return result;
}

/* The next report after *position (start with 0: the oldest there is). Returns its length, 0 if none came in time, -1
   when the device is gone. Every reader sees every report, unless it falls half a second behind. */
int lx_tablet_read(uint32_t generation, int index, uint32_t *position, uint8_t *out, int max, int timeout_ms) {
    int n = 0;
    mutexLock(&g_lock);
    for (int waited = 0;; waited = 1) {
        if (!g_count || generation != g_generation || index < 0 || index >= g_count || !g_queue[index].data) {
            n = -1;
            break;
        }
        u32 behind = g_queue[index].written - *position;
        if (behind) {
            if (behind > QUEUE) *position = g_queue[index].written - QUEUE;
            u32 slot = (*position)++ % QUEUE;
            n = g_queue[index].length[slot];
            if (n > max) n = max;
            memcpy(out, g_queue[index].data + (size_t)slot * g_queue[index].size, (size_t)n);
            if (n) break;
            continue; /* an empty report */
        }
        if (waited || lx_exiting()) break;
        condvarWaitTimeout(&g_cond, &g_lock, (u64)timeout_ms * MS);
    }
    mutexUnlock(&g_lock);
    lx_exit_check();
    return n;
}
