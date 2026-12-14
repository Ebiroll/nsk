/* The USB driver interface (usbdi.h): each call is one message to io-usb. */
#include <stdlib.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <nsk.h>
#include "usbdi.h"

static long call(int usb, int op, int dev, uint8_t ep, uint32_t len, uint32_t arg, uint32_t arg2,
                 void *reply, size_t rbytes)
{
    struct _io_usb m = { _IO_USB, (uint16_t)op, dev, ep, 0, 0, 0, 0, 0, len, arg, arg2 };
    return MsgSend(usb, &m, sizeof(m), reply, rbytes);
}

int usbd_connect(int controller)
{
    char name[24];
    snprintf(name, sizeof(name), "/dev/io-usb%d", controller);
    int usb = nsk_path_open(name);
    if (usb >= 0 && call(usb, USB_OP_LIST, 0, 0, 0, 0, 0, 0, 0) < 0) {
        ConnectDetach(usb);             /* the name is not there: another server took the open */
        return -ENOENT;
    }
    return usb;
}

void usbd_disconnect(int usb)
{
    ConnectDetach(usb);
}

int usbd_list(int usb, struct usb_device_info *list, int max)
{
    long n = call(usb, USB_OP_LIST, 0, 0, 0, 0, 0, list, (size_t)max * sizeof(*list));
    return (int)(n > max ? max : n);
}

int usbd_attach(int usb, int dev) { return (int)call(usb, USB_OP_ATTACH, dev, 0, 0, 0, 0, 0, 0); }
int usbd_detach(int usb, int dev) { return (int)call(usb, USB_OP_DETACH, dev, 0, 0, 0, 0, 0, 0); }

int usbd_control(int usb, int dev, uint8_t request_type, uint8_t request, uint16_t value, uint16_t index,
                 void *data, uint16_t len)
{
    struct { struct _io_usb h; uint8_t data[IO_USB_DATA_MAX]; } m;     /* on the stack: 4 KiB */
    int in = request_type & 0x80;
    if (len > IO_USB_DATA_MAX)
        return -EINVAL;
    m.h = (struct _io_usb){ _IO_USB, USB_OP_CONTROL, dev, 0, request_type, request, 0, value, index, len, 0, 0 };
    if (!in && len)
        memcpy(m.data, data, len);
    return (int)MsgSend(usb, &m, sizeof(m.h) + (in ? 0 : len), in ? data : 0, in ? len : 0);
}

int usbd_open_pipe(int usb, int dev, uint8_t ep, unsigned max_packet, unsigned burst)
{
    return (int)call(usb, USB_OP_OPEN_PIPE, dev, ep, 0, max_packet, burst, 0, 0);
}

int usbd_open_interrupt_pipe(int usb, int dev, uint8_t ep, unsigned max_packet, unsigned interval)
{
    struct _io_usb m = { _IO_USB, USB_OP_OPEN_PIPE, dev, ep, 0, 0, 0, (uint16_t)(interval ? interval : 1), 0, 0,
                         max_packet, 1 };
    return (int)MsgSend(usb, &m, sizeof(m), 0, 0);
}

long usbd_bulk(int usb, int dev, uint8_t ep, void *data, unsigned len, unsigned timeout_ms)
{
    struct { struct _io_usb h; uint8_t data[IO_USB_DATA_MAX]; } m;     /* on the stack: 4 KiB, for data out */
    int in = ep & 0x80;
    if (len > (in ? IO_USB_BULK_IN_MAX : IO_USB_BULK_OUT_MAX))
        return -EINVAL;
    m.h = (struct _io_usb){ _IO_USB, USB_OP_BULK, dev, ep, 0, 0, 0, 0, 0, len, timeout_ms, 0 };
    if (!in && len > IO_USB_DATA_MAX) {
        /* more than fits the stack: header and data in a buffer made once (one thread at a time) */
        static struct { struct _io_usb h; uint8_t data[IO_USB_BULK_OUT_MAX]; } *big;
        static char busy;
        if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE))
            return -EAGAIN;
        if (!big)
            big = malloc(sizeof(*big));
        long r = -ENOMEM;
        if (big) {
            big->h = m.h;
            memcpy(big->data, data, len);
            r = MsgSend(usb, big, sizeof(big->h) + len, 0, 0);
        }
        __atomic_clear(&busy, __ATOMIC_RELEASE);
        return r;
    }
    if (!in)
        memcpy(m.data, data, len);
    return MsgSend(usb, &m, sizeof(m.h) + (in ? 0 : len), in ? data : 0, in ? len : 0);
}

int usbd_stream_start(int usb, int dev, uint8_t ep) { return (int)call(usb, USB_OP_STREAM_START, dev, ep, 0, 0, 0, 0, 0); }
int usbd_stream_stop(int usb, int dev, uint8_t ep)  { return (int)call(usb, USB_OP_STREAM_STOP, dev, ep, 0, 0, 0, 0, 0); }

long usbd_stream_read(int usb, int dev, uint8_t ep, void *buf, size_t size)
{
    return call(usb, USB_OP_STREAM_READ, dev, ep, 0, 0, 0, buf, size);
}
