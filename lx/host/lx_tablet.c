/*
 * USB drawing tablets (ABI 11): the HID interfaces of one USB device, for OpenTabletDriver inside osu-framework, which
 * knows the tablets (which VID:PID, how to switch them on, what their reports mean) but has no USB access here.
 *
 * usb:obsv lists what is plugged in without touching it. The first device whose VID:PID the program asked for is taken
 * from the system through usb:hs with all its HID interfaces, and the program gets their report descriptors, control
 * requests, writes and input reports. The layouts come from usbtool-ns2's documentation and from the console's own usb
 * sysmodule (FEASIBILITY.md 2026-12-03, 2026-12-24, 2026-12-25; probes/usbhs-control, usbhs-rate, usb-list). Rules this
 * file keeps:
 *
 * - One usb:hs session per process, turned into a domain, opened on the first tablet and kept until exit.
 * - A buffer is bound once per endpoint object (a second bind can abort the usb sysmodule).
 * - A device is opened once each time it is plugged in, attach attempts are at least a second apart.
 * - Giving a device back: ResetDevice, then wait until the system has enumerated it again, then let go. Without the
 *   wait a keyboard stayed switched off until it was replugged. Not to a device that was just unplugged, which stays
 *   listed for a moment.
 * - Pages the sysmodule may still write to (a transfer never confirmed finished) are not freed.
 *
 * One thread of our own makes every usb call. The program's threads hand it requests (g_req) and empty the queues.
 */
#include <switch.h>

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include "lx_host.h"

#define PAGE 0x1000
#define PROFILE_SIZE 0x128
#define MAX_LISTED 60 /* usb:obsv's own table size */
#define MAX_IDS 512
#define MAX_URB 4
#define SLOT 0x18
#define QUEUE 512 /* reports: half a second at 1 kHz */
#define SECOND 1000000000ull
#define MS 1000000ull
#define RC_NO_REPORT 0x57d25 /* GetXferReport: nothing finished yet */

typedef struct { u8 present, pad; u16 value; } FilterU16;
typedef struct { u8 present, value; } FilterU8;
typedef struct {
    FilterU16 vid, pid, bcd_min, bcd_max;
    FilterU8 dev_class, dev_sub, dev_proto, if_class, if_sub, if_proto;
} Filter; /* usb:obsv takes exactly this, usb:hs 4 bytes more */
typedef struct { Filter filter; u8 tail[4]; u64 arg; } OpenClientIn;
typedef struct { u8 type, request; u16 value, index, length; } SetupPacket;
typedef struct { SetupPacket setup; u64 buffer, ignored; } CtrlIn;
typedef struct { u32 id, result; u64 buffer, transferred; } XferReport; /* also a completion slot in the report page */
typedef struct { u8 raw[PROFILE_SIZE]; } Profile;
_Static_assert(sizeof(Filter) == 0x1c && sizeof(OpenClientIn) == 0x28, "filters");
_Static_assert(sizeof(CtrlIn) == 0x18 && sizeof(XferReport) == SLOT, "control transfer");

/* An open endpoint with its buffers. */
struct pipe {
    Service ep;
    Handle event;
    u8 *data, *report;
    TransferMemory tmem;
    int tmem_made, pending, ready;
    u32 xfer, size;
};

struct iface {
    Service s;
    Handle ctrl_event;
    u8 *ctrl_page;
    int ctrl_pending;
    u8 number, in_address, out_address;
    u16 in_mps;
    struct pipe in, out;
};

/* Shared with the program's threads, under g_lock. */
static Mutex g_lock;
static CondVar g_cond; /* a report came, a request is done, the device is gone */
static uint32_t g_ids[MAX_IDS];
static int g_id_count;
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
static Thread g_thread;
static int g_thread_state; /* 0 not started, 1 running, -1 failed */
static UEvent g_change;    /* g_ids, g_req or g_quit changed */
static volatile int g_quit;

