# Plan: add USB mass storage next to keyboard + mouse

This is a handoff note for the next work session. Read it together with
`README.md` (how the current driver works) before changing code.

## Goal

The PSP should be **one USB device with three functions at once**:
keyboard, mouse and mass storage. This makes it a bootstrap device for
automated OS installation and provisioning. The storage holds the
installer or the provisioning files, and the keyboard and mouse drive
firmware menus and installers. Everything should also work before an OS
runs (BIOS/UEFI), which is why keyboard and mouse are boot-protocol
devices.

The project is meant to go upstream into the **pspsdk as an advanced
sample**. Keep the code readable and commented, and document the
undocumented sceUsbbd details found along the way.

**Alternative route (fallback, not preferred):** switch the PSP's USB
mode at runtime between this driver (keyboard + mouse) and Sony's
built-in USB storage (the one the XMB/VSH uses to expose memory stick
partitions). That avoids writing a storage driver, but the PC sees the
device disconnect and reconnect, which complicates provisioning. Only
fall back to it if the combined device turns out to be impossible, for
example because there are too few endpoints (see step 1).

## Current state (verified on hardware)

- The keyboard (interface 0, EP 0x81) and mouse (interface 1, EP 0x82)
  work as two separate HID boot interfaces. CROSS types `hello` and
  CIRCLE right-clicks (held while CIRCLE is held). Tested on Linux.
- Exported API (`psp/driver/usbhid_api.h`): `usbHidType`, `usbHidMouse`,
  `usbHidGetKeyCount`, `usbHidGetEvents` (debug event log, shown on the
  PSP screen).
- The driver thread serves each endpoint independently (one request in
  flight per endpoint, completion through event flag bits), so a host
  that doesn't poll one endpoint can't block the other.
- The PC enumerated the PSP as **full speed** (`new full-speed USB
  device ... using xhci`, behind a hub, port `5-1.1`). It is unclear
  whether the PSP or the hub caused that. It matters for storage
  throughput.
- Class requests (`SET_IDLE`, `SET_PROTOCOL`, `GET_REPORT`, ...) are
  still **stalled**. Linux accepts that. UEFI behaviour is untested.

## Hard-won facts about sceUsbbd (don't rediscover these)

1. **More than one interface:** `pspusbbus.h` is misleading here. Its
   `struct UsbInterfaces { infp[2]; num; }` is really one entry of an
   **array with one entry per interface**, and each entry lists the
   alternate settings of that interface:
   `{ InterfaceDescriptor *altsettings; unsigned cur_alt; unsigned num_alt; }`.
   Putting two interfaces into one entry makes the bus driver send the
   second as an alternate setting of interface 0. It read zero padding,
   and Linux said "config 1 has an invalid descriptor of length 0". The
   driver now defines its own descriptor tree (`struct HidUsbData` and the
   `hid_*` structs in `psp/driver/main.c`, libusb 0.1 layout).
   Correct field names come from
   https://github.com/esxgx/hidmouse/blob/master/prx/usb.h. That header
   also names `UsbInterface` as `{expectNumber, interfaceNumber,
   numInterfaces}` and `UsbEndpoint` as `{driverEndpointNumber,
   endpointNumber (filled by bus), transmittedBytes}`.
2. **Class descriptors** (e.g. the HID descriptor) go into the
   interface's `extra`/`extralen` fields and are sent right after the
   interface descriptor.
3. **Interface-specific GET_DESCRIPTOR** requests reach the driver's
   `recvctl`. `wIndex` holds the interface number, and the answer goes out
   on EP0 with `sceUsbbdReqSend`.
4. **k1:** functions exported to user mode must wrap kernel calls that
   touch kernel objects (event flags) in `k1 = pspSdkSetK1(0); ...
   pspSdkSetK1(k1);`, after validating user pointers.
5. Request buffers must be 64-byte aligned, and `sceKernelDcacheWritebackRange`
   must be called before a send. For receives, invalidate the cache
   (`sceKernelDcacheInvalidateRange`) after the transfer completes.
6. **Open:** how to acknowledge a **no-data class request** (e.g.
   `SET_IDLE`, mass storage reset). It's unknown whether returning 0 from
   `recvctl` without queuing anything makes the bus driver send the
   status stage. Test this when implementing.

A pspsdk contribution worth making later: correct the `UsbInterfaces`
documentation in `pspusbbus.h` (and possibly the other struct names).

## Target device layout

| Interface | Class | Endpoints |
|---|---|---|
| 0 Keyboard | HID, boot, protocol 1 | 0x81 interrupt IN (exists) |
| 1 Mouse | HID, boot, protocol 2 | 0x82 interrupt IN (exists) |
| 2 Storage | 0x08 Mass Storage, subclass 0x06 (SCSI transparent), protocol 0x50 (Bulk-Only) | 0x83 bulk IN, 0x04 bulk OUT |

