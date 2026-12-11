# usbhid_driver.prx - kernel-mode USB HID keyboard driver

TARGET = usbhid_driver
OBJS = main.o

INCDIR = ../../common
CFLAGS = -O2 -G0 -Wall
ASFLAGS = $(CFLAGS)

BUILD_PRX = 1
USE_KERNEL_LIBS = 1

LIBDIR =
LDFLAGS = -nostartfiles
LIBS = -lpspusbbus_driver

PRX_EXPORTS = exports.exp

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak
