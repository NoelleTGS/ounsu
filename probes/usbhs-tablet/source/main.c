// usbhs-tablet: can a kaiHEN homebrew read a USB drawing tablet through the Switch 2 usb:hs service?
//
// Uses the Switch 2 usb:hs layout as usbtool-ns2 documents it (github.com/ignotusbucius/usbtool-ns2,
// usbfs2rw/source/usbhs2.c; it has no licence, so no code is taken from it, only command ids, layouts and its rules).
// FEASIBILITY.md 2026-12-03 has the details and the results.
//
// Step 1 (run usbhs-query-1: the tablet is offered):
//   1. sm usb:hs session, converted to a domain,
//   2. root cmd 0 OpenClientSession: raw 0x28 = {0x20-byte filter, u64 0}, copy CUR_PROCESS_HANDLE, out 1 domain
//      object; the filter asks for VID:PID 056a:0301 (Wacom CTL-671) only,
//   3. client cmd 0 GetStateChangeEvent, waited up to 2 s,
//   4. client cmd 1 QueryAvailableInterface (Out|HipcPointer|FixedSize 0x128 profile), repeatable on A.
// Step 2 (after a profile came back):
//   5. client cmd 2 AcquireInterface (u32 profile id, out object),
//   6. interface cmd 4 OpenEndpoint {u8 addr, 3 x 0, u32 maxUrb} for the interrupt IN endpoint, out object,
//   7. a heap data page and a SEPARATE heap report page; the report page as Perm_Rw transfer memory; endpoint cmd 0
//      BindBuffer {u32 data size, u32 0x1000, u64 data addr} + the tmem handle, EXACTLY ONCE (a second bind can abort
//      the usb sysmodule),
//   8. endpoint cmd 1 completion event,
//   9. reads: endpoint cmd 2 BatchBufferAsync {u32 offset 0, u32 0} + In|HipcPointer u32 sizes[1] = {mps}, one at a
//      time; a completion is a 0x18-byte slot in the report page (word 0 id, +4 result, +0x10 bytes), word 0 zeroed
//      after reading. Every report that differs from the previous one is logged, for READ_SECONDS or until B.
//  10. teardown in usbtool-ns2's order: cancel (endpoint cmd 3) an outstanding read and wait for its report, close the
//      endpoint object, THEN tmemClose and free the pages (kept if a read was never confirmed finished), close the
//      interface object, the completion event, the state event, the client object, the root session.
// Each IPC step waits for A (B or + stops and tears down), so a crash points at one call. Output goes to nxlink and to
// sdmc:/usbhs-tablet.log (synced after every line). The prompts only show in the log (libounce has no console).
#include <malloc.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <switch.h>

#define TABLET_VID 0x056a
#define TABLET_PID 0x0301
#define PROFILE_SIZE 0x128
#define MAX_QUERIES 8
#define STATE_WAIT_NS 2000000000ULL
#define PAGE 0x1000
#define MAX_URB 4
#define REPORT_SLOT 0x18
#define READ_SECONDS 30
#define MAX_LOGGED_REPORTS 400
#define CANCEL_WAIT_NS 2000000000ULL

// The 0x20-byte filter (usbtool-ns2's layout): a criterion counts only when its `present` byte is 1.
typedef struct { u8 present; u8 pad; u16 value; } FilterU16;
typedef struct { u8 present; u8 value; } FilterU8;
typedef struct {
    FilterU16 idVendor, idProduct, bcdDevice_Min, bcdDevice_Max;      // 0x00..0x0f
    FilterU8 bDeviceClass, bDeviceSubClass, bDeviceProtocol;          // 0x10..0x15
    FilterU8 bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol; // 0x16..0x1b
    u8 tail[4];                                                       // 0x1c..0x1f, 0
} UsbFilter;
typedef struct { UsbFilter filter; u64 arg; } OpenClientIn;
typedef struct { u8 addr; u8 pad[3]; u32 max_urb; } OpenEpIn;
typedef struct { u32 data_size; u32 report_size; u64 data_addr; } BindIn;
typedef struct { u32 offset; u32 unk; } BatchIn;
_Static_assert(sizeof(UsbFilter) == 0x20, "filter size");
_Static_assert(offsetof(UsbFilter, bInterfaceClass) == 0x16, "filter layout");
_Static_assert(sizeof(OpenClientIn) == 0x28 && offsetof(OpenClientIn, arg) == 0x20, "OpenClientSession raw");
_Static_assert(sizeof(OpenEpIn) == 8 && sizeof(BindIn) == 0x10 && sizeof(BatchIn) == 8, "endpoint raw layouts");

