/*
 * usbhid_driver.prx - kernel module that makes the PSP a USB HID keyboard
 * and mouse.
 *
 * The device has one configuration with two HID interfaces. Each interface
 * is a boot device with its own interrupt IN endpoint, so the host (and
 * also BIOS / UEFI firmware, which only understands boot devices) sees a
 * normal keyboard and a normal mouse:
 *
 *   interface 0  keyboard, boot protocol 1, EP 0x81, 8-byte report
 *                  byte 0     modifier bits (bit 1 = left shift)
 *                  byte 1     reserved
 *                  bytes 2-7  up to six pressed key codes (usage page 0x07)
 *
 *   interface 1  mouse, boot protocol 2, EP 0x82, 4-byte report
 *                  byte 0     buttons (bit 0 left, bit 1 right, bit 2 middle)
 *                  byte 1     X movement (-127..127)
 *                  byte 2     Y movement (-127..127)
 *                  byte 3     wheel (-127..127); boot hosts read only the
 *                             first three bytes and ignore it
 *
 * The user-mode EBOOT (psp/app) queues text with usbHidType(). The driver
 * thread turns every character into a "key down" report followed by an
 * "all keys up" report. usbHidMouse() sets the mouse buttons and adds
 * movement, which the thread sends as mouse reports. The two endpoints are
 * served independently: a host that only polls one of them (e.g. firmware
 * that only binds the keyboard) does not block the other.
 *
 * The sceUsbbd* API is only available to kernel code, which is why this
 * lives in its own PRX. The driver setup follows PSPLink's usbhostfs
 * driver, the reference for the undocumented parts of the sceUsbbd API.
 * usbhostfs has a single interface; for more than one, see the descriptor
 * tree structures below (struct HidUsbData).
 *
 * HID specifics on top of a plain vendor device:
 *   - The HID class descriptor (type 0x21) must follow the interface
 *     descriptor in the configuration descriptor. The bus driver's
 *     interface descriptor structure has an "extra" pointer/length pair
 *     (same layout as libusb 0.1) right after the endpoint pointer, which
 *     is where it goes.
 *   - The host fetches the report descriptor with a GET_DESCRIPTOR request
 *     addressed to the interface (wIndex = interface number). The bus
 *     driver passes it to our recvctl callback, which answers it on
 *     endpoint 0.
 */

#include <pspintrman.h>
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspusb.h>
#include <pspusbbus.h>
#include <string.h>

#include "usbhid.h"
#include "usbhid_api.h"

PSP_MODULE_INFO("USBHidDriver", PSP_MODULE_KERNEL, 1, 0);

/* Event flag bits */
#define EV_ATTACH     0x01 /* host configured the device */
#define EV_DETACH     0x02 /* cable pulled / driver stopped */
#define EV_KBD_DONE   0x04 /* keyboard report send request completed */
#define EV_TEXT       0x08 /* new text was queued */
#define EV_QUIT       0x10 /* module is being stopped */
#define EV_MOUSE      0x20 /* mouse state changed */
#define EV_MOUSE_DONE 0x40 /* mouse report send request completed */

/* Indices into g_endp. The index is the endpoint number. */
#define EP_CTRL     0
#define EP_KEYBOARD 1 /* 0x81 */
#define EP_MOUSE    2 /* 0x82 */
#define NUM_ENDP    3

/* Interface numbers */
#define IF_KEYBOARD    0
#define IF_MOUSE       1
#define NUM_INTERFACES 2

/* USB request codes used below */
#define REQ_GET_DESCRIPTOR 0x06
#define DESC_HID           0x21
#define DESC_REPORT        0x22

#define KEY_MOD_LSHIFT 0x02

#define KEYBOARD_REPORT_LEN 8
#define MOUSE_REPORT_LEN    4

/* ---------------------------------------------------------------------- */
/* Descriptors                                                            */
/* ---------------------------------------------------------------------- */

/* Boot keyboard report: modifiers, reserved byte and six key codes. No LED
 * output report, so the host never needs to send SET_REPORT requests. */
static const unsigned char kbd_report_desc[] = {
	0x05, 0x01, /* Usage Page (Generic Desktop)      */
	0x09, 0x06, /* Usage (Keyboard)                  */
	0xA1, 0x01, /* Collection (Application)          */
	0x05, 0x07, /*   Usage Page (Keyboard/Keypad)    */
	0x19, 0xE0, /*   Usage Minimum (Left Control)    */
	0x29, 0xE7, /*   Usage Maximum (Right GUI)       */
	0x15, 0x00, /*   Logical Minimum (0)             */
	0x25, 0x01, /*   Logical Maximum (1)             */
	0x75, 0x01, /*   Report Size (1)                 */
	0x95, 0x08, /*   Report Count (8)                */
	0x81, 0x02, /*   Input (Data, Variable, Absolute): modifiers */
	0x95, 0x01, /*   Report Count (1)                */
	0x75, 0x08, /*   Report Size (8)                 */
	0x81, 0x01, /*   Input (Constant): reserved byte */
	0x95, 0x06, /*   Report Count (6)                */
	0x75, 0x08, /*   Report Size (8)                 */
	0x15, 0x00, /*   Logical Minimum (0)             */
	0x25, 0x65, /*   Logical Maximum (101)           */
	0x05, 0x07, /*   Usage Page (Keyboard/Keypad)    */
	0x19, 0x00, /*   Usage Minimum (0)               */
	0x29, 0x65, /*   Usage Maximum (101)             */
	0x81, 0x00, /*   Input (Data, Array): key codes  */
	0xC0,       /* End Collection                    */
};

