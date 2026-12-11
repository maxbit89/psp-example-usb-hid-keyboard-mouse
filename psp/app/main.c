/*
 * USB HID Keyboard - user-mode front end.
 *
 * Loads usbhid_driver.prx (from the same folder as the EBOOT), starts the
 * PSP USB bus driver plus the HID driver, activates USB and shows the
 * connection state. Pressing CROSS (X) types "hello" on the connected PC:
 * the app queues the text with usbHidType() and the kernel module sends it
 * as keyboard reports. CIRCLE is the right mouse button (usbHidMouse()).
 *
 * START (or HOME -> Exit) quits.
 */

#include <pspctrl.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspusb.h>
#include <stdio.h>
#include <string.h>

#include "usbhid.h"
#include "usbhid_api.h"

PSP_MODULE_INFO("usbhid", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);

#define printf pspDebugScreenPrintf

#define DRIVER_PRX "usbhid_driver.prx"

/* Text typed when CROSS is pressed */
#define CROSS_TEXT "hello"

/* Screen layout (debug font: 60 x 34 characters) */
#define COLS        60
#define ROW_MSG     2   /* startup messages / errors */
#define ROW_STATE   4   /* cable, connection, key count */
#define ROW_LOGHDR  8   /* debug event log */
#define LOG_TOP     9
#define LOG_ROWS    23
#define ROW_HELP    33

#define COLOR_TEXT  0xFFFFFFFF
#define COLOR_DIM   0xFF909090
#define COLOR_ERROR 0xFF4040FF /* ABGR: red */

static volatile int g_exit_requested = 0;

static int exit_callback(int arg1, int arg2, void *common)
{
	g_exit_requested = 1;
	return 0;
}

static int callback_thread(SceSize args, void *argp)
{
	int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, NULL);
	sceKernelRegisterExitCallback(cbid);
	sceKernelSleepThreadCB();
	return 0;
}

static void setup_callbacks(void)
{
	int thid = sceKernelCreateThread("update_thread", callback_thread, 0x11, 0xFA0, 0, NULL);
	if (thid >= 0)
		sceKernelStartThread(thid, 0, NULL);
}

/* Build "<directory of argv0>/usbhid_driver.prx" */
static void driver_path(char *out, size_t size, const char *argv0)
{
	const char *slash = argv0 ? strrchr(argv0, '/') : NULL;

	if (slash) {
		snprintf(out, size, "%.*s/%s", (int)(slash - argv0), argv0, DRIVER_PRX);
	} else {
		snprintf(out, size, "ms0:/PSP/GAME/USBHID/%s", DRIVER_PRX);
	}
}

static void draw_state(int state, unsigned int keys)
{
	pspDebugScreenSetXY(0, ROW_STATE);
	printf("Cable:      %-16s\n",
	       (state & PSP_USB_CABLE_CONNECTED) ? "connected" : "disconnected");
	printf("Connection: %-16s\n",
	       (state & PSP_USB_CONNECTION_ESTABLISHED) ? "established" : "not established");
	printf("Keys sent:  %u      \n", keys);
}

/* ---------------------------------------------------------------------- */
/* Debug event log (scrolling, newest at the bottom)                      */
/* ---------------------------------------------------------------------- */

static char g_log_lines[LOG_ROWS][COLS + 1];
static unsigned int g_log_next; /* sequence number of the next event to fetch */

static void format_event(char *out, size_t size, const struct UsbHidEvent *e)
{
	switch (e->type) {
	case USBHID_EV_START:
		snprintf(out, size, "%3u start", e->seq);
		break;
	case USBHID_EV_STOP:
		snprintf(out, size, "%3u stop", e->seq);
		break;
	case USBHID_EV_ATTACH:
		snprintf(out, size, "%3u attach speed=%u", e->seq, e->a);
		break;
	case USBHID_EV_DETACH:
		snprintf(out, size, "%3u detach", e->seq);
		break;
	case USBHID_EV_REQUEST:
		/* type req value index len -> our answer */
		snprintf(out, size, "%3u req %02X %02X val=%04X idx=%04X len=%u ret=%d",
		         e->seq, e->a & 0xFF, (e->a >> 8) & 0xFF, e->a >> 16,
		         e->b & 0xFFFF, e->b >> 16, e->c);
		break;
	case USBHID_EV_CTRL_DONE:
		snprintf(out, size, "%3u ep0 reply done sent=%u rc=%d", e->seq, e->a, e->c);
		break;
	case USBHID_EV_SEND_QUEUED:
		snprintf(out, size, "%3u report queued mod=%02X key=%02X", e->seq, e->a, e->b);
		break;
	case USBHID_EV_SEND:
		snprintf(out, size, "%3u report done mod=%02X key=%02X rc=%d",
		         e->seq, e->a, e->b, e->c);
		break;
	case USBHID_EV_TYPE:
		snprintf(out, size, "%3u type len=%u waiting=%u wake=%d", e->seq, e->a, e->b, e->c);
		break;
	case USBHID_EV_MOUSE_QUEUED:
		snprintf(out, size, "%3u mouse queued btn=%X x=%d y=%d wheel=%d", e->seq, e->a,
		         (signed char)e->b, (signed char)(e->b >> 8), (signed char)(e->b >> 16));
		break;
	case USBHID_EV_MOUSE:
		snprintf(out, size, "%3u mouse done btn=%X x=%d y=%d wheel=%d rc=%d", e->seq, e->a,
		         (signed char)e->b, (signed char)(e->b >> 8), (signed char)(e->b >> 16),
		         e->c);
		break;
	default:
		snprintf(out, size, "%3u event %u %08X %08X %d", e->seq, e->type, e->a, e->b, e->c);
		break;
	}
}