static FILE *logf;
static PadState pad;

static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (logf) {
        va_start(ap, fmt);
        vfprintf(logf, fmt, ap);
        va_end(ap);
        fflush(logf);
        fsync(fileno(logf)); // the console may die on the next call: commit the line to the card
    }
    fflush(stdout);
}

static void hexdump(const char *prefix, const u8 *p, u32 n)
{
    char line[3 * 32 + 1];
    for (u32 off = 0; off < n; off += 32) {
        u32 len = n - off < 32 ? n - off : 32;
        char *w = line;
        for (u32 i = 0; i < len; i++)
            w += sprintf(w, "%02x ", p[off + i]);
        out("%s+%03x: %s\n", prefix, off, line);
    }
}

// Waits for A (true) or B / + (false).
static bool confirm(const char *what)
{
    out("next: %s  -- A = do it, B = stop\n", what);
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 d = padGetButtonsDown(&pad);
        if (d & HidNpadButton_A)
            return true;
        if (d & (HidNpadButton_B | HidNpadButton_Plus))
            return false;
        svcSleepThread(10 * 1000 * 1000ULL);
    }
    return false;
}

static u16 rd16(const u8 *p) { u16 v; memcpy(&v, p, 2); return v; }
static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static u64 rd64(const u8 *p) { u64 v; memcpy(&v, p, 8); return v; }

// Profile fields (usbtool-ns2's decoding): +0 id, +0x10 port, +0x18 device descriptor, +0x2a interface descriptor,
// +0x33 speed, +0x34 u16, +0x36 30 x {u8 present, 7-byte endpoint descriptor}.
static void decode_profile(const u8 *p)
{
    out("  profile id=%u q04=0x%016llx port=%u w14=0x%08x speed=%u h34=0x%04x\n", rd32(p),
        (unsigned long long)rd64(p + 0x04), rd32(p + 0x10), rd32(p + 0x14), p[0x33], rd16(p + 0x34));
    const u8 *d = p + 0x18;
    out("  device len=%u type=%u bcdUSB=%04x class=%02x/%02x/%02x mps0=%u vid:pid=%04x:%04x bcd=%04x nconf=%u\n",
        d[0], d[1], rd16(d + 2), d[4], d[5], d[6], d[7], rd16(d + 8), rd16(d + 10), rd16(d + 12), d[17]);
    const u8 *c = p + 0x2a;
    out("  interface len=%u type=%u num=%u alt=%u neps=%u class=%02x/%02x/%02x istr=%u\n", c[0], c[1], c[2], c[3],
        c[4], c[5], c[6], c[7], c[8]);
    for (int i = 0; i < 30; i++) {
        const u8 *e = p + 0x36 + 8 * i;
        if (e[0])
            out("  ep[%d] present=%u len=%u type=%u addr=%02x attr=%02x (%s) mps=%u interval=%u\n", i, e[0], e[1],
                e[2], e[3], e[4], (e[4] & 3) == 3 ? "interrupt" : (e[4] & 3) == 2 ? "bulk" : "other", rd16(e + 5),
                e[7]);
    }
}

// The first interrupt IN endpoint of the profile: address and max packet size; false if there is none.
static bool pick_interrupt_in(const u8 *p, u8 *addr, u16 *mps)
{
    for (int i = 0; i < 30; i++) {
        const u8 *e = p + 0x36 + 8 * i;
        if (e[0] && e[2] == 5 && (e[3] & 0x80) && (e[4] & 3) == 3) {
            *addr = e[3];
            *mps = rd16(e + 5);
            return true;
        }
    }
    return false;
}

// A domain object returned by the last call must be a subservice of our root session.
static bool object_ok(const char *what, Result rc, Service *obj, const Service *root)
{
    out("%s rc=0x%x subservice=%d object=%u\n", what, rc, serviceIsDomainSubservice(obj), obj->object_id);
    if (R_SUCCEEDED(rc) && serviceIsDomainSubservice(obj) && obj->session == root->session)
        return true;
    *obj = (Service){0};
    return false;
}

