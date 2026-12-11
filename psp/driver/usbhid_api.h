/*
 * usbhid_api.h - functions usbhid_driver.prx exports to user mode.
 */
#ifndef USBHID_API_H
#define USBHID_API_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Queue text to be typed on the host as key presses (US keyboard layout).
 * Supported: printable ASCII, '\n' (Enter), '\t' (Tab), '\b' (Backspace).
 * Other bytes are skipped. Text queued while the host has not configured
 * the device is dropped when it does.
 *
 * @param text - user-mode buffer
 * @param len  - number of bytes in text
 * @return number of bytes queued (less than len if the queue is full),
 *         < 0 on error
 */
int usbHidType(const char *text, int len);

/* Mouse buttons for usbHidMouse() */
#define USBHID_MOUSE_LEFT   0x01
#define USBHID_MOUSE_RIGHT  0x02
#define USBHID_MOUSE_MIDDLE 0x04

/**
 * Set the mouse buttons and move the pointer / wheel.
 * The buttons stay pressed until a later call clears them, so call this on
 * press and on release. The movement is added to any movement not yet sent
 * (positive dx = right, dy = down, wheel = up).
 *
 * @return 0 on success, < 0 on error
 */
int usbHidMouse(unsigned int buttons, int dx, int dy, int wheel);

/** @return number of key strokes sent to the host since the driver was loaded */
unsigned int usbHidGetKeyCount(void);

/* Debug event log */
enum {
	USBHID_EV_START = 1,   /* bus driver started us */
	USBHID_EV_STOP,        /* bus driver stopped us */
	USBHID_EV_ATTACH,      /* host set the configuration, a = speed */
	USBHID_EV_DETACH,      /* host / cable gone */
	USBHID_EV_REQUEST,     /* control request: a = bmRequestType | bRequest << 8 | wValue << 16,
	                          b = wIndex | wLength << 16, c = our return value */
	USBHID_EV_CTRL_DONE,   /* EP0 reply finished: a = bytes sent, c = retcode */
	USBHID_EV_SEND_QUEUED, /* report queued: a = modifiers, b = key code */
	USBHID_EV_SEND,        /* report finished: a = modifiers, b = key code, c = result */
	USBHID_EV_TYPE,        /* text queued: a = length, b = bytes now waiting,
	                          c = sceKernelSetEventFlag result */
	USBHID_EV_MOUSE_QUEUED, /* mouse report queued: a = buttons,
	                          b = dx | dy << 8 | wheel << 16 (signed bytes) */
	USBHID_EV_MOUSE,       /* mouse report finished: a, b as above, c = result */
};

struct UsbHidEvent {
	unsigned int seq;
	unsigned int type;
	unsigned int a, b;
	int c;
};

/**
 * Copy debug events with sequence number >= from (at most max of them).
 * Only the last 32 events are kept.
 * @return number of events copied, < 0 on error
 */
int usbHidGetEvents(struct UsbHidEvent *out, int max, unsigned int from);

#ifdef __cplusplus
}
#endif

#endif
