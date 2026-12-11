/*
 * usbhid.h - definitions shared by the PSP driver and app.
 */
#ifndef USBHID_H
#define USBHID_H

/*
 * USB IDs. The PSP USB bus driver always reports Sony's vendor ID; the
 * product ID is the value handed to sceUsbActivate(). 0x01C9 is taken by
 * PSPLink's usbhostfs, so this project uses a different one. The host
 * binds its HID driver by interface class, so the exact PID does not matter.
 */
#define USBHID_VID 0x054C
#define USBHID_PID 0x01E8

/* Name under which the kernel PRX registers its USB driver. */
#define USBHID_DRIVER_NAME "USBHidDriver"

/* Interrupt IN endpoints (PSP -> host), one per HID interface:
 * interface 0 (keyboard) and interface 1 (mouse). */
#define USBHID_EP_KEYBOARD 0x81
#define USBHID_EP_MOUSE    0x82

#endif