static Service root, client, iface, ep;
static Handle state = INVALID_HANDLE, done_event = INVALID_HANDLE;
static u8 *dpage, *rpage;
static TransferMemory tm;
static bool tm_made, bind_sent, outstanding;
static u32 xfer_id;
static u8 profile[PROFILE_SIZE];

// Reads every completion slot with a nonzero word 0 and zeroes word 0 so the server can reuse it. Returns the number
// of slots; the last one's id, result and byte count go to *id, *res, *n.
static int reap(u32 *id, u32 *res, u64 *n)
{
    volatile u32 *ring = (volatile u32 *)rpage;
    int found = 0;
    for (int i = 0; i < MAX_URB; i++) {
        if (ring[i * (REPORT_SLOT / 4)] == 0)
            continue;
        __atomic_thread_fence(__ATOMIC_ACQUIRE); // word 0 is written last by the server
        u8 raw[REPORT_SLOT];
        for (int k = 0; k < REPORT_SLOT; k++)
            raw[k] = ((volatile u8 *)rpage)[i * REPORT_SLOT + k];
        *id = rd32(raw);
        *res = rd32(raw + 4);
        *n = rd64(raw + 0x10);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        ring[i * (REPORT_SLOT / 4)] = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        found++;
    }
    return found;
}

static Result submit_read(u32 size)
{
    memset(dpage, 0xa5, size); // bytes the device didn't write stay a5
    armDCacheFlush(dpage, size);
    const BatchIn in = {.offset = 0, .unk = 0};
    const u32 sizes[1] = {size};
    u32 id = 0;
    Result rc = serviceDispatchInOut(&ep, 2, in, id, .buffer_attrs = {SfBufferAttr_In | SfBufferAttr_HipcPointer},
                                     .buffers = {{sizes, sizeof(sizes)}});
    if (R_SUCCEEDED(rc)) {
        outstanding = true;
        xfer_id = id;
    }
    return rc;
}

// Reads for READ_SECONDS or until B, logging every report that differs from the previous one.
static void read_loop(u16 mps)
{
    u8 last[64];
    u32 last_len = 0, reports = 0, logged = 0, changed = 0;
    u32 size = mps && mps <= 64 ? mps : 64;
    u64 start = armGetSystemTick(), last_status = start;
    out("reading %u-byte reports for %d s: move the pen over the tablet, touch it, press its buttons (B = stop)\n",
        size, READ_SECONDS);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & (HidNpadButton_B | HidNpadButton_Plus))
            break;
        u64 now = armGetSystemTick();
        if (armTicksToNs(now - start) >= READ_SECONDS * 1000000000ULL)
            break;
        if (armTicksToNs(now - last_status) >= 5000000000ULL) {
            out("  %u reports so far (%u different), read outstanding=%d\n", reports, changed, outstanding);
            last_status = now;
        }
        if (!outstanding) {
            svcResetSignal(done_event);
            Result rc = submit_read(size);
            if (R_FAILED(rc)) {
                out("BatchBufferAsync rc=0x%x: stop\n", rc);
                break;
            }
            if (reports == 0)
                out("first BatchBufferAsync rc=0x0 xfer_id=%u\n", xfer_id);
        }
        Result rc = svcWaitSynchronizationSingle(done_event, 20 * 1000000ULL);
        if (R_FAILED(rc))
            continue; // nothing yet (a HID device only answers when it has something to report)
        svcResetSignal(done_event);
        armDCacheFlush(dpage, size);
        u32 id = 0, res = 0;
        u64 n = 0;
        int k = reap(&id, &res, &n);
        if (k == 0)
            continue; // signalled without a slot: keep waiting for this read
        outstanding = false;
        reports++;
        if (k != 1 || res != 0 || id != xfer_id || n > size) {
            out("completion: slots=%d id=%u (xfer %u) result=0x%x bytes=%llu: stop\n", k, id, xfer_id, res,
                (unsigned long long)n);
            break;
        }
        if (n != last_len || memcmp(dpage, last, n) != 0) {
            changed++;
            memcpy(last, dpage, n);
            last_len = (u32)n;
            if (logged < MAX_LOGGED_REPORTS) {
                char line[3 * 64 + 1], *w = line;
                for (u32 i = 0; i < n; i++)
                    w += sprintf(w, "%02x ", dpage[i]);
                *w = 0;
                out("  report %u (%llu bytes): %s\n", reports, (unsigned long long)n, line);
                if (++logged == MAX_LOGGED_REPORTS)
                    out("  (log limit reached; still counting)\n");
            }
        }
    }
    out("read loop done: %u reports, %u different\n", reports, changed);
}

