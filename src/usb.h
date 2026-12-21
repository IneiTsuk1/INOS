#pragma once
#include <stdbool.h>
#include <stdint.h>

/* USB (item 52). xhci.c drives the host controller (xHCI, the USB 3
   controller of every PC since about 2012, and QEMU's qemu-xhci) and
   does the work every device needs: reset its port, give it an address,
   read its descriptors, choose its configuration. Then it offers the
   device to the class drivers:
     usb_hid.c      keyboards and mice, in the simple "boot" protocol
     usb_storage.c  USB sticks and disks (bulk-only transport, SCSI)
   They talk to their device through the functions below. Only devices
   plugged in at boot are found (no hot-plugging yet), and nothing uses
   interrupts: transfers are waited for, and a kernel thread polls the
   keyboard and mouse. */

/* ---- Descriptors (USB 2.0 chapter 9) ------------------------------------- */

struct __attribute__((packed)) usb_device_descriptor {
    uint8_t length, type;
    uint16_t usb_version;
    uint8_t device_class, device_subclass, device_protocol, max_packet0;
    uint16_t vendor, product, device_version;
    uint8_t manufacturer, product_name, serial, configurations;
};

struct __attribute__((packed)) usb_config_descriptor {
    uint8_t length, type;
    uint16_t total_length;
    uint8_t interfaces, value, name, attributes, max_power;
};

struct __attribute__((packed)) usb_interface_descriptor {
    uint8_t length, type;
    uint8_t number, alternate, endpoints;
    uint8_t interface_class, interface_subclass, interface_protocol, name;
};

struct __attribute__((packed)) usb_endpoint_descriptor {
    uint8_t length, type;
    uint8_t address;            /* bit 7: IN (device to host); 3:0 number */
    uint8_t attributes;         /* 1:0: 0 control, 1 isochronous, 2 bulk, 3 interrupt */
    uint16_t max_packet;
    uint8_t interval;
};

#define USB_DESC_DEVICE    1
#define USB_DESC_CONFIG    2
#define USB_DESC_INTERFACE 4
#define USB_DESC_ENDPOINT  5

#define USB_ENDPOINT_IN    0x80
#define USB_BULK           2
#define USB_INTERRUPT      3

/* bmRequestType of a control request: direction, type, recipient. */
#define USB_REQ_OUT        0x00
#define USB_REQ_IN         0x80
#define USB_REQ_STANDARD   0x00
#define USB_REQ_CLASS      0x20
#define USB_REQ_DEVICE     0x00
#define USB_REQ_INTERFACE  0x01
#define USB_REQ_ENDPOINT   0x02

#define USB_GET_DESCRIPTOR    6
#define USB_SET_CONFIGURATION 9
#define USB_CLEAR_FEATURE     1
#define USB_FEATURE_HALT      0

/* ---- Devices and endpoints ----------------------------------------------- */

struct usb_device;
struct usb_endpoint;

/* A control transfer on endpoint 0: `length` bytes of data in the
   direction `request_type` says (copied to or from `data`, which may be
   NULL for none). False if the device did not complete it. */
bool usb_control(struct usb_device *d, uint8_t request_type, uint8_t request, uint16_t value,
                 uint16_t index, void *data, uint16_t length);

/* Set up a bulk or interrupt endpoint (from the configuration's
   descriptors) for transfers. NULL if the controller refused. */
struct usb_endpoint *usb_open_endpoint(struct usb_device *d, const struct usb_endpoint_descriptor *e);

/* One transfer on a bulk or interrupt endpoint, waited for: `length`
   bytes to or from `data` (at most 64 KiB, any kernel memory: it is
   copied through a buffer the controller can reach). `*done` gets the
   bytes moved. False on an error (a stall: the endpoint is reset). */
bool usb_transfer(struct usb_endpoint *ep, void *data, uint32_t length, uint32_t *done);

/* For interrupt endpoints, without waiting: start a transfer of up to
   `length` bytes into the endpoint's own buffer, then check whether it
   finished (true: *data points at what came, *done its length; then
   start the next). */
bool usb_start(struct usb_endpoint *ep, uint32_t length);
bool usb_finished(struct usb_endpoint *ep, const void **data, uint32_t *done);

/* Look at every completion the controller reported (the HID thread
   calls this). */
void usb_poll(void);

/* Which port, and how fast: "low", "full", "high" or "super". */
int usb_port(const struct usb_device *d);
const char *usb_speed_name(const struct usb_device *d);

/* A class driver: probe is called for each interface of each device; it
   returns true if it takes the interface. `config` is the whole
   configuration descriptor (endpoints follow the interface in it). */
struct usb_class_driver {
    const char *name;
    bool (*probe)(struct usb_device *d, const struct usb_interface_descriptor *interface,
                  const uint8_t *config, uint16_t config_length);
};

/* Find the controller and every device on it, and hand the devices to
   the class drivers. Returns the number of devices. */
int usb_init(void);

/* List the controller, the devices and their drivers (`usb`). */
void usb_list(void);

/* Class drivers (usb_hid.c, usb_storage.c). */
extern const struct usb_class_driver usb_hid_driver;
extern const struct usb_class_driver usb_storage_driver;

/* What each class driver says about its devices, for `usb`. */
void usb_hid_list(void);
void usb_storage_list(void);
/* Start the thread that polls keyboards and mice (if there are any). */
void usb_hid_start(void);
