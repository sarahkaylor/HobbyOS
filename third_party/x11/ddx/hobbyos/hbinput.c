/*
 * hw/hobbyos/hbinput.c -- HobbyOS DDX input: the kernel's evdev node
 * (SYS_INPUT_READ, Linux 24-byte struct input_event records) turned into
 * dix keyboard + pointer events.  Derived from hw/vfb/InitInput.c.
 *
 * The node has no file descriptor (read_input_events() / get_events() are
 * non-blocking syscalls), so it cannot sit in the server's ospoll set.  Instead a block
 * handler drains it every time the server is about to sleep and bounds the
 * sleep to hbInputPollMs (default 10 ms) -- or 0 when it just queued
 * events, so they are processed before the next poll.
 *
 * Mapping:
 *   EV_KEY code < 0x100  -> key, X keycode = evdev code + 8 (evdev rules
 *                           keymap /X11/US.XKM); value 2 (autorepeat) is
 *                           dropped, XKB repeats on its own.
 *   BTN_LEFT/MIDDLE/RIGHT/SIDE/EXTRA (+BTN_TOUCH) -> buttons 1/2/3/8/9
 *   REL_WHEEL +/- -> button 4/5 click, REL_HWHEEL -/+ -> 6/7
 *   ABS_X/ABS_Y (0..32767: vmmouse via the kernel decoder, ARM
 *   virtio-tablet) -> absolute screen position on the "HobbyOS pointer"
 *   slave (Absolute valuators, screen pixels).
 *   REL_X/REL_Y (x86 PS/2 -- QMP "rel" events land there -- or an ARM
 *   virtio mouse) -> RELATIVE motion on a second slave, "HobbyOS relative
 *   pointer", whose two valuators are Relative and unbounded: dix posts the
 *   unaccelerated, unclamped deltas in XI_RawMotion (what Wine's mouselook
 *   reads: winex11 mouse.c update_relative_valuators wants valuators 0/1
 *   in XIModeRelative on the master; the master takes the classes of the
 *   slave that moved last, announced by XI_DeviceChanged).  The kernel
 *   (src/kernel/evdev.c) also integrates a PS/2 packet into ABS_X/ABS_Y for
 *   consumers that only read absolute positions; a packet that carries
 *   REL_X/REL_Y is a relative packet, so its ABS rows are ignored here and
 *   its buttons go to the relative slave too.  Motion is coalesced per
 *   EV_SYN packet and flushed before any button so clicks land at the
 *   packet's position.
 */
#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <X11/X.h>
#include "mi.h"
#include <X11/Xproto.h>
#include "scrnintstr.h"
#include "inputstr.h"
#include <X11/Xos.h>
#include "mipointer.h"
#include "xkbsrv.h"
#include <X11/keysym.h>
#include "xserver-properties.h"
#include "exevents.h"
#include "extinit.h"
#include "inpututils.h"
#include "hobbyos.h"

extern int read_input_events(void *buf, int max_events);   /* SYS_INPUT_READ */
extern int get_events(void *buf, int max_events);          /* SYS_GET_EVENTS */

/* SYS_GET_EVENTS record: the kernel ring's raw triple (8 bytes). */
struct hb_raw_event {
    uint16_t type, code;
    uint32_t value;
};

struct hb_input_event {         /* Linux ABI, 24 bytes */
    int64_t sec, usec;
    uint16_t type, code;
    int32_t value;
};

#define HB_EV_SYN 0x00
#define HB_EV_KEY 0x01
#define HB_EV_REL 0x02
#define HB_EV_ABS 0x03
#define HB_REL_X 0x00
#define HB_REL_Y 0x01
#define HB_REL_HWHEEL 0x06
#define HB_REL_WHEEL 0x08
#define HB_ABS_X 0x00
#define HB_ABS_Y 0x01
#define HB_ABS_MAX 32767
#define HB_BTN_LEFT 0x110
#define HB_BTN_RIGHT 0x111
#define HB_BTN_MIDDLE 0x112
#define HB_BTN_SIDE 0x113
#define HB_BTN_EXTRA 0x114
#define HB_BTN_TOUCH 0x14a

#define HB_MIN_KEYCODE 8
#define HB_MAX_KEYCODE 255
#define HB_NBUTTONS 9
#define HB_NAXES 2

int hbInputPollMs = HB_INPUT_POLL_MS_DEFAULT;