/* Boot mouse report (buttons, X, Y) plus a wheel byte. */
static const unsigned char mouse_report_desc[] = {
	0x05, 0x01, /* Usage Page (Generic Desktop)      */
	0x09, 0x02, /* Usage (Mouse)                     */
	0xA1, 0x01, /* Collection (Application)          */
	0x09, 0x01, /*   Usage (Pointer)                 */
	0xA1, 0x00, /*   Collection (Physical)           */
	0x05, 0x09, /*     Usage Page (Button)           */
	0x19, 0x01, /*     Usage Minimum (1)             */
	0x29, 0x03, /*     Usage Maximum (3)             */
	0x15, 0x00, /*     Logical Minimum (0)           */
	0x25, 0x01, /*     Logical Maximum (1)           */
	0x95, 0x03, /*     Report Count (3)              */
	0x75, 0x01, /*     Report Size (1)               */
	0x81, 0x02, /*     Input (Data, Variable, Absolute): buttons */
	0x95, 0x01, /*     Report Count (1)              */
	0x75, 0x05, /*     Report Size (5)               */
	0x81, 0x01, /*     Input (Constant): padding     */
	0x05, 0x01, /*     Usage Page (Generic Desktop)  */
	0x09, 0x30, /*     Usage (X)                     */
	0x09, 0x31, /*     Usage (Y)                     */
	0x09, 0x38, /*     Usage (Wheel)                 */
	0x15, 0x81, /*     Logical Minimum (-127)        */
	0x25, 0x7F, /*     Logical Maximum (127)         */
	0x75, 0x08, /*     Report Size (8)               */
	0x95, 0x03, /*     Report Count (3)              */
	0x81, 0x06, /*     Input (Data, Variable, Relative): X, Y, wheel */
	0xC0,       /*   End Collection                  */
	0xC0,       /* End Collection                    */
};

/* HID class descriptors, placed right after each interface descriptor */
#define HID_DESC(report)                                         \
	{                                                            \
		9,           /* bLength */                               \
		DESC_HID,    /* bDescriptorType */                       \
		0x11, 0x01,  /* bcdHID 1.11 */                           \
		0,           /* bCountryCode: not localized */           \
		1,           /* bNumDescriptors */                       \
		DESC_REPORT, /* bDescriptorType of the report descriptor */ \
		sizeof(report) & 0xFF, sizeof(report) >> 8, /* wDescriptorLength */ \
	}

static const unsigned char kbd_hid_desc[9] __attribute__((aligned(4))) =
	HID_DESC(kbd_report_desc);
static const unsigned char mouse_hid_desc[9] __attribute__((aligned(4))) =
	HID_DESC(mouse_report_desc);

/* Per interface: descriptors the host asks for with GET_DESCRIPTOR */
static const struct {
	const unsigned char *hid;
	const unsigned char *report;
	int report_len;
} g_hid_if[NUM_INTERFACES] = {
	[IF_KEYBOARD] = { kbd_hid_desc, kbd_report_desc, sizeof(kbd_report_desc) },
	[IF_MOUSE] = { mouse_hid_desc, mouse_report_desc, sizeof(mouse_report_desc) },
};

static struct DeviceDescriptor devdesc_hi = {
	.bLength = 18,
	.bDescriptorType = 0x01,
	.bcdUSB = 0x200,
	.bDeviceClass = 0, /* class is defined per interface */
	.bDeviceSubClass = 0,
	.bDeviceProtocol = 0,
	.bMaxPacketSize = 64,
	.idVendor = USBHID_VID,
	.idProduct = USBHID_PID,
	.bcdDevice = 0x100,
	.iManufacturer = 0,
	.iProduct = 0,
	.iSerialNumber = 0,
	.bNumConfigurations = 1,
};

static struct DeviceDescriptor devdesc_full = {
	.bLength = 18,
	.bDescriptorType = 0x01,
	.bcdUSB = 0x110,
	.bDeviceClass = 0,
	.bDeviceSubClass = 0,
	.bDeviceProtocol = 0,
	.bMaxPacketSize = 64,
	.idVendor = USBHID_VID,
	.idProduct = USBHID_PID,
	.bcdDevice = 0x100,
	.iManufacturer = 0,
	.iProduct = 0,
	.iSerialNumber = 0,
	.bNumConfigurations = 1,
};