Bulk `wMaxPacketSize`: 512 at high speed, 64 at full speed. Interface 2
has no `extra` descriptor.

## Steps

### Step 1: endpoint test (do this first, it decides the route)

Unknown: does the PSP support **4 endpoints besides EP0**? PSPLink's
usbhostfs uses 3 (bulk IN, bulk OUT, bulk IN, per its source; verify), so
3 is known to work, and so is receiving with `sceUsbbdReqRecv`.

Change only the descriptors:
- `NUM_INTERFACES` 3. The third interface has `bNumEndpoints = 2`, and its
  `endp` pointer points at the first of two consecutive endpoint
  descriptors.
- `wTotalLength` is no longer `9 + n*(9+9+7)`. It becomes
  `9 + 2*(9+9+7) + (9+7+7)`.
- `g_endp` gets 5 entries (0..4, filled sequentially), and
  `UsbDriver.endpoints = 5`.
- Leave `recvctl` stalling everything for interface 2.

Then check on the PC: `lsusb -v -d 054c:01e8` should list three
interfaces and four endpoints. `dmesg` should show `usb-storage` binding
(it will then time out or fail, which is expected). Keyboard and mouse
must still work. If the descriptors look wrong, run
`sudo xxd /sys/bus/usb/devices/<port>/descriptors` (this found the
interface bug).

If 4 endpoints don't work, try using the same endpoint number in both
directions (0x83 IN + 0x03 OUT). Failing that, decide with the user
between the alternative route above and dropping a function.

### Step 2: read-only storage on Linux

- New thread for mass storage, separate from the HID thread, because
  memory stick I/O blocks.
- Bulk-Only Transport:
  1. Receive the 31-byte CBW on bulk OUT (signature `USBC`, tag,
     data length, flags, LUN, CDB).
  2. Run the data phase.
  3. Send the 13-byte CSW on bulk IN (signature `USBS`, same tag,
     residue, status 0/1/2).
  4. On errors, stall endpoints with `sceUsbbdStall`.
- EP0 class requests: `GET_MAX_LUN` (0xA1 0xFE, answer one byte 0) and
  `Bulk-Only Mass Storage Reset` (0x21 0xFF, no data, see open fact 6).
- SCSI commands: INQUIRY, TEST UNIT READY, READ CAPACITY(10), READ(10),
  REQUEST SENSE (keep sense key/ASC/ASCQ state), MODE SENSE(6) (set the
  write-protect bit for read-only), PREVENT ALLOW MEDIUM REMOVAL,
  START STOP UNIT, READ FORMAT CAPACITIES (Windows asks for it). All
  others fail with ILLEGAL REQUEST / invalid command operation code.
- Backing store: an image file on the memory stick, e.g.
  `ms0:/PSP/GAME/USBHID/disk.img`, opened read-only with `sceIoOpen` and
  read with `sceIoLseek` + `sceIoRead` in 512-byte sectors. Use a 32–64 KiB
  transfer buffer (kernel memory is scarce).
- Add debug log events (CBW opcode / LBA / length, CSW status) to the
  existing event log, and add the image name and size to the app screen.
- Test: `lsblk`, `sudo mount -o ro /dev/sdX1 /mnt`, `sudo dd if=/dev/sdX
  of=/dev/null bs=1M status=progress` (measures throughput).

### Step 3: picky hosts

- Windows: check that the drive appears and no "device not recognized"
  errors show up.
- UEFI: boot from the image (e.g. a hybrid Linux installer ISO written as
  the disk image), and check that the keyboard works in the boot menu.
  The firmware may want `SET_PROTOCOL`/`SET_IDLE` answered instead of
  stalled.

### Step 4 (optional): write support

WRITE(10), with write-protect off. Make sure the PSP side doesn't touch
the image file at the same time.

## Constraints and notes

- FAT32 on the memory stick limits a file to 4 GB, so large Windows ISOs
  won't fit as one image.
- Throughput: full speed is about 1 MB/s at most. High speed is likely
  limited by the memory stick to a few MB/s. That's fine for provisioning
  files, slow for multi-GB installers.
- Sony's built-in USB storage driver can't run inside our device. One
  device = one driver serving all interfaces, so storage must be
  implemented in `usbhid_driver.prx`.
- Dev container: `make` builds into `build/USBHID/`. There is no Python
  or curl in the container. The user copies the folder to
  `ms0:/PSP/GAME/USBHID/` and tests on real hardware (custom firmware),
  with Linux as the host.
