/*
 * USB devices for the program, past the system's own drivers.
 *
 * usb:obsv lists what is plugged in without touching it. A device a driver wants (lx_tablet.c, lx_rawkeys.c) is taken
 * from the system through usb:hs, with its report descriptors, control requests, writes and input reports. The layouts
 * come from usbtool-ns2's documentation and from the console's own usb sysmodule (FEASIBILITY.md 2026-12-03, 2026-12-24,
 * 2026-12-25; probes/usbhs-control, usbhs-rate, usb-list). Rules this file keeps:
 *
 * - One usb:hs session per process, turned into a domain, opened on the first tablet and kept until exit.
 * - A buffer is bound once per endpoint object (a second bind can abort the usb sysmodule).
 * - A device is opened once each time it is plugged in, attach attempts are at least a second apart.
 * - Giving a device back: ResetDevice, then wait until the system has enumerated it again, then let go. Without the
 *   wait a keyboard stayed switched off until it was replugged. Not to a device that was just unplugged, which stays
 *   listed for a moment.
 * - Pages the sysmodule may still write to (a transfer never confirmed finished) are not freed.
 *
 * Each device has a thread of its own (struct usb_dev) that makes all its usb calls. They share the usb:hs and usb:obsv
 * sessions (the kernel queues requests on one session) and take turns opening and giving back (g_bus).
 */
#include "lx_usb.h"

#include <malloc.h>
#include <stdlib.h>

#include "lx_host.h"

#define RC_NO_REPORT 0x57d25 /* GetXferReport: nothing finished yet */

static Mutex g_bus; /* opening, giving back, and these: */
static Service g_obsv_root, g_obsv, g_root;
static u64 g_attached_at; /* tick */
static Mutex g_devs_lock;
static struct usb_dev *g_devs[2];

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
    lx_logf("lx-usb: %s: 0x%x", what, rc);
    memset(s, 0, sizeof *s);
    return 0;
}

static int event_ok(const char *what, Result rc, Handle *h) {
    if (R_SUCCEEDED(rc)) return 1;
    lx_logf("lx-usb: %s: 0x%x", what, rc);
    *h = INVALID_HANDLE;
    return 0;
}

/* An interface of the kind this driver reads. */
static int is_kind(struct usb_dev *d, const Profile *p) {
    return profile_is_hid(p) && (!d->boot_keyboards || (p->raw[0x2a + 6] == 1 && p->raw[0x2a + 7] == 1));
}

/* ---- what is plugged in ----------------------------------------------------------------------------------------- */

/* Under g_bus. */
static int open_observer(void) {
    if (serviceIsActive(&g_obsv)) return 1;
    Result rc = smGetService(&g_obsv_root, "usb:obsv");
    if (R_SUCCEEDED(rc)) rc = serviceConvertToDomain(&g_obsv_root); /* the server has 3 sessions: use one, not two */
    if (R_SUCCEEDED(rc)) rc = serviceDispatch(&g_obsv_root, 0, .out_num_objects = 1, .out_objects = &g_obsv);
    if (R_SUCCEEDED(rc) && serviceIsActive(&g_obsv)) return 1;
    lx_logf("lx-usb: usb:obsv: 0x%x", rc);
    close_service(&g_obsv);
    close_service(&g_obsv_root);
    return 0;
}

/* Fills d->list with every interface on the bus. Returns how many, -1 on failure. */
int usb_list(struct usb_dev *d) {
    const Filter all = { 0 };
    u32 n = 0;
    Result rc = serviceDispatchInOut(&g_obsv, 2, all, n, .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcAutoSelect },
                                     .buffers = { { d->list, sizeof d->list } });
    if (R_FAILED(rc)) {
        if (rc != d->list_rc) lx_logf("%s: device list: 0x%x", d->name, rc);
        d->list_rc = rc;
        return -1;
    }
    d->list_rc = 0;
    return n < MAX_LISTED ? (int)n : MAX_LISTED;
}

/* The open device is still there, as the same device. */
int usb_still_attached(struct usb_dev *d) {
    int n = usb_list(d);
    for (int i = 0; i < n; i++)
        if (profile_instance(&d->list[i]) == d->id && profile_vid(&d->list[i]) == d->vid) return 1;
    return n < 0;
}

static int is_used(struct usb_dev *d, const Profile *p) {
    for (u32 k = 0; k < 32 && k < d->used_count; k++)
        if (d->used[k] == profile_instance(p)) return 1;
    return 0;
}

static void mark_used(struct usb_dev *d, const Profile *p) {
    if (!is_used(d, p)) d->used[d->used_count++ % 32] = profile_instance(p);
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
int usb_control(struct iface *f, SetupPacket setup, void *data) {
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
        lx_logf("lx-usb: interface %u, request %02x %02x %04x: 0x%x", f->number, setup.type, setup.request, setup.value, rc);
        return -1;
    }
    armDCacheFlush(f->ctrl_page, PAGE);
    if (receive) memcpy(data, f->ctrl_page, rep.transferred);
    return (int)rep.transferred;
}

/* ---- endpoints -------------------------------------------------------------------------------------------------- */

int usb_open_pipe(struct iface *f, struct pipe *p, u8 address) {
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
        lx_logf("lx-usb: BindBuffer: 0x%x", rc);
        return 0;
    }
    rc = serviceDispatch(&p->ep, 1, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &p->event);
    p->ready = event_ok("completion event", rc, &p->event);
    return p->ready;
}

Result usb_submit(struct pipe *p, u32 size) {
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
int usb_reap(struct pipe *p, XferReport *rep) {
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
    if (!p->pending || !serviceIsActive(&p->ep) || usb_reap(p, &rep)) return; /* or it had finished already */
    serviceDispatchIn(&p->ep, 3, p->xfer); /* refused when the device is gone: then the read ends by itself */
    svcWaitSynchronizationSingle(p->event, SECOND);
    usb_reap(p, &rep);
}

static void close_pipe(struct pipe *p) {
    pipe_cancel(p);
    close_service(&p->ep);
    if (p->tmem_made) tmemClose(&p->tmem);
    if (p->pending) {
        lx_logf("lx-usb: a transfer never finished: its pages are kept");
    } else {
        free(p->data);
        free(p->report);
    }
    close_handle(&p->event);
    memset(p, 0, sizeof *p);
    p->event = INVALID_HANDLE;
}

/* An output report: through the interrupt OUT endpoint if there is one, else as a control request, as Linux does. */
int usb_write_report(struct iface *f, u8 *data, int size) {
    const int skip = data[0] == 0; /* id 0 = the device doesn't number its reports: not sent */
    XferReport rep;
    if (!f->out_address)
        return usb_control(f, (SetupPacket){ 0x21, 0x09, (u16)(0x0200 | data[0]), f->number, (u16)(size - skip) }, data + skip);
    if (!usb_open_pipe(f, &f->out, f->out_address) || f->out.pending) return -1;
    memcpy(f->out.data, data + skip, size - skip);
    Result rc = usb_submit(&f->out, size - skip);
    if (R_FAILED(rc)) {
        lx_logf("lx-usb: write: 0x%x", rc);
        return -1;
    }
    for (u64 start = armGetSystemTick(); !usb_reap(&f->out, &rep);) {
        svcWaitSynchronizationSingle(f->out.event, 100 * MS);
        svcResetSignal(f->out.event);
        if (armTicksToNs(armGetSystemTick() - start) > SECOND) {
            lx_logf("lx-usb: write: no answer");
            pipe_cancel(&f->out);
            return -1;
        }
    }
    if (rep.result) lx_logf("lx-usb: write: result 0x%x", rep.result);
    return rep.result ? -1 : (int)rep.transferred;
}

/* ---- attach and detach ------------------------------------------------------------------------------------------ */

static int open_root(void) {
    if (serviceIsActive(&g_root)) return 1;
    Result rc = smGetService(&g_root, "usb:hs");
    if (R_SUCCEEDED(rc)) rc = serviceConvertToDomain(&g_root);
    if (R_SUCCEEDED(rc) && serviceIsDomain(&g_root)) return 1;
    lx_logf("lx-usb: usb:hs: 0x%x", rc);
    close_service(&g_root);
    return 0;
}

static int acquire(struct usb_dev *d, const Profile *p) {
    struct iface *f = &d->iface[d->open];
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
    Result rc = serviceDispatchIn(&d->client, 2, id, .out_num_objects = 1, .out_objects = &f->s);
    if (!object_ok("AcquireInterface", rc, &f->s)) return 0;
    d->open++;
    f->ctrl_page = memalign(PAGE, PAGE);
    if (!f->ctrl_page) return 0;
    rc = serviceDispatch(&f->s, 1, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &f->ctrl_event);
    if (!event_ok("control event", rc, &f->ctrl_event)) return 0;

    int n = usb_control(f, (SetupPacket){ 0x81, 0x06, 0x2200, f->number, sizeof f->descriptor }, f->descriptor);
    f->descriptor_size = n > 0 ? (u32)n : 0;
    lx_logf("%s: %04x:%04x interface %u: in 0x%02x (%u bytes), out 0x%02x, report descriptor %d bytes", d->name, d->vid, d->pid,
            f->number, f->in_address, f->in_mps, f->out_address, n);
    return 1;
}

/* Takes the wanted HID interfaces of the device vid:pid, `expected` of them. */
static int attach(struct usb_dev *d, int expected) {
    OpenClientIn in = { .filter = { .vid = { 1, 0, d->vid }, .pid = { 1, 0, d->pid }, .if_class = { 1, 3 } } };
    Profile p;
    if (d->boot_keyboards) in.filter.if_sub = in.filter.if_proto = (FilterU8){ 1, 1 };
    if (!open_root()) return 0;
    Result rc = serviceDispatchIn(&g_root, 0, in, .in_num_handles = 1, .in_handles = { CUR_PROCESS_HANDLE },
                                  .out_num_objects = 1, .out_objects = &d->client);
    if (!object_ok("OpenClientSession", rc, &d->client)) return 0;
    rc = serviceDispatch(&d->client, 0, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &d->available);
    if (!event_ok("device event", rc, &d->available)) return 0;
    if (expected > USB_IFACES) expected = USB_IFACES;
    for (int tries = 0; d->open < expected && tries < 10 && d->enabled() && !d->quit; tries++) {
        memset(&p, 0, sizeof p);
        rc = serviceDispatch(&d->client, 1, /* QueryAvailableInterface */
                             .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcPointer | SfBufferAttr_FixedSize },
                             .buffers = { { &p, sizeof p } });
        int taken = R_FAILED(rc) || profile_vid(&p) != d->vid || profile_pid(&p) != d->pid || !is_kind(d, &p);
        for (int i = 0; i < d->open; i++) taken |= d->iface[i].number == p.raw[0x2a + 2];
        if (taken) { /* nothing new to take: the system may still be handing it over */
            svcWaitSynchronizationSingle(d->available, 200 * MS);
            svcResetSignal(d->available);
            continue;
        }
        d->id = profile_instance(&p); /* a new one since the session was opened */
        mark_used(d, &p);
        if (!acquire(d, &p)) return 0;
    }
    lx_logf("%s: opened as instance %u", d->name, d->id);
    if (d->open < expected) lx_logf("%s: got %d of %d interfaces", d->name, d->open, expected);
    return d->open > 0;
}

