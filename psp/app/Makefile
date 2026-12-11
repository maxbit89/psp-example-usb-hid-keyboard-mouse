# EBOOT.PBP - user-mode front end that loads usbhid_driver.prx

TARGET = usbhid
OBJS = main.o USBHid.o

INCDIR = ../../common ../driver
CFLAGS = -O2 -Wall
ASFLAGS = $(CFLAGS)

LIBDIR =
LDFLAGS =
LIBS = -lpspusb -lpspsdk

EXTRA_TARGETS = EBOOT.PBP
EXTRA_CLEAN = USBHid.S
PSP_EBOOT_TITLE = USB HID Keyboard

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

# Syscall stubs for the functions usbhid_driver.prx exports
# (generates one .S file per exported library, of which we need USBHid.S)
USBHid.S: ../driver/exports.exp
	psp-build-exports -s $<
	rm -f syslib.S