static DeviceIntPtr hbPointer, hbKeyboard, hbRelPointer;
static int hbPx = -1, hbPy = -1;        /* current pointer position */
static Bool hbMotionPending;
static int hbRelDx, hbRelDy;            /* this packet's relative motion */
static Bool hbRelPacket;                /* this packet carried REL_X/REL_Y */
unsigned long hbRelEvents;              /* stats: relative motions posted */
static Bool hbBlockRegistered;
unsigned long hbInputEvents;            /* stats (debugger aid) */

void
ProcessInputEvents(void)
{
    mieqProcessInputEvents();
}

void
DDXRingBell(int volume, int pitch, int duration)
{
}

/* ---- devices ------------------------------------------------------------ */
static int
hbKeybdProc(DeviceIntPtr pDevice, int onoff)
{
    DevicePtr pDev = (DevicePtr) pDevice;

    switch (onoff) {
    case DEVICE_INIT:
        /* NULL RMLVO = the built-in defaults (evdev/pc105/us); the patched
         * xkb/ddxLoad.c answers with /X11/US.XKM. */
        if (!InitKeyboardDeviceStruct(pDevice, NULL, NULL, NULL))
            return BadAlloc;
        break;
    case DEVICE_ON:
        pDev->on = TRUE;
        break;
    case DEVICE_OFF:
        pDev->on = FALSE;
        break;
    case DEVICE_CLOSE:
        break;
    }
    return Success;
}

static int
hbMouseProc(DeviceIntPtr pDevice, int onoff)
{
    BYTE map[HB_NBUTTONS + 1];
    DevicePtr pDev = (DevicePtr) pDevice;
    Atom btn_labels[HB_NBUTTONS] = { 0 };
    Atom axes_labels[HB_NAXES] = { 0 };
    int i;

    switch (onoff) {
    case DEVICE_INIT:
        for (i = 0; i <= HB_NBUTTONS; i++)
            map[i] = i;
        btn_labels[0] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_LEFT);
        btn_labels[1] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_MIDDLE);
        btn_labels[2] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_RIGHT);
        btn_labels[3] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_WHEEL_UP);
        btn_labels[4] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_WHEEL_DOWN);
        btn_labels[5] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_HWHEEL_LEFT);
        btn_labels[6] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_HWHEEL_RIGHT);
        btn_labels[7] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_SIDE);
        btn_labels[8] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_EXTRA);
        axes_labels[0] = XIGetKnownProperty(AXIS_LABEL_PROP_ABS_X);
        axes_labels[1] = XIGetKnownProperty(AXIS_LABEL_PROP_ABS_Y);
        if (!InitPointerDeviceStruct(pDev, map, HB_NBUTTONS, btn_labels,
                                     (PtrCtrlProcPtr) NoopDDA,
                                     GetMotionHistorySize(), HB_NAXES,
                                     axes_labels))
            return BadAlloc;
        /* Absolute axes in screen coordinates. */
        InitValuatorAxisStruct(pDevice, 0, axes_labels[0], 0,
                               hbScreenWidth() - 1, 1, 0, 1, Absolute);
        InitValuatorAxisStruct(pDevice, 1, axes_labels[1], 0,
                               hbScreenHeight() - 1, 1, 0, 1, Absolute);
        break;
    case DEVICE_ON:
        pDev->on = TRUE;
        break;
    case DEVICE_OFF:
        pDev->on = FALSE;
        break;
    case DEVICE_CLOSE:
        break;
    }
    return Success;
}

