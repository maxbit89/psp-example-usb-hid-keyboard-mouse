# PSP USB HID Keyboard
#
#   make         -> builds the PSP parts and collects them in build/USBHID/
#                   (EBOOT.PBP + usbhid_driver.prx, copy that folder to
#                   ms0:/PSP/GAME/ on the memory stick)
#   make clean   -> removes all build artifacts
#
# No host-side software is needed: the PC's built-in HID keyboard driver
# picks the PSP up like any other USB keyboard.

PSP_OUT = build/USBHID

all: psp

psp:
	$(MAKE) -C psp/driver
	$(MAKE) -C psp/app
	mkdir -p $(PSP_OUT)
	cp psp/app/EBOOT.PBP psp/driver/usbhid_driver.prx $(PSP_OUT)/

clean:
	$(MAKE) -C psp/driver clean
	$(MAKE) -C psp/app clean
	rm -rf build

.PHONY: all psp clean