/* Watches for ms: a device that was unplugged is still listed at first. */
static int stays_attached(struct usb_dev *d, int ms) {
    for (; ms > 0; ms -= 100) {
        if (usb_list(d) < 0 || !usb_still_attached(d)) return 0;
        svcSleepThread(100 * MS);
    }
    return 1;
}

/* The open device is listed again under a new instance, `ms` at most from now. */
static int came_back(struct usb_dev *d, int ms) {
    for (;; ms -= 100) {
        int n = usb_list(d);
        for (int i = 0; i < n; i++)
            if (profile_vid(&d->list[i]) == d->vid && profile_pid(&d->list[i]) == d->pid && !is_used(d, &d->list[i])) return 1;
        if (ms <= 0) return 0;
        svcSleepThread(100 * MS);
    }
}

static void detach(struct usb_dev *d, int give_back) {
    int unfinished = 0;
    for (int i = 0; i < d->open; i++) {
        struct iface *f = &d->iface[i];
        if (f->ctrl_pending) ctrl_cancel(f);
        close_pipe(&f->in);
        close_pipe(&f->out);
        unfinished |= f->ctrl_pending;
    }
    if (give_back && d->open && !unfinished && !stays_attached(d, 1000)) {
        /* Unplugged, or the system enumerated it again by itself: let go only once it is all there, as after a reset. */
        const int back = came_back(d, 1000);
        if (back) svcSleepThread(300 * MS);
        lx_logf("%s: gone, %s", d->name, back ? "but listed again already" : "nothing to give back");
    } else if (give_back && d->open && !unfinished) {
        Result rc = serviceDispatch(&d->iface[0].s, 5); /* ResetDevice */
        int back = 0, ms = 0;
        for (; R_SUCCEEDED(rc) && !back && ms < 3000; ms += 100) {
            svcSleepThread(100 * MS);
            int n = usb_list(d);
            for (int i = 0; i < n; i++)
                back |= profile_vid(&d->list[i]) == d->vid && profile_pid(&d->list[i]) == d->pid && !is_used(d, &d->list[i]);
        }
        if (back) svcSleepThread(300 * MS); /* the rest of its interfaces */
        lx_logf("%s: given back: reset 0x%x, %s after %d ms", d->name, rc, back ? "enumerated again" : "not seen again", ms);
    }
    for (int i = 0; i < d->open; i++) {
        struct iface *f = &d->iface[i];
        close_service(&f->s);
        close_handle(&f->ctrl_event);
        if (f->ctrl_pending) lx_logf("%s: a request never finished: its page is kept", d->name);
        else free(f->ctrl_page);
        memset(f, 0, sizeof *f);
    }
    d->open = 0;
    close_handle(&d->available);
    close_service(&d->client);
}