/* The relative slave: same buttons, two Relative, unbounded valuators. */
static int
hbRelMouseProc(DeviceIntPtr pDevice, int onoff)
{
    BYTE map[HB_NBUTTONS + 1];
    DevicePtr pDev = (DevicePtr) pDevice;
    Atom btn_labels[HB_NBUTTONS] = { 0 };
    Atom axes_labels[HB_NAXES] = { 0 };
    int i;

    switch (onoff) {
    case DEVICE_INIT:
        for (i = 0; i <= HB_NBUTTONS; i++)
            map[i] = i;
        btn_labels[0] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_LEFT);
        btn_labels[1] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_MIDDLE);
        btn_labels[2] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_RIGHT);
        btn_labels[3] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_WHEEL_UP);
        btn_labels[4] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_WHEEL_DOWN);
        btn_labels[5] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_HWHEEL_LEFT);
        btn_labels[6] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_HWHEEL_RIGHT);
        btn_labels[7] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_SIDE);
        btn_labels[8] = XIGetKnownProperty(BTN_LABEL_PROP_BTN_EXTRA);
        axes_labels[0] = XIGetKnownProperty(AXIS_LABEL_PROP_REL_X);
        axes_labels[1] = XIGetKnownProperty(AXIS_LABEL_PROP_REL_Y);
        if (!InitPointerDeviceStruct(pDev, map, HB_NBUTTONS, btn_labels,
                                     (PtrCtrlProcPtr) NoopDDA,
                                     GetMotionHistorySize(), HB_NAXES,
                                     axes_labels))
            return BadAlloc;
        InitValuatorAxisStruct(pDevice, 0, axes_labels[0], NO_AXIS_LIMITS,
                               NO_AXIS_LIMITS, 1, 0, 1, Relative);
        InitValuatorAxisStruct(pDevice, 1, axes_labels[1], NO_AXIS_LIMITS,
                               NO_AXIS_LIMITS, 1, 0, 1, Relative);
        break;
    case DEVICE_ON:
        pDev->on = TRUE;
        break;
    case DEVICE_OFF:
        pDev->on = FALSE;
        break;
    case DEVICE_CLOSE:
        break;
    }
    return Success;
}

/* ---- event translation -------------------------------------------------- */
/* Post this packet's relative motion: no POINTER_ACCELERATE, so the raw
 * event's processed values equal the device deltas, and the cursor moves
 * 1:1 (clamped to the screen by dix; the raw deltas are not). */
static void
hbFlushRel(void)
{
    ValuatorMask mask;

    if ((hbRelDx || hbRelDy) && hbRelPointer && hbRelPointer->public.on) {
        valuator_mask_zero(&mask);
        if (hbRelDx)
            valuator_mask_set(&mask, 0, hbRelDx);
        if (hbRelDy)
            valuator_mask_set(&mask, 1, hbRelDy);
        QueuePointerEvents(hbRelPointer, MotionNotify, 0, POINTER_RELATIVE,
                           &mask);
        hbRelEvents++;
        /* The sprite moved: the next absolute report must be posted even if
         * it repeats the last absolute position. */
        hbPx = hbPy = -1;
    }
    hbRelDx = hbRelDy = 0;
}

static void
hbFlushMotion(void)
{
    ValuatorMask mask;

    if (!hbMotionPending || !hbPointer || !hbPointer->public.on)
        return;
    hbMotionPending = FALSE;
    valuator_mask_zero(&mask);
    valuator_mask_set(&mask, 0, hbPx);
    valuator_mask_set(&mask, 1, hbPy);
    QueuePointerEvents(hbPointer, MotionNotify, 0,
                       POINTER_ABSOLUTE | POINTER_SCREEN, &mask);
}

static void
hbButton(int button, Bool down)
{
    ValuatorMask mask;
    DeviceIntPtr dev = hbRelPacket ? hbRelPointer : hbPointer;

    if (!dev || !dev->public.on)
        return;
    if (hbRelDx || hbRelDy)
        hbFlushRel();
    if (!hbRelPacket)
        hbFlushMotion();
    valuator_mask_zero(&mask);
    QueuePointerEvents(dev, down ? ButtonPress : ButtonRelease, button,
                       POINTER_RELATIVE, &mask);
}

static void
hbClick(int button, int count)
{
    if (count > 8)
        count = 8;
    while (count-- > 0) {
        hbButton(button, TRUE);
        hbButton(button, FALSE);
    }
}

static int
hbClamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static void
hbSetPos(int x, int y)
{
    if (hbRelPacket)
        return;         /* the kernel's integration of a relative packet */
    x = hbClamp(x, 0, hbScreenWidth() - 1);
    y = hbClamp(y, 0, hbScreenHeight() - 1);
    if (x != hbPx || y != hbPy) {
        hbPx = x;
        hbPy = y;
        hbMotionPending = TRUE;
    }
}