/* The worker's own. */
static Service g_obsv_root, g_obsv, g_root, g_client;
static Handle g_available = INVALID_HANDLE;
static struct iface g_if[LX_TABLET_IFACES];
static int g_open; /* interfaces acquired */
static Profile g_list[MAX_LISTED];
static u16 g_vid, g_pid;
static u32 g_id;       /* the open device's instance (profile_instance) */
static u32 g_used[32]; /* instances already opened once */
static u32 g_used_count;

static u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static u16 profile_vid(const Profile *p) { return rd16(p->raw + 0x20); }
static u16 profile_pid(const Profile *p) { return rd16(p->raw + 0x22); }
/* A serial number the sysmodule gives a device each time it is enumerated (0x4f9a0), the same for all its interfaces and
   in usb:hs and usb:obsv. Opening a client session for a device enumerates it again, and so does closing it. (The
   interface id at +0 is no use: usb:obsv always writes 0 there, 0x7fb1c.) */
static u32 profile_instance(const Profile *p) { return rd32(p->raw + 0x10); }
static int profile_is_hid(const Profile *p) { return p->raw[0x2a + 5] == 3; }

static void close_handle(Handle *h) {
    if (*h != INVALID_HANDLE) svcCloseHandle(*h);
    *h = INVALID_HANDLE;
}

static void close_service(Service *s) {
    if (serviceIsActive(s)) serviceClose(s);
    memset(s, 0, sizeof *s);
}

/* An object from the last call must live in our domain. */
static int object_ok(const char *what, Result rc, Service *s) {
    if (R_SUCCEEDED(rc) && serviceIsDomainSubservice(s) && s->session == g_root.session) return 1;
    lx_logf("lx-tablet: %s: 0x%x", what, rc);
    memset(s, 0, sizeof *s);
    return 0;
}

static int event_ok(const char *what, Result rc, Handle *h) {
    if (R_SUCCEEDED(rc)) return 1;
    lx_logf("lx-tablet: %s: 0x%x", what, rc);
    *h = INVALID_HANDLE;
    return 0;
}

/* ---- what is plugged in ----------------------------------------------------------------------------------------- */

static int open_observer(void) {
    if (serviceIsActive(&g_obsv)) return 1;
    Result rc = smGetService(&g_obsv_root, "usb:obsv");
    if (R_SUCCEEDED(rc)) rc = serviceConvertToDomain(&g_obsv_root); /* the server has 3 sessions: use one, not two */
    if (R_SUCCEEDED(rc)) rc = serviceDispatch(&g_obsv_root, 0, .out_num_objects = 1, .out_objects = &g_obsv);
    if (R_SUCCEEDED(rc) && serviceIsActive(&g_obsv)) return 1;
    lx_logf("lx-tablet: usb:obsv: 0x%x", rc);
    close_service(&g_obsv);
    close_service(&g_obsv_root);
    return 0;
}

/* Fills g_list with every interface on the bus. Returns how many, -1 on failure. */
static int list(void) {
    const Filter all = { 0 };
    u32 n = 0;
    Result rc = serviceDispatchInOut(&g_obsv, 2, all, n, .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcAutoSelect },
                                     .buffers = { { g_list, sizeof g_list } });
    static Result last_rc;
    static u32 last_n;
    if (rc != last_rc || (R_SUCCEEDED(rc) && n != last_n)) lx_logf("lx-tablet: bus: 0x%x, %u interfaces", rc, n);
    last_rc = rc;
    if (R_FAILED(rc)) return -1;
    last_n = n;
    return n < MAX_LISTED ? (int)n : MAX_LISTED;
}

/* The open device is still there, as the same device. */
static int still_attached(void) {
    int n = list();
    for (int i = 0; i < n; i++)
        if (profile_instance(&g_list[i]) == g_id && profile_vid(&g_list[i]) == g_vid) return 1;
    return n < 0;
}