static void teardown(void)
{
    out("teardown\n");
    if (outstanding && serviceIsActive(&ep)) {
        Result rc = serviceDispatchIn(&ep, 3, xfer_id);
        out("cancel xfer %u rc=0x%x\n", xfer_id, rc);
        if (R_SUCCEEDED(rc)) {
            rc = svcWaitSynchronizationSingle(done_event, CANCEL_WAIT_NS);
            u32 id = 0, res = 0;
            u64 n = 0;
            int k = R_SUCCEEDED(rc) ? reap(&id, &res, &n) : 0;
            out("cancel wait rc=0x%x slots=%d id=%u result=0x%x\n", rc, k, id, res);
            if (k > 0)
                outstanding = false;
        }
    }
    if (serviceIsActive(&ep))
        serviceClose(&ep);
    if (tm_made) {
        out("tmemClose rc=0x%x\n", tmemClose(&tm));
        tm_made = false;
    }
    if (outstanding) {
        out("buffers kept: a read was never confirmed finished\n");
    } else {
        free(rpage);
        free(dpage);
    }
    dpage = rpage = NULL;
    if (serviceIsActive(&iface))
        serviceClose(&iface);
    if (done_event != INVALID_HANDLE)
        svcCloseHandle(done_event);
    if (state != INVALID_HANDLE)
        svcCloseHandle(state);
    if (serviceIsActive(&client))
        serviceClose(&client);
    if (serviceIsActive(&root))
        serviceClose(&root);
    out("teardown done\n");
}

