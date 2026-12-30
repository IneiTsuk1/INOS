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
     usb_hub.c      hubs, and every port: it notices what is plugged in or
                    pulled out, and has xhci.c add or remove the device
   They talk to their device through the functions below. Nothing uses
   interrupts: transfers are waited for, one kernel thread polls the
   keyboards and mice, and another the ports.

   A device can be pulled out at any moment. From then on every transfer of
   its fails at once (usb_gone tells why). Soon after, the port thread calls
   the class drivers' `removed`, and when that returns the device and its
   endpoints are freed. */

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
#define USB_REQ_OTHER      0x03     /* a hub's port */

#define USB_GET_STATUS        0
#define USB_SET_FEATURE       3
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

/* A bulk endpoint starts as new, with nothing under way: after the device was told
   to do the same (USB_CLEAR_FEATURE, USB_FEATURE_HALT) without an error before it. */
bool usb_restart_endpoint(struct usb_endpoint *ep);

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

/* The first endpoint of this kind (USB_BULK, USB_INTERRUPT) and direction
   that `config` has for `interface`, or NULL. */
const struct usb_endpoint_descriptor *usb_find_endpoint(const struct usb_interface_descriptor *interface,
                                                        const uint8_t *config, uint16_t config_length,
                                                        int kind, bool in);

/* Which port: "5" of the controller, or "5.2", port 2 of the hub there. */
const char *usb_port_name(const struct usb_device *d);

/* Was it pulled out? */
bool usb_gone(const struct usb_device *d);

/* How fast, as xHCI numbers it, and in words: "low", "full", ... */
enum usb_speed { USB_FULL = 1, USB_LOW, USB_HIGH, USB_SUPER };
int usb_speed(const struct usb_device *d);
const char *usb_speed_name(const struct usb_device *d);

/* A class driver: probe is called for each interface of each device; it
   returns true if it takes the interface. `config` is the whole
   configuration descriptor (endpoints follow the interface in it).
   removed: the device was pulled out. The driver lets go of every interface
   of it that it took, and does not use it or its endpoints again. Both are
   called by the port thread (at boot by the probe of xhci.c), one at a time. */
struct usb_class_driver {
    const char *name;
    bool (*probe)(struct usb_device *d, const struct usb_interface_descriptor *interface,
                  const uint8_t *config, uint16_t config_length);
    void (*removed)(struct usb_device *d);
};

/* The controller's driver. It finds every device on it, and hands them to the
   class drivers. */
struct driver;
extern const struct driver xhci_driver;

/* From now on look for devices that come and go. After the disks are mounted
   (storage_mount_boot): what a stick holds then is mounted as it comes. */
void usb_watch(void);

/* Before that: look once for what was plugged in, or got ready, since the driver
   started. False if there is no controller to look at. */
bool usb_look_again(void);

/* No driver found a controller: say so if there is one of another kind. */
void usb_say_missing(void);

/* List the controller, the devices and their drivers (`usb`). */
void usb_list(void);

/* Class drivers (usb_hid.c, usb_storage.c). */
extern const struct usb_class_driver usb_hid_driver;
extern const struct usb_class_driver usb_storage_driver;
extern const struct usb_class_driver usb_hub_driver;

/* What each class driver says about its devices, for `usb`. */
void usb_hid_list(void);
void usb_hid_devices(void);         /* its lines for devices_show (devices.h) */
void usb_storage_list(void);
void usb_hub_list(void);

/* ---- Between xhci.c and usb_hub.c ------------------------------------------- */

/* A port, of the controller or of a hub. */
struct usb_port_state {
    bool connected;
    bool enabled;               /* reset, and ready to be given an address */
    bool changed;               /* plugged in or pulled out since the last look */
    int speed;                  /* USB_FULL ..., once it is enabled */
};

/* The controller's own ports, 1 to usb_root_ports(). Looking also clears
   what the port says has changed. Reset: false if no device came up. */
int usb_root_ports(void);
void usb_root_port_look(int port, struct usb_port_state *out);
bool usb_root_port_reset(int port);
/* Has the controller said that one of them changed, since the last call? */
bool usb_root_ports_changed(void);

/* Is there still something in the port of this hub, and the same? */
bool usb_hub_port_steady(struct usb_device *hub, int port);

/* This device is a hub with `ports` ports: the controller must know. Before
   its first usb_open_endpoint. `think_time`: 0 to 3, from its descriptor. */
void usb_set_hub(struct usb_device *d, int ports, int think_time);
/* How many hubs are between it and the controller. */
int usb_depth(const struct usb_device *d);

/* The device in `port` of `hub` (NULL: of the controller), which was reset:
   give it an address and find its drivers. NULL if it did not answer. */
struct usb_device *usb_attach(struct usb_device *hub, int port, int speed);
/* It was pulled out (with everything behind it, if it is a hub). */
void usb_detach(struct usb_device *d);

/* Find the devices on every port (at boot), and start the port thread. */
void usb_hub_scan(void);
void usb_hub_scan_changes(void);        /* the same again, where something changed */
void usb_hub_start(void);
