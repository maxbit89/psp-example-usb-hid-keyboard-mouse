# PSP USB HID Keyboard

With this app running, the PSP shows up on the PC as a standard USB
keyboard and mouse. Press **CROSS (X)** on the PSP and it types `hello` on
the PC. Press **CIRCLE (O)** for a right click (the button stays down while
CIRCLE is held). You don't need any software on the PC: the operating
system's built-in HID driver handles it (Linux, Windows and macOS all have
one).

```
 PSP                                         PC
 ┌──────────────────────┐ interrupt IN 0x81 ┌──────────────────────┐
 │ usbhid_driver.prx    │──────────────────▶│ OS HID driver:       │
 │ (kernel USB driver)  │ keyboard reports  │ focused window gets  │
 │ EBOOT.PBP loads it   │                   │ "hello"              │
 │                      │ interrupt IN 0x82 │                      │
 │                      │──────────────────▶│ right click          │
 │                      │   mouse reports   │                      │
 └──────────────────────┘                   └──────────────────────┘
```

## Project layout

```
common/usbhid.h           USB IDs, endpoint, driver name
psp/driver/               usbhid_driver.prx: kernel module, registers the USB
                          driver with sceUsbbdRegister, answers the HID
                          descriptor requests and sends the key reports
psp/driver/exports.exp    functions the PRX exports to user mode
psp/driver/usbhid_api.h   their prototypes (usbHidType, usbHidMouse, usbHidGetKeyCount,
                          usbHidGetEvents) and the debug event codes
psp/app/                  EBOOT.PBP: user-mode app, loads the PRX, starts and
                          activates USB, shows the state, CROSS types "hello",
                          CIRCLE right-clicks
Makefile                  top level: `make`, `make clean`
```

### Why there is a separate kernel module

Only kernel code can use the `sceUsbbd*` API that defines a custom USB
device. The EBOOT runs in user mode, so it loads `usbhid_driver.prx` into
the kernel partition and then calls `sceUsbStart("USBBusDriver")`,
`sceUsbStart("USBHidDriver")` and `sceUsbActivate(pid)`. Loading a kernel
module from an EBOOT needs **custom firmware**.

### How a key press reaches the PC

The PRX exports a small `USBHid` library to user mode (`exports.exp`,
attribute `0x4001`). When CROSS is pressed, the app calls
`usbHidType("hello", 5)`, which puts the text into a 1 KiB queue in the
driver. The driver thread converts each character to a HID key code using
the US layout. It then sends a "key down" report followed by an "all keys
released" report on the interrupt endpoint. Each report waits until the
host has polled it, which takes about 8 ms.

### Calling kernel functions from an exported function

When the app calls `usbHidType()` through a syscall, the `k1` register
still marks the caller as user mode. Kernel functions check `k1` and
refuse objects the caller doesn't own. The driver's event flag was created
in kernel mode, so `sceKernelSetEventFlag()` fails without clearing `k1`,
and the driver thread is never woken. The exported function therefore
checks the user pointer itself, then wraps the kernel call in
`k1 = pspSdkSetK1(0); ... pspSdkSetK1(k1);`.

### USB event log

The driver records the last 32 USB events. The app fetches them with
`usbHidGetEvents()` and lists them under "USB events:" on the screen.
A normal session looks like this:

```
  0 start                                       bus driver started us
  1 attach speed=1                              host set the configuration
  2 report queued mod=00 key=00                 initial "all keys up" report
  3 req 21 0A val=0000 idx=0000 len=0 ret=-1    SET_IDLE, stalled on purpose
  4 req 81 06 val=2200 idx=0000 len=45 ret=0    GET_DESCRIPTOR(Report)
  5 ep0 reply done sent=45 rc=0                 report descriptor delivered
  6 report done mod=00 key=00 rc=0              host polls the endpoint
  7 type len=5 waiting=5 wake=0                 CROSS pressed
  8 report queued mod=00 key=0B                 'h' down
  9 report done mod=00 key=0B rc=0
 ...
```

`req` lines show `bmRequestType bRequest wValue wIndex wLength` of each
control request the bus driver passes on, along with the driver's answer
(`0` = handled, `-1` = stall).

## USB device

