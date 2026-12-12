/* The USB driver interface: what a USB driver (a process of its own, such as
 * devu-uvc) calls to reach its device through io-usb. On the lines of QNX's
 * libusbdi, much smaller, and not source compatible with it.
 *
 *     int usb = usbd_connect(1);                  the server of controller 1
 *     n = usbd_list(usb, list, 16);               what is plugged in
 *     usbd_attach(usb, list[i].dev);              ours alone now
 *     usbd_control(usb, dev, 0x80, 6, ...);       control transfers
 *     usbd_open_pipe(usb, dev, 0x82, 1024, 16);   a bulk endpoint
 *     usbd_stream_start(usb, dev, 0x82);          the server keeps reading it
 *     n = usbd_stream_read(usb, dev, 0x82, buf, sizeof(buf));
 *
 * All return 0 or a count, or a negative errno. A device a driver has
 * attached is refused to every other; it is released when the driver
 * detaches or ends, however it ends. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include "usbmsg.h"

#define USBD_CONTROLLERS 4      /* /dev/io-usb0 .. 3 */

int  usbd_connect(int controller);
void usbd_disconnect(int usb);
int  usbd_list(int usb, struct usb_device_info *list, int max);
int  usbd_attach(int usb, int dev);
int  usbd_detach(int usb, int dev);
int  usbd_control(int usb, int dev, uint8_t request_type, uint8_t request, uint16_t value, uint16_t index,
                  void *data, uint16_t len);
int  usbd_open_pipe(int usb, int dev, uint8_t ep, unsigned max_packet, unsigned burst);
int  usbd_open_interrupt_pipe(int usb, int dev, uint8_t ep, unsigned max_packet, unsigned interval);   /* then usbd_stream_* */
long usbd_bulk(int usb, int dev, uint8_t ep, void *data, unsigned len, unsigned timeout_ms);
int  usbd_stream_start(int usb, int dev, uint8_t ep);
long usbd_stream_read(int usb, int dev, uint8_t ep, void *buf, size_t size);
int  usbd_stream_stop(int usb, int dev, uint8_t ep);
#ifdef __cplusplus
}
#endif
