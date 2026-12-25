/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "usb_common.h"
#if PI5_USB
#define USB_PORTS 8 /* three roots plus up to five devices behind hubs, the hubs among them */
#define USB_SCRATCHPADS 8
#else
#define USB_PORTS 16 /* root ports plus devices behind the Pi 4 internal USB2 hub and further hubs */
#define USB_SCRATCHPADS 32
#endif
#define USB_RING_TRBS 64
#define USB_IO_BYTES 65536u

// Callbacks use CPU-endian register values. dma() must validate the ENTIRE extent,
// physical contiguity and DT aperture, returning zero on failure. No guest pointers.
// publish/acquire include cache maintenance and a system DMA barrier.
struct UsbPlatform {
    void* context;
    uint32_t (*read)(void*, uint32_t);
    void (*write)(void*, uint32_t, uint32_t);
    uint64_t (*dma)(void*, const void*, size_t);
    void (*publish)(void*, void*, size_t);
    void (*acquire)(void*, void*, size_t);
    uint64_t (*micros)(void*);
    void (*relax)(void*);
    unsigned mmio_bytes; // probed PCI BAR extent; every register block must fit
};
struct UsbRing {
    uint8_t trb[USB_RING_TRBS][16] __attribute__((aligned(4096)));
    unsigned next, cycle;
};
/* Stable diagnostic step IDs; completion code zero means no matching event
 * (or a software wait/validation), never an invented xHCI completion code. */
enum UsbEnumStep {
    USB_ENUM_NONE, USB_ENUM_DEBOUNCE, USB_ENUM_ROOT_RESET, USB_ENUM_ROOT_RECOVERY,
    USB_ENUM_ENABLE_SLOT, USB_ENUM_ADDRESS, USB_ENUM_DEVICE8, USB_ENUM_EP0_CONTEXT,
    USB_ENUM_DEVICE18, USB_ENUM_CONFIG9, USB_ENUM_CONFIG_FULL, USB_ENUM_HUB_VALIDATE,
    USB_ENUM_SET_CONFIG, USB_ENUM_HUB_DESCRIPTOR, USB_ENUM_HUB_CONTEXT,
    USB_ENUM_PORT_POWER, USB_ENUM_POWER_GOOD, USB_ENUM_PORT_STATUS,
    USB_ENUM_PORT_CHANGE, USB_ENUM_CHILD_RESET, USB_ENUM_CHILD_RESET_WAIT,
    USB_ENUM_CHILD_RECOVERY, USB_ENUM_BULK_CONTEXT, USB_ENUM_MAX_LUN, USB_ENUM_CHILD_DEBOUNCE,
    USB_ENUM_HID
};
enum UsbEnumState { USB_ENUM_OFF, USB_ENUM_PENDING, USB_ENUM_READY, USB_ENUM_BACKOFF, USB_ENUM_FAILED };
#define USB_ENUM_TRIES 3u
struct UsbPortState {
    unsigned present, attachment, state, attempts;
    unsigned step, detail, cc, command, reason, failures;
    uint64_t retry_at;
};
const char* usbEnumStepName(unsigned);
struct UsbDevice {
    unsigned slot, port, speed, interface, configuration, ep_in, ep_out, max_lun;
    unsigned packet_in, packet_out, burst_in, burst_out;
    uint32_t generation;
    int connected, configured;
    unsigned halted, device_class;
    unsigned parent, hub_port, hub_ports, hub_protocol;
    unsigned hub_power_ms, hub_think;
    unsigned route, tt; /* xHCI route string; TT hub slot | port << 8 for low and full speed */
    uint32_t hub_status;
    uint16_t vendor, product;
    /* Boot keyboard and mouse interfaces: one interrupt IN endpoint each, on ring[1] and ring[2].
     * Such a device never sets configured: that flag means mass storage. */
    unsigned hid_count;
    struct { unsigned endpoint, protocol, packet, done, code, bytes; uint64_t pending; } hid[2];
    struct UsbRing ring[3]; // EP0, bulk IN, bulk OUT (HID: EP0 and two interrupt IN)
    uint8_t input[4096] __attribute__((aligned(4096)));
    uint8_t output[2048] __attribute__((aligned(4096)));
    uint8_t report[2][64] __attribute__((aligned(64))); // in the padding after output
};
_Static_assert(sizeof(struct UsbDevice) == 3 * sizeof(struct UsbRing) + 3 * 4096, "HID fields must fit the padding");
struct UsbHost {
    struct UsbPlatform io;
    unsigned op, runtime, doorbell, ports, slots, context_bytes;
    unsigned event_next, event_cycle, dirty;
    int running, failed, busy;
    unsigned last_error;
    unsigned enum_step, enum_detail, completion_code, command_type;
    struct UsbPortState port_state[USB_PORTS];
    uint32_t resets, commands, transfers, stalls, timeouts, errors, changes, stale_events;
    struct UsbRing command;
    uint8_t events[USB_RING_TRBS][16] __attribute__((aligned(4096)));
    uint8_t erst[64] __attribute__((aligned(64)));
    uint8_t dcbaa[256 * 8] __attribute__((aligned(4096)));
    uint8_t scratch_array[USB_SCRATCHPADS * 8] __attribute__((aligned(4096)));
    uint8_t scratch[USB_SCRATCHPADS][4096] __attribute__((aligned(4096)));
    struct UsbDevice device[USB_PORTS];
    uint8_t data[USB_IO_BYTES] __attribute__((aligned(65536)));
};
int usbHostInit(struct UsbHost*, const struct UsbPlatform*);
int usbHostStop(struct UsbHost*);
#if PI5_USB
int usbHostCheckRings(struct UsbHost*);
#endif
int usbHostPoll(struct UsbHost*);
int usbControl(struct UsbHost*, struct UsbDevice*, uint8_t type, uint8_t request,
               uint16_t value, uint16_t index, void* data, unsigned size, unsigned* actual);
int usbBulk(struct UsbHost*, struct UsbDevice*, int in, void*, unsigned, unsigned*);
int usbClearHalt(struct UsbHost*, struct UsbDevice*, unsigned endpoint);
/* Never waits. USB_OK: one finished report of a keyboard (protocol 1) or mouse (2) in report[64],
 * the next one is requested. USB_BUSY: nothing new. Call until it says USB_BUSY. */
int usbHidNext(struct UsbHost*, unsigned* record, unsigned* protocol, uint8_t* report, unsigned* bytes);