static struct ConfigDescriptor confdesc = {
	.bLength = 9,
	.bDescriptorType = 0x02,
	/* config + 2 x (interface + HID + endpoint) */
	.wTotalLength = 9 + NUM_INTERFACES * (9 + 9 + 7),
	.bNumInterfaces = NUM_INTERFACES,
	.bConfigurationValue = 1,
	.iConfiguration = 0,
	.bmAttributes = 0xC0, /* self powered */
	.bMaxPower = 0,
};

static struct InterfaceDescriptor interdesc[NUM_INTERFACES] = {
	[IF_KEYBOARD] = {
		.bLength = 9,
		.bDescriptorType = 0x04,
		.bInterfaceNumber = IF_KEYBOARD,
		.bAlternateSetting = 0,
		.bNumEndpoints = 1,
		.bInterfaceClass = 0x03,    /* HID */
		.bInterfaceSubClass = 0x01, /* boot interface */
		.bInterfaceProtocol = 0x01, /* keyboard */
		.iInterface = 0,
	},
	[IF_MOUSE] = {
		.bLength = 9,
		.bDescriptorType = 0x04,
		.bInterfaceNumber = IF_MOUSE,
		.bAlternateSetting = 0,
		.bNumEndpoints = 1,
		.bInterfaceClass = 0x03,    /* HID */
		.bInterfaceSubClass = 0x01, /* boot interface */
		.bInterfaceProtocol = 0x02, /* mouse */
		.iInterface = 0,
	},
};

/* Interrupt IN endpoints, one per interface (same order as interdesc).
 * bInterval is in frames (1 ms) at full speed and 2^(n-1) microframes at
 * high speed: 7 -> 64 * 125 us = 8 ms. */
static const unsigned char endp_addr[NUM_INTERFACES] = {
	[IF_KEYBOARD] = USBHID_EP_KEYBOARD,
	[IF_MOUSE] = USBHID_EP_MOUSE,
};
#define ENDP_MAX_PACKET    8
#define ENDP_INTERVAL_HI   7
#define ENDP_INTERVAL_FULL 8

/* String descriptor: "PSP HID" in UTF-16LE */
static struct StringDescriptor strdesc = {
	.bLength = 2 + 2 * 7,
	.bDescriptorType = 0x03,
	.bString = { 'P', 'S', 'P', ' ', 'H', 'I', 'D' },
};

/*
 * Descriptor tree handed to the bus driver. The structures follow libusb
 * 0.1: each USB descriptor is followed by pointers to its children and an
 * "extra" pointer/length pair for class descriptors sent after it.
 *
 * pspusbbus.h's struct UsbData only covers a single interface, and its
 * "UsbInterfaces { infp[2]; num; }" is misleading: the configuration points
 * to an ARRAY of interface entries, one per interface, and each entry lists
 * the alternate settings of that interface:
 *
 *   { InterfaceDescriptor *altsettings; unsigned cur_alt; unsigned num_alt; }
 *
 * Filling one entry with two interfaces makes the bus driver send the
 * second one as an alternate setting of interface 0. (Field names as in
 * esxgx/hidmouse's usb.h.)
 */
struct hid_endp_desc {
	unsigned char desc[8]; /* struct EndpointDescriptor (7 bytes) */
	const void *extra;
	int extralen;
}; /* 16 bytes */

struct hid_interface_desc {
	unsigned char desc[12]; /* struct InterfaceDescriptor (9 bytes) */
	struct hid_endp_desc *endp; /* bNumEndpoints entries */
	const void *extra;          /* here: the HID descriptor */
	int extralen;
}; /* 24 bytes */

struct hid_interface {
	struct hid_interface_desc *altsettings;
	unsigned int cur_alt;
	unsigned int num_alt;
};

struct hid_config_desc {
	unsigned char desc[12]; /* struct ConfigDescriptor (9 bytes) */
	struct hid_interface *interfaces; /* bNumInterfaces entries */
	const void *extra;
	int extralen;
};

/* What UsbDriver.confp / confp_hi point to */
struct hid_configuration {
	struct hid_config_desc *confdesc;
	struct hid_interface *interfaces;
	struct hid_interface_desc *interdesc; /* first interface descriptor */
	struct hid_endp_desc *endp;           /* first endpoint descriptor */
};

/* Index 0 is hi-speed, index 1 is full-speed. */
struct HidUsbData {
	unsigned char devdesc[20];
	struct hid_configuration config;
	struct hid_config_desc confdesc;
	struct hid_interface interfaces[NUM_INTERFACES];
	struct hid_interface_desc interdesc[NUM_INTERFACES];
	struct hid_endp_desc endp[NUM_INTERFACES] __attribute__((aligned(16)));
};