static int is_used(const Profile *p) {
    for (u32 k = 0; k < 32 && k < g_used_count; k++)
        if (g_used[k] == profile_instance(p)) return 1;
    return 0;
}

static void mark_used(const Profile *p) {
    if (!is_used(p)) g_used[g_used_count++ % 32] = profile_instance(p);
}

/* ---- control transfers ------------------------------------------------------------------------------------------ */

static int ctrl_wait(struct iface *f, u64 ns, XferReport *rep) {
    u64 start = armGetSystemTick();
    for (;;) {
        u64 spent = armTicksToNs(armGetSystemTick() - start);
        Result wait = svcWaitSynchronizationSingle(f->ctrl_event, spent < ns ? ns - spent : 0);
        if (R_SUCCEEDED(wait)) svcResetSignal(f->ctrl_event);
        Result rc = serviceDispatchOut(&f->s, 3, *rep); /* GetXferReport */
        if (R_SUCCEEDED(rc)) {
            f->ctrl_pending = 0;
            return 1;
        }
        if (rc != RC_NO_REPORT || R_FAILED(wait)) return 0;
    }
}

static void ctrl_cancel(struct iface *f) {
    XferReport rep;
    if (R_SUCCEEDED(serviceDispatch(&f->s, 10))) ctrl_wait(f, SECOND, &rep);
}

/* `data` is sent, or received when the request type says so. Returns the bytes transferred, -1 on failure. */
static int control(struct iface *f, SetupPacket setup, void *data) {
    const int receive = setup.type & 0x80;
    const CtrlIn in = { .setup = setup, .buffer = (u64)f->ctrl_page };
    XferReport rep;
    if (f->ctrl_pending || setup.length > PAGE) return -1;
    memset(f->ctrl_page, 0, PAGE);
    if (!receive) memcpy(f->ctrl_page, data, setup.length);
    armDCacheFlush(f->ctrl_page, PAGE);
    svcResetSignal(f->ctrl_event);
    Result rc = serviceDispatchIn(&f->s, 2, in); /* CtrlXferAsync */
    if (R_SUCCEEDED(rc)) {
        f->ctrl_pending = 1;
        if (!ctrl_wait(f, 2 * SECOND, &rep)) {
            ctrl_cancel(f);
            rc = 1;
        } else {
            rc = rep.result;
        }
    }
    if (rc || rep.transferred > setup.length) {
        lx_logf("lx-tablet: interface %u, request %02x %02x %04x: 0x%x", f->number, setup.type, setup.request, setup.value, rc);
        return -1;
    }
    armDCacheFlush(f->ctrl_page, PAGE);
    if (receive) memcpy(data, f->ctrl_page, rep.transferred);
    return (int)rep.transferred;
}

/* ---- endpoints -------------------------------------------------------------------------------------------------- */

static int open_pipe(struct iface *f, struct pipe *p, u8 address) {
    const struct { u8 address, pad[3]; u32 max_urb; } open = { address, { 0 }, MAX_URB };
    if (p->data) return p->ready; /* a failed one is not tried again */
    p->data = memalign(PAGE, PAGE);
    p->report = memalign(PAGE, PAGE);
    if (!p->data || !p->report) return 0;
    memset(p->data, 0, PAGE);
    memset(p->report, 0, PAGE);
    Result rc = serviceDispatchIn(&f->s, 4, open, .out_num_objects = 1, .out_objects = &p->ep);
    if (!object_ok("OpenEndpoint", rc, &p->ep)) return 0;
    rc = tmemCreateFromMemory(&p->tmem, p->report, PAGE, Perm_Rw);
    if (R_SUCCEEDED(rc)) {
        p->tmem_made = 1;
        const struct { u32 data_size, report_size; u64 data; } bind = { PAGE, PAGE, (u64)p->data };
        rc = serviceDispatchIn(&p->ep, 0, bind, .in_num_handles = 1, .in_handles = { p->tmem.handle });
    }
    if (R_FAILED(rc)) {
        lx_logf("lx-tablet: BindBuffer: 0x%x", rc);
        return 0;
    }
    rc = serviceDispatch(&p->ep, 1, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &p->event);
    p->ready = event_ok("completion event", rc, &p->event);
    return p->ready;
}