static void run(void)
{
    Result rc;

    if (!confirm("sm GetService usb:hs"))
        return;
    rc = smGetService(&root, "usb:hs");
    out("smGetService usb:hs rc=0x%x handle=0x%x pointer_buffer=0x%x\n", rc, root.session, root.pointer_buffer_size);
    if (R_FAILED(rc))
        return;

    if (!confirm("ConvertCurrentObjectToDomain"))
        return;
    rc = serviceConvertToDomain(&root);
    out("ConvertToDomain rc=0x%x domain=%d object=%u\n", rc, serviceIsDomain(&root), root.object_id);
    if (R_FAILED(rc) || !serviceIsDomain(&root))
        return;

    const OpenClientIn in = {
        .filter = {
            .idVendor = {.present = 1, .value = TABLET_VID},
            .idProduct = {.present = 1, .value = TABLET_PID},
        },
        .arg = 0,
    };
    hexdump("  root cmd0 raw ", (const u8 *)&in, sizeof(in));
    if (!confirm("root cmd 0 OpenClientSession (VID:PID filter)"))
        return;
    rc = serviceDispatchIn(&root, 0, in, .in_num_handles = 1, .in_handles = {CUR_PROCESS_HANDLE},
                           .out_num_objects = 1, .out_objects = &client);
    if (!object_ok("OpenClientSession", rc, &client, &root))
        return;

    if (!confirm("client cmd 0 GetStateChangeEvent"))
        return;
    rc = serviceDispatch(&client, 0, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &state);
    out("GetStateChangeEvent rc=0x%x handle=0x%x\n", rc, state);
    if (R_FAILED(rc)) {
        state = INVALID_HANDLE;
        return;
    }
    rc = svcWaitSynchronizationSingle(state, STATE_WAIT_NS);
    out("state event wait (2 s): rc=0x%x (%s)\n", rc, R_SUCCEEDED(rc) ? "signalled" : "not signalled");
    if (R_SUCCEEDED(rc))
        svcResetSignal(state);

    bool have_profile = false;
    for (int q = 1; q <= MAX_QUERIES && !have_profile; q++) {
        if (!confirm(q == 1 ? "client cmd 1 QueryAvailableInterface" : "query again (replug the tablet first)"))
            return;
        memset(profile, 0xa5, sizeof(profile)); // bytes the server didn't write stay a5
        rc = serviceDispatch(&client, 1,
                             .buffer_attrs = {SfBufferAttr_Out | SfBufferAttr_HipcPointer | SfBufferAttr_FixedSize},
                             .buffers = {{profile, sizeof(profile)}});
        out("QueryAvailableInterface %d rc=0x%x\n", q, rc);
        if (R_SUCCEEDED(rc)) {
            hexdump("  ", profile, sizeof(profile));
            decode_profile(profile);
            have_profile = true;
        }
    }
    if (!have_profile)
        return;

    // ---- step 2 ----
    const u32 profile_id = rd32(profile);
    u8 ep_addr = 0;
    u16 mps = 0;
    if (rd16(profile + 0x18 + 8) != TABLET_VID || rd16(profile + 0x18 + 10) != TABLET_PID ||
        !pick_interrupt_in(profile, &ep_addr, &mps)) {
        out("the profile is not the tablet with an interrupt IN endpoint: no acquire\n");
        return;
    }
    out("will use interface %u, endpoint 0x%02x, mps %u\n", profile_id, ep_addr, mps);

    if (!confirm("client cmd 2 AcquireInterface (takes the tablet from hid if it works)"))
        return;
    rc = serviceDispatchIn(&client, 2, profile_id, .out_num_objects = 1, .out_objects = &iface);
    if (!object_ok("AcquireInterface", rc, &iface, &root))
        return;

    if (!confirm("interface cmd 4 OpenEndpoint (interrupt IN)"))
        return;
    const OpenEpIn ep_in = {.addr = ep_addr, .max_urb = MAX_URB};
    rc = serviceDispatchIn(&iface, 4, ep_in, .out_num_objects = 1, .out_objects = &ep);
    if (!object_ok("OpenEndpoint", rc, &ep, &root))
        return;

    dpage = aligned_alloc(PAGE, PAGE);
    rpage = aligned_alloc(PAGE, PAGE);
    if (!dpage || !rpage) {
        out("out of memory\n");
        return;
    }
    memset(dpage, 0, PAGE);
    memset(rpage, 0, PAGE);
    MemoryInfo mi;
    u32 pi;
    svcQueryMemory(&mi, &pi, (u64)dpage);
    out("data page %p: type=0x%x attr=0x%x perm=0x%x\n", dpage, mi.type, mi.attr, mi.perm);
    svcQueryMemory(&mi, &pi, (u64)rpage);
    out("report page %p: type=0x%x attr=0x%x perm=0x%x\n", rpage, mi.type, mi.attr, mi.perm);
    rc = tmemCreateFromMemory(&tm, rpage, PAGE, Perm_Rw);
    out("tmemCreateFromMemory rc=0x%x handle=0x%x\n", rc, tm.handle);
    if (R_FAILED(rc))
        return;
    tm_made = true;

    if (!confirm("endpoint cmd 0 BindBuffer (once)"))
        return;
    const BindIn bind = {.data_size = PAGE, .report_size = PAGE, .data_addr = (u64)dpage};
    bind_sent = true; // never a second bind, not even after a failure
    rc = serviceDispatchIn(&ep, 0, bind, .in_num_handles = 1, .in_handles = {tm.handle});
    out("BindBuffer rc=0x%x\n", rc);
    if (R_FAILED(rc))
        return;

    rc = serviceDispatch(&ep, 1, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &done_event);
    out("completion event rc=0x%x handle=0x%x\n", rc, done_event);
    if (R_FAILED(rc)) {
        done_event = INVALID_HANDLE;
        return;
    }

    if (!confirm("read reports (endpoint cmd 2 BatchBufferAsync, one at a time)"))
        return;
    read_loop(mps);
}

int main(void)
{
    socketInitializeDefault();
    nxlinkStdio();
    logf = fopen("sdmc:/usbhs-tablet.log", "w");
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);

    out("usbhs-tablet: looking for %04x:%04x on usb:hs (plug the tablet in before starting)\n", TABLET_VID,
        TABLET_PID);
    run();
    teardown();

    out("usbhs-tablet: done, press + to exit\n");
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
            break;
        svcSleepThread(10 * 1000 * 1000ULL);
    }
    if (logf)
        fclose(logf);
    socketExit();
    return 0;
}