static void worker(void *arg) {
    int failures = 0, misses = 0; /* misses: times in a row that this device was lost again at once */
    struct usb_dev *d = arg;
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, lx_process_core_mask());

    while (!d->quit) {
        if (d->idle) d->idle();
        if (!d->enabled() || failures >= 3) { /* off, or the services aren't there: wait for a change */
            failures = misses = 0;
            waitSingle(waiterForUEvent(&d->change), UINT64_MAX);
            continue;
        }
        int found = -1, expected = 0;
        mutexLock(&g_bus);
        int n = open_observer() ? 0 : -1;
        mutexUnlock(&g_bus);
        if (!n) n = usb_list(d);
        if (n < 0) {
            failures++;
            waitSingle(waiterForUEvent(&d->change), 5 * SECOND);
            continue;
        }
        failures = 0;
        for (int i = 0; i < n && found < 0; i++) {
            const Profile *p = &d->list[i];
            if (is_kind(d, p) && !is_used(d, p) && d->wanted(profile_vid(p), profile_pid(p))) found = i;
        }
        if (misses >= 3) { /* leave that one alone until it is unplugged */
            int there = 0;
            for (int i = 0; i < n; i++) there |= profile_vid(&d->list[i]) == d->vid && profile_pid(&d->list[i]) == d->pid;
            if (!there) misses = 0;
            found = -1;
        }
        if (found < 0) {
            waitSingle(waiterForUEvent(&d->change), SECOND);
            continue;
        }

        /* All its interfaces have to be there: they show up one after another. */
        d->vid = profile_vid(&d->list[found]);
        d->pid = profile_pid(&d->list[found]);
        d->id = profile_instance(&d->list[found]);
        svcSleepThread(500 * MS);
        n = usb_list(d);
        for (int i = 0; i < n; i++) {
            if (profile_vid(&d->list[i]) != d->vid || profile_pid(&d->list[i]) != d->pid || !is_kind(d, &d->list[i])) continue;
            expected++;
            d->id = profile_instance(&d->list[i]);
            mark_used(d, &d->list[i]); /* whatever happens now */
        }
        if (!expected) continue;
        const char *no = d->refuse ? d->refuse(d, n) : NULL;
        if (no) {
            lx_logf("%s: %04x:%04x left alone: %s", d->name, d->vid, d->pid, no);
            continue;
        }
        lx_logf("%s: %04x:%04x plugged in, instance %u, %d interface(s)", d->name, d->vid, d->pid, d->id, expected);
        if (d->lost && d->lost_vid == d->vid && d->lost_pid == d->pid)
            lx_logf("%s: it was away for %lu ms or less", d->name, (unsigned long)(armTicksToNs(armGetSystemTick() - d->lost) / MS));
        d->lost = 0;

        u32 reports = 0;
        const char *why = "not usable";
        const u64 start = armGetSystemTick();
        mutexLock(&g_bus);
        const u64 since = armTicksToNs(armGetSystemTick() - g_attached_at);
        if (g_attached_at && since < SECOND) svcSleepThread(SECOND - since);
        const int ok = attach(d, expected);
        g_attached_at = armGetSystemTick();
        mutexUnlock(&g_bus);
        if (ok) why = d->run(d, &reports);
        lx_logf("%s: %04x:%04x stopped after %u reports: %s (at %lu ms)", d->name, d->vid, d->pid, reports, why,
                (unsigned long)(lx_monotonic_ns() / MS));
        if (ok && !d->quit && d->enabled() && d->wanted(d->vid, d->pid)) {
            d->lost = armGetSystemTick();
            d->lost_vid = d->vid;
            d->lost_pid = d->pid;
        }
        d->closing();
        mutexLock(&g_bus);
        detach(d, ok);
        mutexUnlock(&g_bus);
        misses = armTicksToNs(armGetSystemTick() - start) < 6 * SECOND && !reports && d->enabled() && d->wanted(d->vid, d->pid) ? misses + 1 : 0;
        lx_logf("%s: let go%s", d->name, misses >= 3 ? ", not tried again until it is unplugged" : "");
        waitSingle(waiterForUEvent(&d->change), SECOND);
    }
    if (d->idle) d->idle();
}