static Result submit(struct pipe *p, u32 size) {
    const struct { u32 offset, zero; } in = { 0, 0 };
    const u32 sizes[1] = { size };
    armDCacheFlush(p->data, size);
    svcResetSignal(p->event);
    Result rc = serviceDispatchInOut(&p->ep, 2, in, p->xfer, /* BatchBufferAsync */
                                     .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcPointer },
                                     .buffers = { { sizes, sizeof sizes } });
    if (R_SUCCEEDED(rc)) p->pending = 1;
    return rc;
}

/* Takes the finished transfer's slot out of the report page. 0: none yet. */
static int reap(struct pipe *p, XferReport *rep) {
    int found = 0;
    for (int i = 0; i < MAX_URB; i++) {
        volatile u32 *slot = (volatile u32 *)(p->report + i * SLOT);
        if (!slot[0]) continue;
        __atomic_thread_fence(__ATOMIC_ACQUIRE); /* the id is written last */
        u32 raw[SLOT / 4];
        for (int k = 0; k < SLOT / 4; k++) raw[k] = slot[k];
        memcpy(rep, raw, sizeof *rep);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        slot[0] = 0; /* free for the server again */
        found = 1;
    }
    if (found) p->pending = 0;
    return found;
}

static void pipe_cancel(struct pipe *p) {
    XferReport rep;
    if (p->pending && serviceIsActive(&p->ep) && R_SUCCEEDED(serviceDispatchIn(&p->ep, 3, p->xfer)))
        if (!reap(p, &rep) && R_SUCCEEDED(svcWaitSynchronizationSingle(p->event, SECOND))) reap(p, &rep);
}

static void close_pipe(struct pipe *p) {
    pipe_cancel(p);
    close_service(&p->ep);
    if (p->tmem_made) tmemClose(&p->tmem);
    if (p->pending) {
        lx_logf("lx-tablet: a transfer never finished: its pages are kept");
    } else {
        free(p->data);
        free(p->report);
    }
    close_handle(&p->event);
    memset(p, 0, sizeof *p);
    p->event = INVALID_HANDLE;
}

/* An output report: through the interrupt OUT endpoint if there is one, else as a control request, as Linux does. */
static int write_report(struct iface *f, u8 *data, int size) {
    const int skip = data[0] == 0; /* id 0 = the device doesn't number its reports: not sent */
    XferReport rep;
    if (!f->out_address)
        return control(f, (SetupPacket){ 0x21, 0x09, (u16)(0x0200 | data[0]), f->number, (u16)(size - skip) }, data + skip);
    if (!open_pipe(f, &f->out, f->out_address) || f->out.pending) return -1;
    memcpy(f->out.data, data + skip, size - skip);
    Result rc = submit(&f->out, size - skip);
    if (R_FAILED(rc)) {
        lx_logf("lx-tablet: write: 0x%x", rc);
        return -1;
    }
    for (u64 start = armGetSystemTick(); !reap(&f->out, &rep);) {
        svcWaitSynchronizationSingle(f->out.event, 100 * MS);
        svcResetSignal(f->out.event);
        if (armTicksToNs(armGetSystemTick() - start) > SECOND) {
            lx_logf("lx-tablet: write: no answer");
            pipe_cancel(&f->out);
            return -1;
        }
    }
    if (rep.result) lx_logf("lx-tablet: write: result 0x%x", rep.result);
    return rep.result ? -1 : (int)rep.transferred;
}