static struct HidUsbData usbdata[2] __attribute__((aligned(64)));

/* Endpoint 0 (control), 1 (keyboard interrupt IN), 2 (mouse interrupt IN) */
static struct UsbEndpoint g_endp[NUM_ENDP] = {
	{ EP_CTRL, 0, 0 },
	{ EP_KEYBOARD, 0, 0 },
	{ EP_MOUSE, 0, 0 },
};

static struct UsbInterface g_intp = { 0xFFFFFFFF, 0, NUM_INTERFACES };

/* ---------------------------------------------------------------------- */
/* State                                                                  */
/* ---------------------------------------------------------------------- */

static SceUID g_event = -1;
static SceUID g_thread = -1;

static struct UsbdDeviceReq g_ctrl_req;

/* Request buffers must be 64-byte aligned for the USB DMA. */
static unsigned char g_ctrl_buf[64] __attribute__((aligned(64)));
static unsigned char g_kbd_buf[64] __attribute__((aligned(64)));
static unsigned char g_mouse_buf[64] __attribute__((aligned(64)));

/*
 * One interrupt IN endpoint with at most one report in flight. The driver
 * thread queues a report with ep_submit() and, once the done bit is set in
 * the event flag, collects the result with ep_complete().
 */
struct report_ep {
	struct UsbdDeviceReq req;
	struct UsbEndpoint *endp;
	unsigned char *buf;
	unsigned int done_bit;  /* event flag bit set on completion */
	unsigned int ev_queued; /* debug log event types */
	unsigned int ev_done;
	unsigned int a, b;      /* report summary for the debug log */
	int busy;               /* a report is queued */
};

static struct report_ep g_kbd = {
	.endp = &g_endp[EP_KEYBOARD],
	.buf = g_kbd_buf,
	.done_bit = EV_KBD_DONE,
	.ev_queued = USBHID_EV_SEND_QUEUED,
	.ev_done = USBHID_EV_SEND,
};

static struct report_ep g_mouse = {
	.endp = &g_endp[EP_MOUSE],
	.buf = g_mouse_buf,
	.done_bit = EV_MOUSE_DONE,
	.ev_queued = USBHID_EV_MOUSE_QUEUED,
	.ev_done = USBHID_EV_MOUSE,
};

/*
 * Text waiting to be typed. Single producer (usbHidType, app thread), single
 * consumer (driver thread), free-running indices.
 */
#define QUEUE_SIZE 1024 /* power of two */
static unsigned char g_queue[QUEUE_SIZE];
static volatile unsigned int g_q_head; /* written by usbHidType */
static volatile unsigned int g_q_tail; /* written by the driver thread */
static volatile unsigned int g_keys;   /* key strokes sent since load */

/*
 * Mouse state set by usbHidMouse(): the buttons to report and movement not
 * yet sent. Both the app thread and the driver thread change it, so it is
 * updated with interrupts disabled.
 */
static volatile unsigned int g_mouse_buttons;
static volatile int g_mouse_dx, g_mouse_dy, g_mouse_wheel;

/*
 * Debug event log, read by the app with usbHidGetEvents(). Written from the
 * driver thread and from USB callbacks, so entries are added with
 * interrupts disabled. Keeps the last LOG_SIZE events.
 */
#define LOG_SIZE 32 /* power of two */
static struct UsbHidEvent g_log[LOG_SIZE];
static volatile unsigned int g_log_count;

static void log_event(unsigned int type, unsigned int a, unsigned int b, int c)
{
	unsigned int intr = sceKernelCpuSuspendIntr();
	struct UsbHidEvent *e = &g_log[g_log_count & (LOG_SIZE - 1)];

	e->seq = g_log_count;
	e->type = type;
	e->a = a;
	e->b = b;
	e->c = c;
	g_log_count++;
	sceKernelCpuResumeIntr(intr);
}

/* ---------------------------------------------------------------------- */
/* ASCII -> HID key code (US layout)                                      */
/* ---------------------------------------------------------------------- */

/* Returns the key code (0 if there is none) and sets *mod to the needed
 * modifier bits. */
