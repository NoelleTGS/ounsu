// usbhs-rate: how often does a USB tablet or keyboard really report, read through usb:hs instead of hid?
//
// hid hands out keyboard state 125 times a second whatever the keyboard does (logs/kbd-rate.log). This reads the
// device's own interrupt endpoint and measures the time between reports. The usb:hs sequence is usbhs-control's, which
// is proven on the CTL-671. New here, and so the first suspects if something goes wrong: the filter's interface class
// fields (a keyboard has several interfaces, only the 03/01/01 one is wanted) and taking a keyboard away from hid.
//
// Pick a device with the controller: A = tablet (move the pen in circles all the time), X = keyboard (mash several
// keys), Y = keyboard for 5 s, then interface cmd 5 ResetDevice before letting go: hid didn't take the keyboard back
// after a plain teardown, does it after a reset? One device per launch. X also measures 5 s only. Every step of letting
// go is followed by a look at what hid and usb:hs say (watch_hid), and so is the time until + is pressed. Nothing is logged during the measurement, and never which keys were pressed.
// Output goes to nxlink and to sdmc:/usbhs-rate.log.
#include <malloc.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <switch.h>

#define PROFILE_SIZE 0x128
#define PAGE 0x1000
#define MAX_URB 4
#define REPORT_SLOT 0x18
#define READ_SECONDS 20
#define MAX_REPORTS (READ_SECONDS * 8000 + 1000)
#define GAP_US 20000 // a longer pause means the pen or the keys were at rest
#define CANCEL_WAIT_NS 2000000000ULL
#define CTRL_WAIT_NS 3000000000ULL
#define RC_NO_REPORT 0x57d25 // GetXferReport: nothing finished yet

typedef struct { const char *name; u16 vid, pid; bool keyboard; } Device;
static const Device tablet_device = {"Wacom CTL-671", 0x056a, 0x0301, false};
static const Device keyboard_device = {"Wooting 80HE", 0x31e3, 0x1402, true};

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
typedef struct { u8 bmRequestType, bRequest; u16 wValue, wIndex, wLength; } SetupPacket;
typedef struct { SetupPacket setup; u64 buffer; u64 ignored; } CtrlXferIn;
typedef struct { u32 id; u32 result; u64 buffer; u64 transferred; } XferReport;
_Static_assert(sizeof(SetupPacket) == 8 && sizeof(CtrlXferIn) == 0x18, "CtrlXferAsync raw");
_Static_assert(sizeof(XferReport) == 0x18, "GetXferReport raw");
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
static Handle ctrl_event = INVALID_HANDLE;
static u8 *cpage; // control-transfer buffer: a whole page, since the server maps whole pages
static bool ctrl_outstanding;
static u8 *dpage, *rpage;
static TransferMemory tm;
static bool tm_made, outstanding;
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

// Waits until the pending control transfer has a report. False = still pending after ns.
static bool ctrl_wait(u64 ns, XferReport *rep)
{
    u64 start = armGetSystemTick();
    for (;;) {
        u64 spent = armTicksToNs(armGetSystemTick() - start);
        Result wait = svcWaitSynchronizationSingle(ctrl_event, spent < ns ? ns - spent : 0);
        if (R_SUCCEEDED(wait))
            svcResetSignal(ctrl_event);
        memset(rep, 0xa5, sizeof(*rep));
        Result rc = serviceDispatchOut(&iface, 3, *rep);
        if (R_SUCCEEDED(rc)) {
            ctrl_outstanding = false; // the server is done with cpage
            return true;
        }
        if (rc != RC_NO_REPORT || R_FAILED(wait)) {
            out("  no report: event wait rc=0x%x, GetXferReport rc=0x%x\n", wait, rc);
            return false;
        }
    }
}

static void ctrl_cancel(void)
{
    XferReport rep;
    Result rc = serviceDispatch(&iface, 10);
    out("  CancelTransfer rc=0x%x\n", rc);
    if (R_SUCCEEDED(rc) && ctrl_wait(CANCEL_WAIT_NS, &rep))
        out("  cancelled: id=%u result=0x%x\n", rep.id, rep.result);
}

// One control transfer. OUT data is taken from `data`; IN data is left in cpage. Returns the number of bytes, or -1.
static s64 ctrl_transfer(const char *what, SetupPacket setup, const void *data)
{
    const bool in_dir = (setup.bmRequestType & 0x80) != 0;
    if (ctrl_outstanding || setup.wLength > PAGE)
        return -1;
    memset(cpage, in_dir ? 0xa5 : 0, PAGE); // bytes the device didn't write stay a5
    if (!in_dir && setup.wLength)
        memcpy(cpage, data, setup.wLength);
    armDCacheFlush(cpage, PAGE);
    svcResetSignal(ctrl_event);

    const CtrlXferIn in = {.setup = setup, .buffer = (u64)cpage, .ignored = 0};
    hexdump("  interface cmd2 raw ", (const u8 *)&in, sizeof(in));
    Result rc = serviceDispatchIn(&iface, 2, in);
    out("%s: CtrlXferAsync rc=0x%x\n", what, rc);
    if (R_FAILED(rc))
        return -1;
    ctrl_outstanding = true;

    XferReport rep;
    if (!ctrl_wait(CTRL_WAIT_NS, &rep)) {
        ctrl_cancel();
        return -1;
    }
    armDCacheFlush(cpage, PAGE);
    out("%s: id=%u result=0x%x transferred=%llu buffer %s\n", what, rep.id, rep.result,
        (unsigned long long)rep.transferred, rep.buffer == (u64)cpage ? "ok" : "MISMATCH");
    if (rep.result != 0 || rep.transferred > setup.wLength)
        return -1;
    if (in_dir)
        hexdump("  ", cpage, (u32)rep.transferred);
    return (s64)rep.transferred;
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

static void watch_hid(const char *when, u32 ms);

static u32 *when_us;   // arrival time of each report
static u8 *moved;      // the report differs from the previous one (tablet: in its X/Y)
static u32 count;
static bool reset_at_end;
static int read_seconds = READ_SECONDS;

static int cmp_u32(const void *a, const void *b)
{
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x < y ? -1 : x > y;
}

// Rate, percentiles and histogram of the time between reports (all of them, or only the ones that changed).
static void stats(const char *what, bool only_moved)
{
    u32 *gap = malloc(sizeof(u32) * (count + 1));
    u32 n = 0, prev = 0, pauses = 0, hist[17] = {0}, coarse[4] = {0};
    u64 active = 0;
    bool have = false;
    if (!gap)
        return;
    for (u32 i = 0; i < count; i++) {
        if (only_moved && !moved[i])
            continue;
        if (have) {
            u32 d = when_us[i] - prev;
            if (d > GAP_US) {
                pauses++;
            } else {
                gap[n++] = d;
                active += d;
                if (d < 2000) hist[d / 125]++;
                else coarse[d < 4000 ? 0 : d < 7000 ? 1 : d < 9000 ? 2 : 3]++;
            }
        }
        prev = when_us[i];
        have = true;
    }
    if (n && active) {
        qsort(gap, n, sizeof(u32), cmp_u32);
        out("%s: %u intervals, %u pauses left out: %.1f per second while active\n", what, n, pauses, n * 1e6 / active);
        out("  interval us: min %u, 1%% %u, median %u, 99%% %u, max %u\n", gap[0], gap[n / 100], gap[n / 2],
            gap[(u64)n * 99 / 100], gap[n - 1]);
        for (int i = 0; i < 16; i++)
            if (hist[i])
                out("  %5d-%5d us: %u\n", i * 125, i * 125 + 125, hist[i]);
        out("  2-4 ms: %u, 4-7 ms: %u, 7-9 ms: %u, 9-20 ms: %u\n", coarse[0], coarse[1], coarse[2], coarse[3]);
    } else {
        out("%s: no intervals\n", what);
    }
    free(gap);
}

static void read_loop(const Device *dev, u16 mps)
{
    u8 last[64] = {0};
    u32 last_len = 0, size = mps;
    out("MEASURING %d s: %s (B = stop)\n", read_seconds,
        dev->keyboard ? "mash several keys as fast as you can" : "keep the pen moving in circles");
    u64 start = armGetSystemTick(), last_pad = start;
    while (count < MAX_REPORTS) {
        u64 now = armGetSystemTick();
        if (armTicksToNs(now - start) >= read_seconds * 1000000000ULL)
            break;
        if (armTicksToNs(now - last_pad) >= 100000000ULL) {
            last_pad = now;
            padUpdate(&pad);
            if (!appletMainLoop() || (padGetButtonsDown(&pad) & (HidNpadButton_B | HidNpadButton_Plus)))
                break;
        }
        if (!outstanding) {
            svcResetSignal(done_event);
            Result rc = submit_read(size);
            if (R_FAILED(rc)) {
                out("BatchBufferAsync rc=0x%x: stop\n", rc);
                break;
            }
        }
        if (R_FAILED(svcWaitSynchronizationSingle(done_event, 20 * 1000000ULL)))
            continue;
        now = armGetSystemTick();
        svcResetSignal(done_event);
        armDCacheFlush(dpage, size);
        u32 id = 0, res = 0;
        u64 n = 0;
        int k = reap(&id, &res, &n);
        if (k == 0)
            continue;
        outstanding = false;
        if (k != 1 || res != 0 || id != xfer_id || n > size) {
            out("completion: slots=%d id=%u (xfer %u) result=0x%x bytes=%llu: stop\n", k, id, xfer_id, res,
                (unsigned long long)n);
            break;
        }
        // A tablet's idle and out-of-range reports don't count.
        if (!dev->keyboard && !(n >= 9 && dpage[0] == 0x02 && (dpage[1] & 0x40)))
            continue;
        when_us[count] = (u32)(armTicksToNs(now - start) / 1000);
        moved[count] = dev->keyboard ? n != last_len || memcmp(dpage, last, n) != 0 : memcmp(dpage + 2, last + 2, 4) != 0;
        count++;
        memcpy(last, dpage, n);
        last_len = (u32)n;
    }
    out("measured: %u reports in %llu ms\n", count,
        (unsigned long long)(armTicksToNs(armGetSystemTick() - start) / 1000000));
    stats("all reports", false);
    stats(dev->keyboard ? "reports with a key change" : "reports with a new position", true);
}

static void run(void)
{
    const Device *dev = NULL;
    out("choose: A = tablet (%s), X = keyboard (%s), Y = keyboard 5 s + ResetDevice, + = exit\n", tablet_device.name, keyboard_device.name);
    while (!dev && appletMainLoop()) {
        padUpdate(&pad);
        u64 d = padGetButtonsDown(&pad);
        if (d & HidNpadButton_A) dev = &tablet_device;
        else if (d & HidNpadButton_X) {
            dev = &keyboard_device;
            read_seconds = 5;
        }
        else if (d & HidNpadButton_Y) {
            dev = &keyboard_device;
            reset_at_end = true;
            read_seconds = 5;
        } else if (d & HidNpadButton_Plus) return;
        svcSleepThread(10 * 1000 * 1000ULL);
    }
    if (!dev)
        return;
    out("%s, %04x:%04x\n", dev->name, dev->vid, dev->pid);
    watch_hid("before taking the device", 1000);

    when_us = malloc(sizeof(u32) * MAX_REPORTS);
    moved = malloc(MAX_REPORTS);
    cpage = aligned_alloc(PAGE, PAGE);
    dpage = aligned_alloc(PAGE, PAGE);
    rpage = aligned_alloc(PAGE, PAGE);
    if (!when_us || !moved || !cpage || !dpage || !rpage) {
        out("out of memory\n");
        return;
    }
    memset(dpage, 0, PAGE);
    memset(rpage, 0, PAGE);

    Result rc = smGetService(&root, "usb:hs");
    out("smGetService rc=0x%x\n", rc);
    if (R_FAILED(rc))
        return;
    rc = serviceConvertToDomain(&root);
    out("ConvertToDomain rc=0x%x\n", rc);
    if (R_FAILED(rc) || !serviceIsDomain(&root))
        return;

    OpenClientIn in = {.filter = {.idVendor = {.present = 1, .value = dev->vid},
                                  .idProduct = {.present = 1, .value = dev->pid}}};
    if (dev->keyboard) {
        in.filter.bInterfaceClass = (FilterU8){1, 3};
        in.filter.bInterfaceSubClass = (FilterU8){1, 1};
        in.filter.bInterfaceProtocol = (FilterU8){1, 1};
    }
    out("OpenClientSession...\n");
    rc = serviceDispatchIn(&root, 0, in, .in_num_handles = 1, .in_handles = {CUR_PROCESS_HANDLE},
                           .out_num_objects = 1, .out_objects = &client);
    if (!object_ok("OpenClientSession", rc, &client, &root))
        return;
    rc = serviceDispatch(&client, 0, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &state);
    out("state event rc=0x%x\n", rc);
    if (R_FAILED(rc)) {
        state = INVALID_HANDLE;
        return;
    }
    svcWaitSynchronizationSingle(state, 2000000000ULL);
    rc = serviceDispatch(&client, 1,
                         .buffer_attrs = {SfBufferAttr_Out | SfBufferAttr_HipcPointer | SfBufferAttr_FixedSize},
                         .buffers = {{profile, sizeof(profile)}});
    out("QueryAvailableInterface rc=0x%x\n", rc);
    if (R_FAILED(rc)) {
        out("not found: is it plugged in?\n");
        return;
    }
    decode_profile(profile);

    const u32 profile_id = rd32(profile);
    const u8 *desc = profile + 0x2a;
    u8 ep_addr = 0;
    u16 mps = 0;
    if (rd16(profile + 0x20) != dev->vid || rd16(profile + 0x22) != dev->pid || desc[5] != 3 ||
        (dev->keyboard && (desc[6] != 1 || desc[7] != 1)) || !pick_interrupt_in(profile, &ep_addr, &mps) || mps == 0 ||
        mps > 64) {
        out("not the interface this probe wants: nothing acquired\n");
        return;
    }
    out("AcquireInterface...\n");
    rc = serviceDispatchIn(&client, 2, profile_id, .out_num_objects = 1, .out_objects = &iface);
    if (!object_ok("AcquireInterface", rc, &iface, &root))
        return;

    if (!dev->keyboard) {
        rc = serviceDispatch(&iface, 1, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &ctrl_event);
        out("control event rc=0x%x\n", rc);
        if (R_FAILED(rc)) {
            ctrl_event = INVALID_HANDLE;
            return;
        }
        static const u8 pen_mode[2] = {0x02, 0x02};
        const SetupPacket set_mode = {0x21, 0x09, 0x0302, desc[2], sizeof(pen_mode)};
        if (ctrl_transfer("pen mode", set_mode, pen_mode) != sizeof(pen_mode))
            return;
    }

    const OpenEpIn ep_in = {.addr = ep_addr, .max_urb = MAX_URB};
    rc = serviceDispatchIn(&iface, 4, ep_in, .out_num_objects = 1, .out_objects = &ep);
    if (!object_ok("OpenEndpoint", rc, &ep, &root))
        return;
    rc = tmemCreateFromMemory(&tm, rpage, PAGE, Perm_Rw);
    out("tmemCreateFromMemory rc=0x%x\n", rc);
    if (R_FAILED(rc))
        return;
    tm_made = true;
    const BindIn bind = {.data_size = PAGE, .report_size = PAGE, .data_addr = (u64)dpage};
    rc = serviceDispatchIn(&ep, 0, bind, .in_num_handles = 1, .in_handles = {tm.handle}); // once, ever
    out("BindBuffer rc=0x%x\n", rc);
    if (R_FAILED(rc))
        return;
    rc = serviceDispatch(&ep, 1, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &done_event);
    out("completion event rc=0x%x\n", rc);
    if (R_FAILED(rc)) {
        done_event = INVALID_HANDLE;
        return;
    }
    read_loop(dev, mps);
}

// hid's view: is a keyboard / mouse connected, is any key down (not which)? Logs every change for ms milliseconds.
static void look_at_hid(bool force)
{
    static u32 last = ~0u;
    HidKeyboardState kb = {0};
    HidMouseState ms = {0};
    u32 now = 0;
    if (hidGetKeyboardStates(&kb, 1) >= 1) {
        now |= (u32)(kb.modifiers >> 32) & 1; // attributes, bit 0 = connected (lx/host/lx_input.c)
        for (size_t i = 0; i < sizeof(kb.keys) / sizeof(kb.keys[0]); i++)
            if (kb.keys[i]) now |= 2;
    }
    if (hidGetMouseStates(&ms, 1) >= 1 && (ms.attributes & HidMouseAttribute_IsConnected))
        now |= 4;
    if (now != last || force)
        out("  hid: keyboard %s, key %s, mouse %s\n", now & 1 ? "CONNECTED" : "not connected", now & 2 ? "down" : "up",
            now & 4 ? "connected" : "not connected");
    last = now;
}

static void watch_hid(const char *when, u32 ms)
{
    out("watch %u ms: %s\n", ms, when);
    for (u32 t = 0; t < ms; t += 20) {
        look_at_hid(t == 0);
        svcSleepThread(20 * 1000000LL);
    }
    look_at_hid(true);
    if (!serviceIsActive(&client))
        return;
    // Does usb:hs offer the interface again, and under a new id (= enumerated again)? Only looked at, never acquired.
    Result ev = state != INVALID_HANDLE ? svcWaitSynchronizationSingle(state, 0) : 1;
    if (R_SUCCEEDED(ev))
        svcResetSignal(state);
    static u8 again[PROFILE_SIZE];
    memset(again, 0, sizeof(again));
    Result rc = serviceDispatch(&client, 1,
                                .buffer_attrs = {SfBufferAttr_Out | SfBufferAttr_HipcPointer | SfBufferAttr_FixedSize},
                                .buffers = {{again, sizeof(again)}});
    out("  usb:hs: device event %s, query rc=0x%x id=%u (ours was %u)\n", R_SUCCEEDED(ev) ? "signalled" : "quiet", rc,
        rd32(again), rd32(profile));
}

static void teardown(void)
{
    out("teardown\n");
    if (ctrl_outstanding && serviceIsActive(&iface))
        ctrl_cancel();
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
    if (ctrl_outstanding)
        out("control buffer kept: its transfer was never confirmed finished\n");
    else
        free(cpage);
    cpage = NULL;
    if (serviceIsActive(&iface)) {
        if (reset_at_end && !outstanding && !ctrl_outstanding) {
            out("ResetDevice...\n");
            Result rc = serviceDispatch(&iface, 5);
            out("ResetDevice rc=0x%x\n", rc);
            watch_hid("after ResetDevice, interface still held", 3000);
        }
        serviceClose(&iface);
        watch_hid("after closing the interface", 3000);
    }
    if (ctrl_event != INVALID_HANDLE)
        svcCloseHandle(ctrl_event);
    if (done_event != INVALID_HANDLE)
        svcCloseHandle(done_event);
    if (serviceIsActive(&client)) {
        serviceClose(&client);
        client = (Service){0};
        watch_hid("after closing the client session", 3000);
    }
    if (serviceIsActive(&root)) {
        serviceClose(&root);
        root = (Service){0};
        watch_hid("after closing usb:hs", 3000);
    }
    if (state != INVALID_HANDLE)
        svcCloseHandle(state);
    out("teardown done\n");
}

int main(void)
{
    socketInitializeDefault();
    nxlinkStdio();
    logf = fopen("sdmc:/usbhs-rate.log", "w");
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    hidInitializeKeyboard();
    hidInitializeMouse();

    run();
    teardown();

    out("usbhs-rate: done. Press a key on the keyboard, then replug it and press a key again, then + to exit\n");
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
            break;
        look_at_hid(false);
        svcSleepThread(10 * 1000 * 1000ULL);
    }
    if (logf)
        fclose(logf);
    socketExit();
    return 0;
}