static int start_reading(int index, int size) {
    struct iface *f = &g_if[index];
    if (g_queue[index].data) return 0; /* already on */
    if (!f->in_address || !f->in_mps || size < 1) return -1;
    size = (size + f->in_mps - 1) / f->in_mps * f->in_mps; /* whole packets: a longer one than asked for is an error */
    if (size > PAGE) return -1;
    u8 *data = malloc((size_t)size * QUEUE);
    if (!data || !open_pipe(f, &f->in, f->in_address)) {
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

/* ---- the program's requests ------------------------------------------------------------------------------------- */

static int serve(int index, int op, u8 *data, int size) {
    struct iface *f = &g_if[index];
    const int skip = size && data[0] == 0;
    int n;
    switch (op) {
    case LX_TABLET_START:
        return start_reading(index, size);
    case LX_TABLET_WRITE:
        return size ? write_report(f, data, size) : -1;
    case LX_TABLET_SET_FEATURE:
        if (!size) return -1;
        return control(f, (SetupPacket){ 0x21, 0x09, (u16)(0x0300 | data[0]), f->number, (u16)(size - skip) }, data + skip);
    case LX_TABLET_GET_FEATURE:
        if (!size) return -1;
        return control(f, (SetupPacket){ 0xa1, 0x01, (u16)(0x0300 | data[0]), f->number, (u16)(size - skip) }, data + skip);
    case LX_TABLET_STRING: /* in: the index; out: UTF-16 without the descriptor's header */
        n = control(f, (SetupPacket){ 0x80, 0x06, (u16)(0x0300 | data[0]), 0x0409, 255 }, data);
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

static int wanted_id(u16 vid, u16 pid) {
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
    return n && !g_quit;
}

/* ---- attach, read, detach --------------------------------------------------------------------------------------- */

static int open_root(void) {
    if (serviceIsActive(&g_root)) return 1;
    Result rc = smGetService(&g_root, "usb:hs");
    if (R_SUCCEEDED(rc)) rc = serviceConvertToDomain(&g_root);
    if (R_SUCCEEDED(rc) && serviceIsDomain(&g_root)) return 1;
    lx_logf("lx-tablet: usb:hs: 0x%x", rc);
    close_service(&g_root);
    return 0;
}

static int acquire(const Profile *p) {
    struct iface *f = &g_if[g_open];
    struct lx_tablet_iface *info = &g_info[g_open];
    const u32 id = rd32(p->raw);
    memset(f, 0, sizeof *f);
    f->ctrl_event = f->in.event = f->out.event = INVALID_HANDLE;
    f->number = p->raw[0x2a + 2];
    for (int i = 0; i < 30; i++) {
        const u8 *e = p->raw + 0x36 + 8 * i; /* present, then the endpoint descriptor */
        if (!e[0] || e[2] != 5 || (e[4] & 3) != 3) continue;
        if ((e[3] & 0x80) && !f->in_address) {
            f->in_address = e[3];
            f->in_mps = rd16(e + 5) & 0x7ff;
        } else if (!(e[3] & 0x80) && !f->out_address) {
            f->out_address = e[3];
        }
    }
    Result rc = serviceDispatchIn(&g_client, 2, id, .out_num_objects = 1, .out_objects = &f->s);
    if (!object_ok("AcquireInterface", rc, &f->s)) return 0;
    g_open++;
    f->ctrl_page = memalign(PAGE, PAGE);
    if (!f->ctrl_page) return 0;
    rc = serviceDispatch(&f->s, 1, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &f->ctrl_event);
    if (!event_ok("control event", rc, &f->ctrl_event)) return 0;

    int n = control(f, (SetupPacket){ 0x81, 0x06, 0x2200, f->number, sizeof info->descriptor }, info->descriptor);
    info->vid = g_vid;
    info->pid = g_pid;
    info->number = f->number;
    info->descriptor_size = n > 0 ? (uint32_t)n : 0;
    lx_logf("lx-tablet: %04x:%04x interface %u: in 0x%02x (%u bytes), out 0x%02x, report descriptor %d bytes", g_vid, g_pid,
            f->number, f->in_address, f->in_mps, f->out_address, n);
    return 1;
}

/* Takes every HID interface of the device g_vid:g_pid, `expected` of them. */
static int attach(int expected) {
    OpenClientIn in = { .filter = { .vid = { 1, 0, g_vid }, .pid = { 1, 0, g_pid }, .if_class = { 1, 3 } } };
    static Profile p;
    if (!open_root()) return 0;
    Result rc = serviceDispatchIn(&g_root, 0, in, .in_num_handles = 1, .in_handles = { CUR_PROCESS_HANDLE },
                                  .out_num_objects = 1, .out_objects = &g_client);
    if (!object_ok("OpenClientSession", rc, &g_client)) return 0;
    rc = serviceDispatch(&g_client, 0, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &g_available);
    if (!event_ok("device event", rc, &g_available)) return 0;
    if (expected > LX_TABLET_IFACES) expected = LX_TABLET_IFACES;
    for (int tries = 0; g_open < expected && tries < 10 && enabled(); tries++) {
        memset(&p, 0, sizeof p);
        rc = serviceDispatch(&g_client, 1, /* QueryAvailableInterface */
                             .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcPointer | SfBufferAttr_FixedSize },
                             .buffers = { { &p, sizeof p } });
        int taken = R_FAILED(rc) || profile_vid(&p) != g_vid || profile_pid(&p) != g_pid || !profile_is_hid(&p);
        for (int i = 0; i < g_open; i++) taken |= g_if[i].number == p.raw[0x2a + 2];
        if (taken) { /* nothing new to take: the system may still be handing it over */
            svcWaitSynchronizationSingle(g_available, 200 * MS);
            svcResetSignal(g_available);
            continue;
        }
        g_id = profile_instance(&p); /* a new one since the session was opened */
        mark_used(&p);
        if (!acquire(&p)) return 0;
    }
    lx_logf("lx-tablet: opened as instance %u", g_id);
    if (g_open < expected) lx_logf("lx-tablet: got %d of %d interfaces", g_open, expected);
    return g_open > 0;
}

/* Reads until the device is gone or no longer wanted, and serves the program's requests meanwhile. */
static const char *read_reports(uint32_t *reports) {
    while (!g_quit) {
        Waiter waits[2 + LX_TABLET_IFACES];
        int reading[LX_TABLET_IFACES], n = 0;
        if (!wanted_id(g_vid, g_pid)) return "no longer wanted";
        waits[0] = waiterForUEvent(&g_change);
        waits[1] = waiterForHandle(g_available);
        for (int i = 0; i < g_open; i++) {
            struct pipe *p = &g_if[i].in;
            if (!g_queue[i].data) continue;
            if (!p->pending && R_FAILED(submit(p, p->size))) return "a read was refused";
            waits[2 + n] = waiterForHandle(p->event);
            reading[n++] = i;
        }
        s32 which = -1;
        Result rc = waitObjects(&which, waits, 2 + n, 2 * SECOND);
        if (R_FAILED(rc) || which == 1) { /* quiet for a while, or the set of devices changed */
            if (R_SUCCEEDED(rc)) svcResetSignal(g_available);
            if (!still_attached()) return "unplugged";
            continue;
        }
        if (which == 0) {
            serve_request();
            continue;
        }
        const int i = reading[which - 2];
        struct pipe *p = &g_if[i].in;
        XferReport rep;
        svcResetSignal(p->event);
        armDCacheFlush(p->data, p->size);
        if (!reap(p, &rep)) continue;
        if (rep.result || rep.id != p->xfer || rep.transferred > p->size) {
            lx_logf("lx-tablet: read result 0x%x", rep.result);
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

/* Watches for ms: a device that was unplugged is still listed at first. */
static int stays_attached(int ms) {
    for (; ms > 0; ms -= 100) {
        if (list() < 0 || !still_attached()) return 0;
        svcSleepThread(100 * MS);
    }
    return 1;
}

static void detach(int give_back) {
    int unfinished = 0;
    mutexLock(&g_lock);
    g_count = 0;
    for (int i = 0; i < LX_TABLET_IFACES; i++) {
        free(g_queue[i].data);
        memset(&g_queue[i], 0, sizeof g_queue[i]);
    }
    condvarWakeAll(&g_cond);
    mutexUnlock(&g_lock);

    for (int i = 0; i < g_open; i++) {
        struct iface *f = &g_if[i];
        if (f->ctrl_pending) ctrl_cancel(f);
        close_pipe(&f->in);
        close_pipe(&f->out);
        unfinished |= f->ctrl_pending;
    }
    if (give_back && g_open && !unfinished && !stays_attached(1000)) {
        lx_logf("lx-tablet: gone, nothing to give back");
    } else if (give_back && g_open && !unfinished) {
        Result rc = serviceDispatch(&g_if[0].s, 5); /* ResetDevice */
        int back = 0, ms = 0;
        for (; R_SUCCEEDED(rc) && !back && ms < 3000; ms += 100) {
            svcSleepThread(100 * MS);
            int n = list();
            for (int i = 0; i < n; i++)
                back |= profile_vid(&g_list[i]) == g_vid && profile_pid(&g_list[i]) == g_pid && !is_used(&g_list[i]);
        }
        if (back) svcSleepThread(300 * MS); /* the rest of its interfaces */
        lx_logf("lx-tablet: given back: reset 0x%x, %s after %d ms", rc, back ? "enumerated again" : "not seen again", ms);
    }
    for (int i = 0; i < g_open; i++) {
        struct iface *f = &g_if[i];
        close_service(&f->s);
        close_handle(&f->ctrl_event);
        if (f->ctrl_pending) lx_logf("lx-tablet: a request never finished: its page is kept");
        else free(f->ctrl_page);
        memset(f, 0, sizeof *f);
    }
    g_open = 0;
    close_handle(&g_available);
    close_service(&g_client);
}

static void worker(void *arg) {
    int failures = 0, misses = 0; /* misses: times in a row that this device was lost again at once */
    (void)arg;
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, lx_process_core_mask());

    while (!g_quit) {
        serve_request(); /* nothing is open: refuses */
        if (!enabled() || failures >= 3) { /* off, or the services aren't there: wait for a change */
            failures = 0;
            waitSingle(waiterForUEvent(&g_change), UINT64_MAX);
            continue;
        }
        int n = open_observer() ? list() : -1, found = -1, expected = 0;
        if (n < 0) {
            failures++;
            waitSingle(waiterForUEvent(&g_change), 5 * SECOND);
            continue;
        }
        failures = 0;
        for (int i = 0; i < n && found < 0; i++) {
            const Profile *p = &g_list[i];
            if (profile_is_hid(p) && wanted_id(profile_vid(p), profile_pid(p)) && !is_used(p)) found = i;
        }
        if (misses >= 3) { /* leave that one alone until it is unplugged */
            int there = 0;
            for (int i = 0; i < n; i++) there |= profile_vid(&g_list[i]) == g_vid && profile_pid(&g_list[i]) == g_pid;
            if (!there) misses = 0;
            found = -1;
        }
        if (found < 0) {
            waitSingle(waiterForUEvent(&g_change), SECOND);
            continue;
        }

        /* All its interfaces have to be there: they show up one after another. */
        g_vid = profile_vid(&g_list[found]);
        g_pid = profile_pid(&g_list[found]);
        g_id = profile_instance(&g_list[found]);
        svcSleepThread(500 * MS);
        n = list();
        for (int i = 0; i < n; i++) {
            if (profile_vid(&g_list[i]) != g_vid || profile_pid(&g_list[i]) != g_pid || !profile_is_hid(&g_list[i])) continue;
            expected++;
            mark_used(&g_list[i]); /* whatever happens now */
        }
        if (!expected) continue;
        lx_logf("lx-tablet: %04x:%04x plugged in, instance %u, %d interface(s)", g_vid, g_pid, g_id, expected);

        uint32_t reports = 0;
        const char *why = "not usable";
        const u64 start = armGetSystemTick();
        const int ok = attach(expected);
        if (ok) {
            mutexLock(&g_lock);
            if (!++g_generation) g_generation = 1;
            for (int i = 0; i < g_open; i++) g_info[i].generation = g_generation;
            g_count = g_open;
            mutexUnlock(&g_lock);
            why = read_reports(&reports);
        }
        lx_logf("lx-tablet: %04x:%04x stopped after %u reports: %s", g_vid, g_pid, (unsigned)reports, why);
        detach(ok);
        misses = armTicksToNs(armGetSystemTick() - start) < 6 * SECOND && !reports ? misses + 1 : 0;
        lx_logf("lx-tablet: let go%s", misses >= 3 ? ", not tried again until it is unplugged" : "");
        waitSingle(waiterForUEvent(&g_change), SECOND);
    }
    serve_request();
    close_service(&g_root);
    close_service(&g_obsv);
    close_service(&g_obsv_root);
}

/* ---- the program's side ----------------------------------------------------------------------------------------- */

void lx_tablet_watch(const uint32_t *ids, int count) {
    mutexLock(&g_thread_lock);
    if (count > MAX_IDS) count = MAX_IDS;
    mutexLock(&g_lock);
    if (count > 0) memcpy(g_ids, ids, (size_t)count * sizeof *ids);
    g_id_count = count > 0 ? count : 0;
    mutexUnlock(&g_lock);
    if (count > 0 && !g_thread_state) {
        s32 prio = 0x2c;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        ueventCreate(&g_change, true);
        g_quit = 0;
        /* Above the program's threads if the system allows it: it only ever runs for a moment. */
        Result rc = threadCreate(&g_thread, worker, NULL, NULL, 0x10000, prio - 1, -2);
        if (R_FAILED(rc)) rc = threadCreate(&g_thread, worker, NULL, NULL, 0x10000, prio, -2);
        if (R_SUCCEEDED(rc)) {
            rc = threadStart(&g_thread);
            if (R_FAILED(rc)) threadClose(&g_thread);
        }
        g_thread_state = R_SUCCEEDED(rc) ? 1 : -1;
        if (R_FAILED(rc)) lx_logf("lx-tablet: no thread: 0x%x", rc);
    } else if (g_thread_state == 1) {
        ueventSignal(&g_change);
    }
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
    if (g_thread_state == 1 && g_count && generation == g_generation) {
        memset(g_req.data, 0, sizeof g_req.data);
        if (op != LX_TABLET_START && data) memcpy(g_req.data, data, (size_t)size);
        g_req.generation = generation;
        g_req.index = index;
        g_req.op = op;
        g_req.size = size;
        g_req.done = 0;
        g_req.waiting = 1;
        ueventSignal(&g_change);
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

/* At exit: hbmenu runs in this same process, so the thread has to be gone and the tablet given back. */
void lx_tablet_shutdown(void) {
    if (g_thread_state == 1) {
        g_quit = 1;
        ueventSignal(&g_change);
        if (R_SUCCEEDED(waitSingleHandle(g_thread.handle, 10 * SECOND))) {
            threadClose(&g_thread);
        } else {
            svcSetThreadActivity(g_thread.handle, ThreadActivity_Paused); /* sm can block for good */
            lx_logf("lx-tablet: thread stuck at exit: paused");
        }
    }
    g_thread_state = 0;
}