static unsigned char ascii_to_key(unsigned char c, unsigned char *mod)
{
	/* Punctuation: unshifted char, shifted char, key code */
	static const char punct[][3] = {
		{ '-', '_', 0x2D }, { '=', '+', 0x2E }, { '[', '{', 0x2F },
		{ ']', '}', 0x30 }, { '\\', '|', 0x31 }, { ';', ':', 0x33 },
		{ '\'', '"', 0x34 }, { '`', '~', 0x35 }, { ',', '<', 0x36 },
		{ '.', '>', 0x37 }, { '/', '?', 0x38 },
	};
	static const char shifted_digits[] = ")!@#$%^&*("; /* 0..9 */
	unsigned int i;

	*mod = 0;

	if (c >= 'a' && c <= 'z')
		return 0x04 + (c - 'a');
	if (c >= 'A' && c <= 'Z') {
		*mod = KEY_MOD_LSHIFT;
		return 0x04 + (c - 'A');
	}
	if (c >= '1' && c <= '9')
		return 0x1E + (c - '1');
	if (c == '0')
		return 0x27;

	switch (c) {
	case '\n': return 0x28; /* Enter */
	case '\b': return 0x2A; /* Backspace */
	case '\t': return 0x2B; /* Tab */
	case ' ':  return 0x2C; /* Space */
	}

	for (i = 0; i < 10; i++) {
		if (c == (unsigned char)shifted_digits[i]) {
			*mod = KEY_MOD_LSHIFT;
			return i == 0 ? 0x27 : 0x1E + (i - 1);
		}
	}

	for (i = 0; i < sizeof(punct) / sizeof(punct[0]); i++) {
		if (c == (unsigned char)punct[i][0])
			return punct[i][2];
		if (c == (unsigned char)punct[i][1]) {
			*mod = KEY_MOD_LSHIFT;
			return punct[i][2];
		}
	}

	return 0;
}

/* ---------------------------------------------------------------------- */
/* USB driver callbacks                                                   */
/* ---------------------------------------------------------------------- */

static int ctrl_done(struct UsbdDeviceReq *req, int arg2, int arg3)
{
	log_event(USBHID_EV_CTRL_DONE, req->recvsize, 0, req->retcode);
	return 0;
}

/* Answer a control IN request with len bytes of data on endpoint 0. */
static int ctrl_send(const void *data, int len, int wlength)
{
	if (len > wlength)
		len = wlength;
	if (len > (int)sizeof(g_ctrl_buf))
		len = sizeof(g_ctrl_buf);

	memcpy(g_ctrl_buf, data, len);
	sceKernelDcacheWritebackRange(g_ctrl_buf, sizeof(g_ctrl_buf));

	memset(&g_ctrl_req, 0, sizeof(g_ctrl_req));
	g_ctrl_req.endp = &g_endp[EP_CTRL];
	g_ctrl_req.data = g_ctrl_buf;
	g_ctrl_req.size = len;
	g_ctrl_req.func = ctrl_done;

	return sceUsbbdReqSend(&g_ctrl_req) < 0 ? -1 : 0;
}

/*
 * Control requests on EP0 that the bus driver does not handle itself.
 * Only GET_DESCRIPTOR for the HID and report descriptors is supported; the
 * low byte of wIndex says which interface the host is asking about.
 * Everything else (SET_IDLE, GET_REPORT, ...) is rejected with a stall,
 * which operating systems accept for simple HID devices.
 */
static int handle_request(struct DeviceRequest *req)
{
	unsigned int intf = req->wIndex & 0xFF;

	if (req->bmRequestType == 0x81 && req->bRequest == REQ_GET_DESCRIPTOR &&
	    intf < NUM_INTERFACES) {
		switch (req->wValue >> 8) {
		case DESC_REPORT:
			return ctrl_send(g_hid_if[intf].report, g_hid_if[intf].report_len,
			                 req->wLength);
		case DESC_HID:
			return ctrl_send(g_hid_if[intf].hid, 9, req->wLength);
		}
	}

	return -1;
}

static int usb_request(int arg1, int arg2, struct DeviceRequest *req)
{
	int ret = handle_request(req);

	log_event(USBHID_EV_REQUEST,
	          req->bmRequestType | (req->bRequest << 8) | (req->wValue << 16),
	          req->wIndex | (req->wLength << 16), ret);
	return ret;
}

static int usb_func28(int arg1, int arg2, int arg3)
{
	return 0;
}

static int usb_attach(int speed, void *arg2, void *arg3)
{
	log_event(USBHID_EV_ATTACH, speed, 0, 0);
	sceKernelClearEventFlag(g_event, ~EV_DETACH);
	sceKernelSetEventFlag(g_event, EV_ATTACH);
	return 0;
}

static int usb_detach(int arg1, int arg2, int arg3)
{
	log_event(USBHID_EV_DETACH, 0, 0, 0);
	sceKernelClearEventFlag(g_event, ~EV_ATTACH);
	sceKernelSetEventFlag(g_event, EV_DETACH);
	return 0;
}

static int usb_start(int size, void *args)
{
	log_event(USBHID_EV_START, 0, 0, 0);
	return 0;
}

static int usb_stop(int size, void *args)
{
	log_event(USBHID_EV_STOP, 0, 0, 0);
	sceKernelClearEventFlag(g_event, ~EV_ATTACH);
	sceKernelSetEventFlag(g_event, EV_DETACH);
	return 0;
}