static void
hbHandleEvent(const struct hb_input_event *ev)
{
    switch (ev->type) {
    case HB_EV_SYN:
        if (ev->code == 0) {
            /* Coalesce consecutive pure-motion packets within a single
             * hbDrainInput() batch: leave hbMotionPending / (hbRelDx,hbRelDy)
             * queued until a non-motion event or the end of the drain batch. */
            hbRelPacket = FALSE;
        }
        break;
    case HB_EV_KEY:
        switch (ev->code) {
        case HB_BTN_LEFT:
        case HB_BTN_TOUCH:  hbButton(1, ev->value != 0); return;
        case HB_BTN_MIDDLE: hbButton(2, ev->value != 0); return;
        case HB_BTN_RIGHT:  hbButton(3, ev->value != 0); return;
        case HB_BTN_SIDE:   hbButton(8, ev->value != 0); return;
        case HB_BTN_EXTRA:  hbButton(9, ev->value != 0); return;
        }
        if (ev->code > 0 && ev->code + HB_MIN_KEYCODE <= HB_MAX_KEYCODE &&
            ev->value != 2 && hbKeyboard && hbKeyboard->public.on) {
            if (hbRelDx || hbRelDy)
                hbFlushRel();
            hbFlushMotion();
            QueueKeyboardEvents(hbKeyboard, ev->value ? KeyPress : KeyRelease,
                                ev->code + HB_MIN_KEYCODE);
        }
        break;
    case HB_EV_REL:
        switch (ev->code) {
        case HB_REL_X:
            if (!hbRelPacket && hbMotionPending)
                hbFlushMotion();
            hbRelPacket = TRUE;
            hbMotionPending = FALSE;
            hbRelDx += ev->value;
            break;
        case HB_REL_Y:
            if (!hbRelPacket && hbMotionPending)
                hbFlushMotion();
            hbRelPacket = TRUE;
            hbMotionPending = FALSE;
            hbRelDy += ev->value;
            break;
        case HB_REL_WHEEL:
            if (ev->value > 0) hbClick(4, ev->value);
            else if (ev->value < 0) hbClick(5, -ev->value);
            break;
        case HB_REL_HWHEEL:
            if (ev->value < 0) hbClick(6, -ev->value);
            else if (ev->value > 0) hbClick(7, ev->value);
            break;
        }
        break;
    case HB_EV_ABS: {
        int v = hbClamp(ev->value, 0, HB_ABS_MAX);
        if (!hbRelPacket && (hbRelDx || hbRelDy))
            hbFlushRel();
        /* ABS spans the whole framebuffer (the glass); the screen may be
         * smaller after a RandR mode set (top-left aligned), hbSetPos clamps. */
        if (ev->code == HB_ABS_X)
            hbSetPos((int) (((int64_t) v * (hbFbWidth() - 1) + HB_ABS_MAX / 2) / HB_ABS_MAX),
                     hbPy < 0 ? hbScreenHeight() / 2 : hbPy);
        else if (ev->code == HB_ABS_Y)
            hbSetPos(hbPx < 0 ? hbScreenWidth() / 2 : hbPx,
                     (int) (((int64_t) v * (hbFbHeight() - 1) + HB_ABS_MAX / 2) / HB_ABS_MAX));
        break;
    }
    }
}

/*
 * Both syscalls drain the same kernel ring.  SYS_INPUT_READ (Linux 24-byte
 * records) is preferred.  Kernels before the icewm-port integration fix
 * had its range check inverted (a VALID buffer got -EFAULT); on -EFAULT the
 * DDX still switches for good to SYS_GET_EVENTS, the desktop's call, which
 * returns the raw triples.
 */
static Bool hbUseGetEvents;
static int hbInputFd = -1;
static Bool hbInputPollNotify;
#define HB_INPUT_NOTIFY_FALLBACK_MS 50

static int
hbReadBatch(struct hb_input_event *evs, int max)
{
    struct hb_raw_event raw[64];
    int n, i;

    if (hbInputFd >= 0) {
        ssize_t r = read(hbInputFd, evs, (size_t) max * sizeof(*evs));
        if (r >= 0)
            return (int) (r / (ssize_t) sizeof(*evs));
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
    }
    if (!hbUseGetEvents) {
        n = read_input_events(evs, max);
        if (n != -14 /* -EFAULT */)
            return n;
        hbUseGetEvents = TRUE;
        LogMessage(X_WARNING, "hobbyos: SYS_INPUT_READ returned -EFAULT for a "
                   "valid buffer; using SYS_GET_EVENTS\n");
    }
    if (max > 64)
        max = 64;
    n = get_events(raw, max);
    for (i = 0; i < n; i++) {
        evs[i].sec = evs[i].usec = 0;
        evs[i].type = raw[i].type;
        evs[i].code = raw[i].code;
        evs[i].value = (int32_t) raw[i].value;
    }
    return n;
}

