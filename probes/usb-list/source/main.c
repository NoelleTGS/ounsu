// usb-list: which USB devices does the console see? Lists every interface through usb:obsv, the usb sysmodule's
// observer, and again whenever something is plugged in or out. Nothing is acquired, opened or written to a device.
//
// Layouts read from usb.gen2 23.0.1 (FEASIBILITY.md 2026-12-25), not guessed:
//   root cmd 0      -> IHostObserverSession, no input
//   session cmd 1   GetInterfaceCount: raw 0x1c filter -> u32
//   session cmd 2   GetInterfaceProfile: raw 0x1c filter, Out|HipcAutoSelect array of 0x128-byte profiles -> u32
// The filter is usb:hs's first 0x1c bytes; all zero matches everything. The server takes only 3 sessions, so root and
// the observer share one as a domain. If all are taken, smGetService never returns: leave with HOME.
// Output goes to nxlink and to sdmc:/usb-list.log. tools/match-tablets.py reads it.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <switch.h>

#define MAX_IFACES 60 // the server's own table size

typedef struct { u8 raw[0x1c]; } Filter;
typedef struct { u8 raw[0x128]; } Profile;

static FILE *logf;

static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
    if (logf) {
        va_start(ap, fmt);
        vfprintf(logf, fmt, ap);
        va_end(ap);
        fflush(logf);
        fsync(fileno(logf));
    }
}

static u16 rd16(const u8 *p) { return p[0] | p[1] << 8; }

static void show(const Profile *p, u32 n)
{
    out("LIST %u interface(s)\n", n);
    for (u32 i = 0; i < n; i++) {
        const u8 *r = p[i].raw, *d = r + 0x18, *c = r + 0x2a;
        out("  %04x:%04x bcd=%04x interface=%u class=%02x/%02x/%02x speed=%u", rd16(d + 8), rd16(d + 10), rd16(d + 12),
            c[2], c[5], c[6], c[7], r[0x33]);
        for (int k = 0; k < 30; k++) {
            const u8 *e = r + 0x36 + 8 * k;
            if (e[0])
                out(" ep%02x/%s/%u/%u", e[3], (e[4] & 3) == 3 ? "int" : (e[4] & 3) == 2 ? "bulk" : "other", rd16(e + 5),
                    e[7]);
        }
        out("\n");
    }
}

int main(void)
{
    static Profile now[MAX_IFACES], last[MAX_IFACES];
    u32 last_n = ~0u;
    PadState pad;
    Service root = {0}, observer = {0};

    socketInitializeDefault();
    nxlinkStdio();
    logf = fopen("sdmc:/usb-list.log", "w");
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);

    out("usb-list: opening usb:obsv\n");
    Result rc = smGetService(&root, "usb:obsv");
    out("smGetService rc=0x%x\n", rc);
    if (R_SUCCEEDED(rc)) {
        rc = serviceConvertToDomain(&root);
        out("ConvertToDomain rc=0x%x\n", rc);
        rc = serviceDispatch(&root, 0, .out_num_objects = 1, .out_objects = &observer);
        out("observer session rc=0x%x\n", rc);
    }
    const bool ok = R_SUCCEEDED(rc) && serviceIsActive(&observer);
    if (ok)
        out("plug tablets in and out, one at a time; + = exit\n");
    else
        out("no observer; + = exit\n");

    for (u32 tick = 0; appletMainLoop(); tick++) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
            break;
        if (ok && tick % 25 == 0) { // twice a second
            const Filter all = {{0}};
            u32 n = 0;
            memset(now, 0, sizeof(now));
            rc = serviceDispatchInOut(&observer, 2, all, n,
                                      .buffer_attrs = {SfBufferAttr_Out | SfBufferAttr_HipcAutoSelect},
                                      .buffers = {{now, sizeof(now)}});
            if (R_FAILED(rc)) {
                out("GetInterfaceProfile rc=0x%x: stop\n", rc);
                break;
            }
            if (n > MAX_IFACES)
                n = MAX_IFACES;
            if (n != last_n || memcmp(now, last, n * sizeof(Profile)) != 0) {
                show(now, n);
                memcpy(last, now, sizeof(now));
                last_n = n;
            }
        }
        svcSleepThread(20 * 1000000LL);
    }

    if (serviceIsActive(&observer))
        serviceClose(&observer);
    if (serviceIsActive(&root))
        serviceClose(&root);
    out("usb-list: done\n");
    if (logf)
        fclose(logf);
    socketExit();
    return 0;
}