static struct UsbDriver g_driver = {
	.name = USBHID_DRIVER_NAME,
	.endpoints = NUM_ENDP,
	.endp = g_endp,
	.intp = &g_intp,
	/* devp_hi, confp_hi, devp and confp are filled in by setup_usbdata() */
	.str = &strdesc,
	.recvctl = usb_request,
	.func28 = usb_func28,
	.attach = usb_attach,
	.detach = usb_detach,
	.unk34 = 0,
	.start_func = usb_start,
	.stop_func = usb_stop,
	.link = NULL,
};

static void fill_usbdata(struct HidUsbData *d, const struct DeviceDescriptor *dev,
                         int interval)
{
	int i;

	memcpy(d->devdesc, dev, sizeof(*dev));

	d->config.confdesc = &d->confdesc;
	d->config.interfaces = d->interfaces;
	d->config.interdesc = &d->interdesc[0];
	d->config.endp = &d->endp[0];

	memcpy(d->confdesc.desc, &confdesc, sizeof(confdesc));
	d->confdesc.interfaces = d->interfaces;

	for (i = 0; i < NUM_INTERFACES; i++) {
		struct EndpointDescriptor endp = {
			.bLength = 7,
			.bDescriptorType = 0x05,
			.bEndpointAddress = endp_addr[i],
			.bmAttributes = 0x03, /* interrupt */
			.wMaxPacketSize = ENDP_MAX_PACKET,
			.bInterval = interval,
		};

		/* One interface entry per interface, each with a single
		 * alternate setting */
		d->interfaces[i].altsettings = &d->interdesc[i];
		d->interfaces[i].cur_alt = 0;
		d->interfaces[i].num_alt = 1;

		memcpy(d->interdesc[i].desc, &interdesc[i], sizeof(interdesc[i]));
		/* Each interface has one endpoint; they are stored in the same
		 * order as the interfaces. */
		d->interdesc[i].endp = &d->endp[i];
		/* Sent right after the interface descriptor: the HID descriptor */
		d->interdesc[i].extra = g_hid_if[i].hid;
		d->interdesc[i].extralen = 9;

		memcpy(d->endp[i].desc, &endp, sizeof(endp));
	}
}

static void setup_usbdata(void)
{
	memset(usbdata, 0, sizeof(usbdata));
	fill_usbdata(&usbdata[0], &devdesc_hi, ENDP_INTERVAL_HI);
	fill_usbdata(&usbdata[1], &devdesc_full, ENDP_INTERVAL_FULL);

	g_driver.devp_hi = usbdata[0].devdesc;
	g_driver.confp_hi = &usbdata[0].config;
	g_driver.devp = usbdata[1].devdesc;
	g_driver.confp = &usbdata[1].config;
}

/* ---------------------------------------------------------------------- */
/* Reports                                                                */
/* ---------------------------------------------------------------------- */

static int report_done(struct UsbdDeviceReq *req, int arg2, int arg3)
{
	struct report_ep *ep = req->arg;

	sceKernelSetEventFlag(g_event, ep->done_bit);
	return 0;
}

/* Queue the first len bytes of ep->buf. a and b describe the report in the
 * event log. Returns 0 or < 0 on error. */
static int ep_submit(struct report_ep *ep, int len, unsigned int a, unsigned int b)
{
	int ret;

	sceKernelDcacheWritebackRange(ep->buf, 64);

	memset(&ep->req, 0, sizeof(ep->req));
	ep->req.endp = ep->endp;
	ep->req.data = ep->buf;
	ep->req.size = len;
	ep->req.func = report_done;
	ep->req.arg = ep;
	ep->a = a;
	ep->b = b;

	ret = sceUsbbdReqSend(&ep->req);
	if (ret < 0) {
		log_event(ep->ev_done, a, b, ret);
		return ret;
	}
	log_event(ep->ev_queued, a, b, 0);
	ep->busy = 1;
	return 0;
}

/* The host has fetched the report (or the request failed).
 * Returns 0 or < 0 on error. */
static int ep_complete(struct report_ep *ep)
{
	ep->busy = 0;
	log_event(ep->ev_done, ep->a, ep->b, ep->req.retcode);
	return ep->req.retcode == 0 ? 0 : -1;
}

/* Queue one keyboard report with a single key code (0 = all keys up). */
static int kbd_submit(unsigned char mod, unsigned char key)
{
	memset(g_kbd_buf, 0, KEYBOARD_REPORT_LEN);
	g_kbd_buf[0] = mod;
	g_kbd_buf[2] = key;

	return ep_submit(&g_kbd, KEYBOARD_REPORT_LEN, mod, key);
}

static int clamp_move(int v)
{
	return v > 127 ? 127 : v < -127 ? -127 : v;
}

/* Does the mouse state differ from what was last sent? */
static int mouse_pending(unsigned int sent_buttons)
{
	return g_mouse_buttons != sent_buttons ||
	       g_mouse_dx != 0 || g_mouse_dy != 0 || g_mouse_wheel != 0;
}

