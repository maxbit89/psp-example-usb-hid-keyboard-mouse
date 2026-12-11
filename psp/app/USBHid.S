	.set noreorder

#include "pspstub.s"

	STUB_START "USBHid",0x40090000,0x00040005
	STUB_FUNC  0x2D6454AB,usbHidType
	STUB_FUNC  0x16ED4A5C,usbHidGetKeyCount
	STUB_FUNC  0xF5876BA8,usbHidMouse
	STUB_FUNC  0x2F3505C9,usbHidGetEvents
	STUB_END
