/*
 * The camera of scribbler_uvc.c as a USB function: what a device holding it calls.  scribbler-uvc
 * is the camera as a device of its own; scribbler-composite (scribbler_composite.c) puts it beside
 * other functions in one device.
 *
 * The device gives the camera its interface numbers (VideoControl vc_if, VideoStreaming vc_if + 1,
 * an interface association of the two), its streaming endpoint (IN ep, bulk or isochronous) and
 * its chardev to the run process; its device id is the camera's name to the run process ("hello
 * ID").  The device's string table must have the camera's strings at UVC_STR_* (uvc_cam_strings:
 * the product string is also the association's function name, which uvcvideo adds to the v4l2
 * name).  The VideoControl interface has no status (interrupt) endpoint.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SCRIBBLER_UVC_H
#define SCRIBBLER_UVC_H

#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "chardev/char-fe.h"

enum { UVC_STR_MANUFACTURER = 1, UVC_STR_PRODUCT, UVC_STR_SERIALNUMBER, UVC_STR_VC, UVC_STR_VS, UVC_STR_NEXT };

typedef struct UvcCam UvcCam;

/* NULL with *errp set for a wrong res/fps/transfer/identity */
UvcCam *uvc_cam_new(USBDevice *dev, CharFrontend *chr, const char *res, uint32_t fps, const char *transfer,
                    const char *identity, int vc_if, int ep, Error **errp);
void uvc_cam_free(UvcCam *c);
/* its interface association, at full and at high speed */
const USBDescIfaceAssoc *uvc_cam_iad(UvcCam *c, bool high);
/* the strings of its identity, indexed by UVC_STR_* */
const char * const *uvc_cam_strings(UvcCam *c);
/* the USB id of its identity (idVendor, idProduct, bcdDevice) */
USBDescID uvc_cam_id(UvcCam *c);
bool uvc_cam_iso(UvcCam *c);

void uvc_cam_reset(UvcCam *c);
void uvc_cam_set_interface(UvcCam *c, int iface, int alt_new);
/* after usb_desc_handle_control: true if the request was the camera's (answered or stalled) */
bool uvc_cam_control(UvcCam *c, USBPacket *p, int request, int value, int index, int length, uint8_t *data);
/* a packet for its endpoint */
void uvc_cam_data(UvcCam *c, USBPacket *p);
void uvc_cam_cancel(UvcCam *c, USBPacket *p);
/* the QOM "status" JSON (g_free it) */
char *uvc_cam_status(UvcCam *c);

#endif