| Field          | Value                                                  |
|----------------|--------------------------------------------------------|
| VID:PID        | `054c:01e8` (the PSP always reports Sony's VID; the PID is the one passed to `sceUsbActivate`) |
| Interface 0    | keyboard: class 0x03 (HID), subclass 1 (boot), protocol 1 (keyboard) |
| EP 0x81        | interrupt IN, 8 bytes, polled every 8 ms: standard boot keyboard report (modifiers, reserved, 6 key codes; no LED output report) |
| Interface 1    | mouse: class 0x03 (HID), subclass 1 (boot), protocol 2 (mouse) |
| EP 0x82        | interrupt IN, 4 bytes, polled every 8 ms: buttons (left/right/middle), X, Y, wheel (relative, -127..127) |

The keyboard and the mouse are separate interfaces, each with its own
endpoint, so the host sees two ordinary boot devices. That also works with
BIOS / UEFI firmware, which only understands boot keyboards and mice. A
boot host reads only the first three mouse bytes and ignores the wheel.
The driver serves the two endpoints independently: if a host only polls
one of them, the other one keeps working.

**More than one interface with sceUsbbd.** `struct UsbData` in
`pspusbbus.h` covers a single interface, and its `UsbInterfaces { infp[2];
num; }` is misleading. The descriptor tree follows libusb 0.1: the
configuration points to an *array* of interface entries, one per
interface, and each entry lists that interface's alternate settings:

```c
struct { InterfaceDescriptor *altsettings; unsigned cur_alt; unsigned num_alt; };
```

The driver therefore defines its own `struct HidUsbData` with one entry per
interface (`{&interface_desc[i], 0, 1}`). Filling a single entry with
`{&if0, &if1, 2}`, as the SDK names suggest, makes the bus driver send the
second interface as an alternate setting of interface 0. In that case it
read the zero padding after the first descriptor, and Linux reported
"invalid descriptor of length 0". The field names come from
[esxgx/hidmouse](https://github.com/esxgx/hidmouse/blob/master/prx/usb.h).

The app sets the mouse state with `usbHidMouse(buttons, dx, dy, wheel)`.
Buttons stay pressed until a later call clears them. Movement is added up
and sent in steps of at most ±127. The app currently uses only the right
button. Pointer movement, for example from the analog stick, can be added
in the app alone, without changing the driver.

Two parts of a HID device need extra handling:

- **HID descriptor (type 0x21).** It has to follow each interface
  descriptor in the configuration descriptor. The bus driver's interface
  structure has an `extra` pointer/length pair after the endpoint pointer
  (inside `pad[]` of `struct InterDesc`), and the driver puts the HID
  descriptor there.
- **Report descriptor (type 0x22).** The host requests it with a
  `GET_DESCRIPTOR` addressed to the interface (`wIndex` = interface
  number). The driver's `recvctl` callback answers this request on endpoint
  0 with the keyboard or mouse descriptor. It stalls all other class
  requests (`SET_IDLE`, `SET_PROTOCOL`, `GET_REPORT`, ...). Operating
  systems accept that; some UEFI firmware may not, see below.

Characters are mapped using the **US layout**. If the PC uses a different
keyboard layout, the PC reinterprets the key codes. `hello` comes out the
same on QWERTY and QWERTZ, but on QWERTZ `y` and `z` swap and most
punctuation comes out different.

## Building (in the Dev Container)

```sh
make
```

This builds both parts and copies them to `build/USBHID/`:

- `EBOOT.PBP`
- `usbhid_driver.prx`

## Running

1. Copy the `build/USBHID` folder to the memory stick as
   `ms0:/PSP/GAME/USBHID/`. The EBOOT and the PRX must be in the same folder.
2. Start **USB HID Keyboard** from the PSP Game menu and connect the USB
   cable. The screen shows the cable and connection state. On Linux,
   `lsusb` lists `054c:01e8` and `dmesg` shows a new HID keyboard and mouse.
3. Focus a text field on the PC and press **CROSS**. `hello` appears and
   the "Keys sent" counter on the PSP goes up by 5. Press **CIRCLE** with
   the pointer over something: a context menu opens on the PC.
4. Press **START** on the PSP (or HOME → Exit) to quit. The app shuts USB
   down and unloads the driver.

## Troubleshooting

Start with the event log on the PSP screen (see above): it shows how far
the connection got. On Linux, also watch `dmesg -w` while plugging in, and
read raw reports with `sudo cat /dev/hidrawN | xxd`. `dmesg` shows which
`hidrawN` belongs to the PSP.

- `type ... wake=` other than 0, followed by no `report queued`: the
  driver thread was not woken (see the k1 section above).
- `report queued` without `report done`: the host is not polling the
  interrupt endpoint, which usually means it did not accept the device as
  a keyboard. Check `dmesg`.

- `can't add hid device` / `couldn't find a HID descriptor`: the bus driver
  did not send the `extra` HID descriptor in the configuration descriptor.
  Check with `lsusb -v -d 054c:01e8`.
- `usb_submit_urb(ctrl) failed` or a timeout on the report descriptor: the
  `GET_DESCRIPTOR(Report)` request did not reach `recvctl`, or was not
  answered.
- Only one of keyboard / mouse appears, or the configuration is rejected:
  check whether `lsusb -v -d 054c:01e8` lists both interfaces, each with
  its HID descriptor and endpoint. The event log should show one
  `GET_DESCRIPTOR(Report)` per interface (`idx=0000` and `idx=0001`).
- Keyboard not working in a UEFI menu: the firmware may insist on an
  answer to `SET_PROTOCOL` / `SET_IDLE`, which the driver stalls for now.
  The event log (`req 21 0B` = SET_PROTOCOL, `req 21 0A` = SET_IDLE) shows
  whether the firmware sent them.