/*
 * Queue one mouse report with the current buttons and up to +-127 of the
 * pending movement per axis (the rest goes in the next report).
 * *sent_buttons is set to the buttons in the report.
 * Returns 0 or < 0 on error.
 */
static int mouse_submit(unsigned int *sent_buttons)
{
	unsigned int intr, buttons;
	int dx, dy, wheel;

	intr = sceKernelCpuSuspendIntr();
	buttons = g_mouse_buttons;
	dx = clamp_move(g_mouse_dx);
	dy = clamp_move(g_mouse_dy);
	wheel = clamp_move(g_mouse_wheel);
	g_mouse_dx -= dx;
	g_mouse_dy -= dy;
	g_mouse_wheel -= wheel;
	sceKernelCpuResumeIntr(intr);

	g_mouse_buf[0] = buttons;
	g_mouse_buf[1] = (unsigned char)dx;
	g_mouse_buf[2] = (unsigned char)dy;
	g_mouse_buf[3] = (unsigned char)wheel;

	*sent_buttons = buttons;
	return ep_submit(&g_mouse, MOUSE_REPORT_LEN, buttons,
	                 (dx & 0xFF) | (dy & 0xFF) << 8 | (wheel & 0xFF) << 16);
}

/*
 * Serve both endpoints while the device is configured. Each endpoint has
 * at most one report in flight; when one finishes, the next one for that
 * endpoint is queued. Returns when the device is detached, the module is
 * stopping or a request fails.
 *
 * Typing a character takes two keyboard reports: key down, then all keys
 * up. need_release says the next keyboard report is the "all keys up" one;
 * typing says that report finishes the character at g_q_tail.
 */
static void serve(void)
{
	const unsigned int wake = EV_TEXT | EV_MOUSE | EV_KBD_DONE | EV_MOUSE_DONE;
	unsigned int mouse_sent = 0; /* buttons in the last mouse report */
	int need_release = 1;        /* start with all keys released */
	int typing = 0;

	for (;;) {
		u32 result = 0;

		/* Keyboard: next report, if the endpoint is free */
		if (!g_kbd.busy) {
			if (need_release) {
				if (kbd_submit(0, 0) < 0)
					return;
			} else {
				/* Skip characters without a key code */
				while (g_q_tail != g_q_head) {
					unsigned char mod;
					unsigned char key =
						ascii_to_key(g_queue[g_q_tail & (QUEUE_SIZE - 1)], &mod);

					if (key != 0) {
						if (kbd_submit(mod, key) < 0)
							return;
						typing = 1;
						break;
					}
					g_q_tail++;
				}
			}
		}

		/* Mouse: next report, if the endpoint is free and anything changed */
		if (!g_mouse.busy && mouse_pending(mouse_sent)) {
			if (mouse_submit(&mouse_sent) < 0)
				return;
		}

		if (sceKernelWaitEventFlag(g_event, wake | EV_DETACH | EV_QUIT,
		                           PSP_EVENT_WAITOR, &result, NULL) < 0)
			return;
		if (result & (EV_DETACH | EV_QUIT))
			return;
		sceKernelClearEventFlag(g_event, ~(result & wake));

		if ((result & EV_KBD_DONE) && g_kbd.busy) {
			if (ep_complete(&g_kbd) < 0)
				return;
			if (!need_release) {
				need_release = 1; /* key down sent, release next */
			} else {
				need_release = 0;
				if (typing) {
					typing = 0;
					g_q_tail++;
					g_keys++;
				}
			}
		}

		if ((result & EV_MOUSE_DONE) && g_mouse.busy) {
			if (ep_complete(&g_mouse) < 0)
				return;
		}
	}
}

static int hid_thread(SceSize args, void *argp)
{
	for (;;) {
		u32 result = 0;
		unsigned int intr;

		/* Wait for the host to configure the device */
		if (sceKernelWaitEventFlag(g_event, EV_ATTACH | EV_QUIT,
		                           PSP_EVENT_WAITOR, &result, NULL) < 0)
			break;
		if (result & EV_QUIT)
			break;

		/* Drop text and movement queued while nobody was listening, and
		 * completions of requests cancelled at the last detach */
		g_q_tail = g_q_head;
		intr = sceKernelCpuSuspendIntr();
		g_mouse_dx = g_mouse_dy = g_mouse_wheel = 0;
		sceKernelCpuResumeIntr(intr);
		g_kbd.busy = g_mouse.busy = 0;
		sceKernelClearEventFlag(g_event, ~(EV_KBD_DONE | EV_MOUSE_DONE));

		serve();

		sceUsbbdReqCancelAll(&g_endp[EP_KEYBOARD]);
		sceUsbbdReqCancelAll(&g_endp[EP_MOUSE]);

		/* If the error happened while still attached, don't spin */
		sceKernelDelayThread(100 * 1000);
	}

	return 0;
}