int usb_dev_start(struct usb_dev *d) {
    if (d->thread_state) {
        usb_dev_changed(d);
        return d->thread_state == 1;
    }
    s32 prio = 0x2c;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    ueventCreate(&d->change, true);
    d->available = INVALID_HANDLE;
    d->quit = 0;
    /* Above the program's threads if the system allows it: it only ever runs for a moment. */
    Result rc = threadCreate(&d->thread, worker, d, NULL, 0x10000, prio - 1, -2);
    if (R_FAILED(rc)) rc = threadCreate(&d->thread, worker, d, NULL, 0x10000, prio, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&d->thread);
        if (R_FAILED(rc)) threadClose(&d->thread);
    }
    if (R_FAILED(rc)) lx_logf("%s: no thread: 0x%x", d->name, rc);
    mutexLock(&g_devs_lock); /* not g_bus: that can take seconds */
    for (int i = 0; R_SUCCEEDED(rc) && i < 2; i++) {
        if (g_devs[i] && g_devs[i] != d) continue;
        g_devs[i] = d;
        break;
    }
    mutexUnlock(&g_devs_lock);
    d->thread_state = R_SUCCEEDED(rc) ? 1 : -1;
    return d->thread_state == 1;
}

void usb_dev_changed(struct usb_dev *d) {
    if (d->thread_state == 1) ueventSignal(&d->change);
}

/* At exit: hbmenu runs in this same process, so the threads have to be gone and the devices given back. The keyboard goes
   first and alone: giving the tablet back seems to make the system enumerate the keyboard again (rawkeys-game-2). */
void lx_usb_shutdown(void) {
    int stuck = 0;
    if (g_devs[0] && g_devs[1] && g_devs[1]->boot_keyboards) {
        struct usb_dev *first = g_devs[1];
        g_devs[1] = g_devs[0];
        g_devs[0] = first;
    }
    for (int i = 0; i < 2; i++) {
        struct usb_dev *d = g_devs[i];
        if (!d) continue;
        d->quit = 1;
        ueventSignal(&d->change);
        if (R_SUCCEEDED(waitSingleHandle(d->thread.handle, 10 * SECOND))) {
            threadClose(&d->thread);
        } else {
            svcSetThreadActivity(d->thread.handle, ThreadActivity_Paused); /* sm can block for good */
            lx_logf("%s: thread stuck at exit: paused", d->name);
            stuck = 1;
        }
        d->thread_state = 0;
        g_devs[i] = NULL;
    }
    if (stuck) return; /* it may be in the middle of a request on these */
    close_service(&g_root);
    close_service(&g_obsv);
    close_service(&g_obsv_root);
}