/* Drain the ring; returns how many records were handled. */
static int
hbDrainInput(void)
{
    struct hb_input_event evs[64];
    int total = 0, n, i;

    do {
        n = hbReadBatch(evs, 64);
        if (n <= 0)
            break;
        if (n > 64)
            n = 64;
        for (i = 0; i < n; i++)
            hbHandleEvent(&evs[i]);
        total += n;
    } while (n > 0 && total < 4096);
    /* A relative packet cut by the batch limit is finished by its own SYN
     * later; completed relative/absolute motion bursts flush once here. */
    if (!hbRelPacket) {
        if (hbRelDx || hbRelDy)
            hbFlushRel();
        hbFlushMotion();
    }
    hbInputEvents += total;
    return total;
}

static void
hbInputNotify(int fd, int ready, void *data)
{
    (void) fd;
    (void) ready;
    (void) data;
    (void) hbDrainInput();
}

static void
hbBlockHandler(void *blockData, void *timeout)
{
    if (hbDrainInput() > 0) {
        AdjustWaitForDelay(timeout, 0);
    }
    else if (hbInputPollNotify) {
        int fallback = hbInputPollMs == HB_INPUT_POLL_MS_DEFAULT
                           ? HB_INPUT_NOTIFY_FALLBACK_MS
                           : hbInputPollMs;
        AdjustWaitForDelay(timeout, fallback);
    }
    else {
        AdjustWaitForDelay(timeout, hbInputPollMs);
    }
}

static void
hbWakeupHandler(void *blockData, int result)
{
}

static void
hbOpenInputNotifyFd(void)
{
    int fd;
    struct pollfd pfd;
    int pr;

    if (hbInputFd >= 0)
        return;
    fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return;
    hbInputFd = fd;
    /* Drain any queued startup events so the readiness probe tests an empty ring. */
    (void) hbDrainInput();
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    pr = poll(&pfd, 1, 0);
    if (pr == 0 && (pfd.revents & (POLLIN | POLLERR | POLLNVAL)) == 0) {
        if (SetNotifyFd(fd, hbInputNotify, X_NOTIFY_READ, NULL)) {
            hbInputPollNotify = TRUE;
            LogMessage(X_INFO, "hobbyos: input: event-driven /dev/input/event0 "
                       "via SetNotifyFd (fallback %d ms)\n",
                       HB_INPUT_NOTIFY_FALLBACK_MS);
            return;
        }
    }
    /* Older kernel without pollable FILE_TYPE_DEVINPUT: fall back to timed poll. */
    close(fd);
    hbInputFd = -1;
    hbInputPollNotify = FALSE;
}

void
InitInput(int argc, char *argv[])
{
    Atom xiclass;

    hbPointer = AddInputDevice(serverClient, hbMouseProc, TRUE);
    hbRelPointer = AddInputDevice(serverClient, hbRelMouseProc, TRUE);
    hbKeyboard = AddInputDevice(serverClient, hbKeybdProc, TRUE);
    xiclass = MakeAtom(XI_MOUSE, sizeof(XI_MOUSE) - 1, TRUE);
    AssignTypeAndName(hbPointer, xiclass, "HobbyOS pointer");
    AssignTypeAndName(hbRelPointer, xiclass, "HobbyOS relative pointer");
    xiclass = MakeAtom(XI_KEYBOARD, sizeof(XI_KEYBOARD) - 1, TRUE);
    AssignTypeAndName(hbKeyboard, xiclass, "HobbyOS keyboard");
    (void) mieqInit();
    hbOpenInputNotifyFd();
    if (!hbBlockRegistered)
        hbBlockRegistered = RegisterBlockAndWakeupHandlers(hbBlockHandler,
                                                           hbWakeupHandler,
                                                           NULL);
}

void
CloseInput(void)
{
    if (hbInputFd >= 0) {
        if (hbInputPollNotify)
            RemoveNotifyFd(hbInputFd);
        close(hbInputFd);
        hbInputFd = -1;
        hbInputPollNotify = FALSE;
    }
    if (hbBlockRegistered) {
        RemoveBlockAndWakeupHandlers(hbBlockHandler, hbWakeupHandler, NULL);
        hbBlockRegistered = FALSE;
    }
    hbPointer = hbKeyboard = hbRelPointer = NULL;
    mieqFini();
}