/* ---------------------------------------------------------------------- */
/* Functions exported to user mode (see exports.exp, usbhid_api.h)        */
/* ---------------------------------------------------------------------- */

int usbHidType(const char *text, int len)
{
	unsigned int addr = (unsigned int)text;
	unsigned int head, space, i, k1;
	int ret;

	/* Called from user mode: only allow user-space buffers */
	if (len <= 0)
		return 0;
	if (addr >= 0x80000000 || addr + (unsigned int)len > 0x80000000 ||
	    addr + (unsigned int)len < addr)
		return -1;

	head = g_q_head;
	space = QUEUE_SIZE - (head - g_q_tail);
	if ((unsigned int)len > space)
		len = space;
	for (i = 0; i < (unsigned int)len; i++)
		g_queue[(head + i) & (QUEUE_SIZE - 1)] = text[i];
	g_q_head = head + len;

	/*
	 * Called through a syscall, k1 still marks the caller as user mode, and
	 * kernel functions then refuse objects the user does not own, such as
	 * our kernel event flag. Clear k1 for the call (the buffer was already
	 * checked above) and restore it before returning to user mode.
	 */
	k1 = pspSdkSetK1(0);
	ret = sceKernelSetEventFlag(g_event, EV_TEXT);
	pspSdkSetK1(k1);

	log_event(USBHID_EV_TYPE, len, g_q_head - g_q_tail, ret);
	return len;
}

int usbHidMouse(unsigned int buttons, int dx, int dy, int wheel)
{
	unsigned int intr, k1;
	int ret;

	intr = sceKernelCpuSuspendIntr();
	g_mouse_buttons = buttons & (USBHID_MOUSE_LEFT | USBHID_MOUSE_RIGHT |
	                             USBHID_MOUSE_MIDDLE);
	g_mouse_dx += dx;
	g_mouse_dy += dy;
	g_mouse_wheel += wheel;
	sceKernelCpuResumeIntr(intr);

	/* Clear k1 for the kernel call, see usbHidType() */
	k1 = pspSdkSetK1(0);
	ret = sceKernelSetEventFlag(g_event, EV_MOUSE);
	pspSdkSetK1(k1);

	return ret;
}

unsigned int usbHidGetKeyCount(void)
{
	return g_keys;
}

int usbHidGetEvents(struct UsbHidEvent *out, int max, unsigned int from)
{
	unsigned int addr = (unsigned int)out;
	unsigned int count, size, intr;
	int n = 0;

	/* Called from user mode: only allow user-space buffers */
	if (max <= 0 || max > LOG_SIZE)
		return max <= 0 ? 0 : -1;
	size = (unsigned int)max * sizeof(*out);
	if (addr >= 0x80000000 || addr + size > 0x80000000 || addr + size < addr)
		return -1;

	intr = sceKernelCpuSuspendIntr();
	count = g_log_count;
	if (count - from > LOG_SIZE)
		from = count - LOG_SIZE; /* older events were overwritten */
	while (from != count && n < max) {
		out[n++] = g_log[from & (LOG_SIZE - 1)];
		from++;
	}
	sceKernelCpuResumeIntr(intr);

	return n;
}

/* ---------------------------------------------------------------------- */
/* Module entry points                                                    */
/* ---------------------------------------------------------------------- */

int module_start(SceSize args, void *argp)
{
	int ret;

	setup_usbdata();

	g_event = sceKernelCreateEventFlag("USBHidEvent", 0, 0, NULL);
	if (g_event < 0)
		return g_event;

	ret = sceUsbbdRegister(&g_driver);
	if (ret < 0) {
		sceKernelDeleteEventFlag(g_event);
		return ret;
	}

	g_thread = sceKernelCreateThread("USBHidThread", hid_thread, 0x20, 0x2000, 0, NULL);
	if (g_thread < 0) {
		sceUsbbdUnregister(&g_driver);
		sceKernelDeleteEventFlag(g_event);
		return g_thread;
	}
	sceKernelStartThread(g_thread, 0, NULL);

	return 0;
}

int module_stop(SceSize args, void *argp)
{
	SceUInt timeout = 1000 * 1000;

	sceKernelSetEventFlag(g_event, EV_QUIT);
	sceUsbbdReqCancelAll(&g_endp[EP_KEYBOARD]);
	sceUsbbdReqCancelAll(&g_endp[EP_MOUSE]);

	if (g_thread >= 0) {
		if (sceKernelWaitThreadEnd(g_thread, &timeout) < 0)
			sceKernelTerminateThread(g_thread);
		sceKernelDeleteThread(g_thread);
	}

	sceUsbbdUnregister(&g_driver);
	sceKernelDeleteEventFlag(g_event);

	return 0;
}
