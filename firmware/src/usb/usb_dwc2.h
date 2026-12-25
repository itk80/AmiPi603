/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "usb_xhci.h"
/* DWC2 as a host behind the entry points of usb_xhci.h (they hand over when usbDwc2Owns). One controller. */
int usbDwc2Owns(const struct UsbHost*);
int usbDwc2Init(struct UsbHost*, const struct UsbPlatform*);
int usbDwc2Stop(struct UsbHost*);
int usbDwc2Poll(struct UsbHost*);
int usbDwc2Control(struct UsbHost*, struct UsbDevice*, uint8_t type, uint8_t request, uint16_t value,
                   uint16_t index, void* data, unsigned size, unsigned* actual);
int usbDwc2Bulk(struct UsbHost*, struct UsbDevice*, int in, void*, unsigned, unsigned*);
int usbDwc2ClearHalt(struct UsbHost*, struct UsbDevice*, unsigned endpoint);
int usbDwc2HidNext(struct UsbHost*, unsigned* record, unsigned* protocol, uint8_t* report, unsigned* bytes);
void usbDwc2Counters(uint32_t out[8]);
