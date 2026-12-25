/*
 * USB devices taken from the system (lx_usb.c), for lx_tablet.c and lx_rawkeys.c: one struct usb_dev each, with a
 * thread that finds a device, opens it, runs the driver's code and gives the device back.
 */
#ifndef LX_USB_H
#define LX_USB_H

#include <switch.h>

#include <string.h>

#define PAGE 0x1000
#define PROFILE_SIZE 0x128
#define MAX_LISTED 60 /* usb:obsv's own table size */
#define MAX_URB 4
#define SLOT 0x18
#define USB_IFACES 4
#define SECOND 1000000000ull
#define MS 1000000ull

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
    u32 descriptor_size;
    u8 descriptor[2048]; /* the HID report descriptor */
    struct pipe in, out;
};

struct usb_dev {
    /* The driver's. The functions run on the device's thread. */
    const char *name;                                       /* for the log */
    int boot_keyboards;                                     /* only interfaces of class 03/01/01, else any HID one */
    int (*enabled)(void);
    int (*wanted)(u16 vid, u16 pid);
    const char *(*refuse)(struct usb_dev *d, int listed);   /* may be NULL; why the device in d->list is left alone */
    void (*idle)(void);                                     /* may be NULL; nothing is open */
    const char *(*run)(struct usb_dev *d, u32 *reports);    /* until it is gone or not wanted; returns why it stopped */
    void (*closing)(void);

    /* For run(). */
    Handle available; /* signalled when the set of devices changes */
    UEvent change;    /* usb_dev_changed */
    volatile int quit;
    u16 vid, pid;
    struct iface iface[USB_IFACES];
    int open; /* interfaces acquired */

    /* lx_usb.c's. */
    Service client;
    Profile list[MAX_LISTED];
    Result list_rc;
    u32 id;       /* the open device's instance (profile_instance) */
    u32 used[32]; /* instances already opened once */
    u32 used_count;
    u64 lost;     /* tick; when the last one went away by itself, 0 = given back */
    u16 lost_vid, lost_pid;
    Thread thread;
    int thread_state; /* 0 not started, 1 running, -1 failed */
};

static inline u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static inline u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static inline u16 profile_vid(const Profile *p) { return rd16(p->raw + 0x20); }
static inline u16 profile_pid(const Profile *p) { return rd16(p->raw + 0x22); }
/* A serial number the sysmodule gives a device each time it is enumerated (0x4f9a0), the same for all its interfaces and
   in usb:hs and usb:obsv. Opening a client session for a device enumerates it again, and so does closing it. (The
   interface id at +0 is no use: usb:obsv always writes 0 there, 0x7fb1c.) */
static inline u32 profile_instance(const Profile *p) { return rd32(p->raw + 0x10); }
static inline int profile_is_hid(const Profile *p) { return p->raw[0x2a + 5] == 3; }


/* Starts the thread the first time (1 = it runs), and tells it that something changed. Not from two threads at once. */
int usb_dev_start(struct usb_dev *d);
void usb_dev_changed(struct usb_dev *d);

int usb_list(struct usb_dev *d);
int usb_still_attached(struct usb_dev *d);
int usb_control(struct iface *f, SetupPacket setup, void *data);
int usb_open_pipe(struct iface *f, struct pipe *p, u8 address);
Result usb_submit(struct pipe *p, u32 size);
int usb_reap(struct pipe *p, XferReport *rep);
int usb_write_report(struct iface *f, u8 *data, int size);

#endif