/* Fetch new events; returns 1 if the view changed. */
static int log_update(void)
{
	struct UsbHidEvent ev[8];
	int n, i, changed = 0;

	while ((n = usbHidGetEvents(ev, 8, g_log_next)) > 0) {
		for (i = 0; i < n; i++) {
			memmove(g_log_lines[0], g_log_lines[1], (LOG_ROWS - 1) * sizeof(g_log_lines[0]));
			format_event(g_log_lines[LOG_ROWS - 1], sizeof(g_log_lines[0]), &ev[i]);
			g_log_next = ev[i].seq + 1;
		}
		changed = 1;
	}
	return changed;
}

static void log_draw(void)
{
	int r;

	for (r = 0; r < LOG_ROWS; r++) {
		pspDebugScreenSetXY(0, LOG_TOP + r);
		printf("%-*s", COLS, g_log_lines[r]);
	}
}

static void draw_static(void)
{
	pspDebugScreenSetXY(0, 0);
	printf("PSP USB HID Keyboard             device %04X:%04X\n", USBHID_VID, USBHID_PID);
	printf("============================================================");

	pspDebugScreenSetXY(0, ROW_LOGHDR);
	printf("USB events:");

	pspDebugScreenSetTextColor(COLOR_DIM);
	pspDebugScreenSetXY(0, ROW_HELP);
	printf("CROSS: type \"" CROSS_TEXT "\"   CIRCLE: right click   START: exit");
	pspDebugScreenSetTextColor(COLOR_TEXT);
}

static void show_error(const char *what, int code)
{
	pspDebugScreenSetXY(0, ROW_MSG);
	pspDebugScreenSetTextColor(COLOR_ERROR);
	printf("Error: %s (0x%08X)", what, code);
	pspDebugScreenSetTextColor(COLOR_TEXT);
}

static void wait_for_start(void)
{
	SceCtrlData pad;

	pspDebugScreenSetXY(0, ROW_MSG + 1);
	printf("Press START to exit.");
	while (!g_exit_requested) {
		sceCtrlReadBufferPositive(&pad, 1);
		if (pad.Buttons & PSP_CTRL_START)
			break;
	}
}

int main(int argc, char *argv[])
{
	char path[256];
	SceUID mod;
	int ret;
	int bus_started = 0, drv_started = 0, activated = 0;

	pspDebugScreenInit();
	setup_callbacks();
	sceCtrlSetSamplingCycle(0);
	sceCtrlSetSamplingMode(PSP_CTRL_MODE_DIGITAL);

	draw_static();

	driver_path(path, sizeof(path), argc > 0 ? argv[0] : NULL);
	mod = pspSdkLoadStartModule(path, PSP_MEMORY_PARTITION_KERNEL);
	if (mod < 0) {
		show_error("could not load " DRIVER_PRX, mod);
		pspDebugScreenSetXY(0, ROW_MSG + 2);
		printf("A custom firmware is required to load kernel modules.");
		wait_for_start();
		sceKernelExitGame();
		return 0;
	}

	ret = sceUsbStart(PSP_USBBUS_DRIVERNAME, 0, NULL);
	if (ret < 0) {
		show_error("sceUsbStart(bus) failed", ret);
		goto out;
	}
	bus_started = 1;

	ret = sceUsbStart(USBHID_DRIVER_NAME, 0, NULL);
	if (ret < 0) {
		show_error("sceUsbStart(hid) failed", ret);
		goto out;
	}
	drv_started = 1;

	ret = sceUsbActivate(USBHID_PID);
	if (ret < 0) {
		show_error("sceUsbActivate failed", ret);
		goto out;
	}
	activated = 1;

	pspDebugScreenSetXY(0, ROW_MSG);
	printf("USB active. Connect the cable and press CROSS.");

	{
		int last_state = -1;
		unsigned int last_keys = (unsigned int)-1;
		unsigned int last_buttons = 0;

		while (!g_exit_requested) {
			SceCtrlData pad;
			int state = sceUsbGetState();
			unsigned int keys = usbHidGetKeyCount();

			if (state != last_state || keys != last_keys) {
				draw_state(state, keys);
				last_state = state;
				last_keys = keys;
			}
			if (log_update())
				log_draw();

			sceCtrlReadBufferPositive(&pad, 1);
			if (pad.Buttons & PSP_CTRL_START)
				break;
			/* Type on the press edge only, not while the button is held */
			if ((pad.Buttons & ~last_buttons) & PSP_CTRL_CROSS)
				usbHidType(CROSS_TEXT, sizeof(CROSS_TEXT) - 1);
			/* CIRCLE is the right mouse button: pressed while held, so
			 * holding it and releasing it behave like a real mouse */
			if ((pad.Buttons ^ last_buttons) & PSP_CTRL_CIRCLE)
				usbHidMouse((pad.Buttons & PSP_CTRL_CIRCLE) ? USBHID_MOUSE_RIGHT : 0, 0, 0, 0);
			last_buttons = pad.Buttons;

			sceDisplayWaitVblankStart();
		}
	}

	pspDebugScreenSetXY(0, ROW_MSG);
	printf("%-*s", COLS, "Shutting down...");

out:
	if (activated)
		sceUsbDeactivate(USBHID_PID);
	if (drv_started)
		sceUsbStop(USBHID_DRIVER_NAME, 0, NULL);
	if (bus_started)
		sceUsbStop(PSP_USBBUS_DRIVERNAME, 0, NULL);

	sceKernelStopModule(mod, 0, NULL, NULL, NULL);
	sceKernelUnloadModule(mod);

	if (ret < 0)
		wait_for_start();

	sceKernelExitGame();
	return 0;
}
