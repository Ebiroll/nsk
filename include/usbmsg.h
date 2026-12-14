/* What USB drivers say to io-usb, the USB server (user/io-usb.c): messages
 * of type _IO_USB to the name /dev/io-usb<n>, one server per host
 * controller. Drivers do not build these themselves: user/include/usbdi.h. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>

#define _IO_USB         0x190

enum {
    USB_OP_LIST = 1,        /* reply data: struct usb_device_info, one per device; status: how many */
    USB_OP_ATTACH,          /* the device is this client's alone until it detaches or ends */
    USB_OP_DETACH,
    USB_OP_CONTROL,         /* a control transfer: rt, req, value, index, len; data out after the header, data in as the reply */
    USB_OP_OPEN_PIPE,       /* make bulk endpoint `ep` usable: arg = max packet size, arg2 = burst; or an
                               interrupt in endpoint: value = its bInterval (not 0). It is read as a stream */
    USB_OP_BULK,            /* one bulk transfer: len bytes (out: after the header, at most IO_USB_DATA_MAX;
                               in: at most IO_USB_BULK_IN_MAX), arg = timeout in ms;
                               status: bytes moved; an in transfer's data is the reply */
    USB_OP_STREAM_START,    /* keep reading bulk in endpoint `ep` */
    USB_OP_STREAM_READ,     /* waits for data. Reply: struct usb_stream_head, then per transfer a
                               struct usb_chunk and its bytes (padded to 4). Status: bytes, 0 when stopped;
                               after a second without data the head alone */
    USB_OP_STREAM_STOP,
};

struct _io_usb {
    uint16_t    type;       /* _IO_USB */
    uint16_t    op;
    int32_t     dev;        /* from the list */
    uint8_t     ep;         /* endpoint address, e.g. 0x82 */
    uint8_t     rt, req;    /* control: bmRequestType, bRequest */
    uint8_t     zero;
    uint16_t    value, index;
    uint32_t    len;
    uint32_t    arg, arg2;
};

#define IO_USB_DATA_MAX     4096        /* most data in one control message */
#define IO_USB_BULK_OUT_MAX 65536       /* most data sent in one bulk message: one DMA transfer */
#define IO_USB_BULK_IN_MAX  65536       /* most data one bulk in transfer returns: one message, one DMA transfer */
#define USB_STREAM_MAX      (1u << 20)  /* most that one USB_OP_STREAM_READ returns */

struct usb_device_info {
    int32_t     dev;
    uint16_t    vendor, product;
    uint8_t     cls, sub, proto;        /* of the device descriptor */
    uint8_t     speed;                  /* 1 full, 2 low, 3 high, 4 super */
    uint8_t     port;                   /* the controller's port it is on, or behind */
    uint8_t     depth;                  /* hubs between */
    uint16_t    zero;
    int32_t     owner_pid;              /* the driver that has attached it, or 0 */
    char        name[32];               /* its product string */
};

struct usb_stream_head { uint32_t dropped, zero; };     /* transfers thrown away so far: the reader was too slow */
struct usb_chunk       { uint32_t len, flags; };        /* flags bit 0: the transfer ended with a short packet */
#define USB_CHUNK_SHORT 1u
#ifdef __cplusplus
}
#endif
