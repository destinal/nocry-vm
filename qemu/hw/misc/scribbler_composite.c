/*
 * EXPERIMENTAL: "scribbler-composite", several USB functions in ONE device, for a controller's
 * one root port, with bulk endpoints only.
 *
 * Why: a DWC2 (the X2000E's, the X2600's) has one root port, so a board with several devices
 * has a hub in front of it - and a hub's status endpoint is an interrupt endpoint that the
 * guest keeps queued.  Linux's dwc2 driver unmasks the start-of-frame interrupt (GINTMSK.SOF)
 * whenever any periodic transfer is queued: 8000 interrupts a second at high speed, each one a
 * trip through the emulated controller (on the Creator 5 with its camera streaming: ~6000 USB
 * interrupts/s, about a core of this computer).  One device with only bulk endpoints on the root
 * port needs no hub and queues nothing periodic: the SOF interrupt stays masked.  It is less
 * faithful than the board (the real one has a hub and separate devices), hence opt-in
 * (the launcher's tweak usb_composite).
 *
 * functions= (comma-separated, in this order of interfaces; default "camera,storage"):
 * - camera: scribbler_uvc.c's camera (scribbler_uvc.h), interfaces 0-1 (an interface association:
 *   VideoControl without the optional status interrupt endpoint, VideoStreaming), bulk IN
 *   endpoint 3; properties chardev, res, fps, identity as scribbler-uvc's.  The device's
 *   product string is the camera's (identity=flashforge: "Integrated Camera", so the v4l2 name
 *   stays "Integrated Camera: Integrated C").  transfer=iso is refused (a periodic endpoint).
 * - storage: a card reader - USB mass storage, bulk-only transport (QEMU's usb-storage code:
 *   this device is one of its kind, MSDState), interface after the camera's, bulk IN 1, OUT 2,
 *   one SCSI disk that is removable: drive= names a -drive if=none (empty for an empty slot).
 *   The medium goes in and out by QEMU's own commands on that drive (blockdev-change-medium,
 *   eject force=true): the guest gets "not ready, medium not present" / a unit attention "medium
 *   may have changed", as with a card put into a reader.  A kernel that polls no removable media
 *   (the printers': events_poll_msecs -1) sees that only when something opens the disk, so the
 *   launcher then unplugs and replugs the whole device ("attached", settable here): the disk is
 *   probed at enumeration, as a new stick's is.
 * Refused, with the reason: functions needing an interrupt or isochronous endpoint (net, serial,
 * hid, audio, hub) - the point of this device is to have none.
 *
 * Interfaces' requests go to the function that owns the interface; endpoint 3 is the camera's,
 * the others usb-storage's.  Not in saved states (unmigratable).  Its device id is the camera's
 * name to the run process ("hello ID") and its QOM "status" is the camera's.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "hw/usb/msd.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "qom/object.h"
#include "scribbler_uvc.h"

#define COMP_CAMERA_EP      3
#define STR_MSC             UVC_STR_NEXT
#define STR_READER          (UVC_STR_NEXT + 1)

struct CompState {
    MSDState msd;                   /* usb-storage's state: the card reader (first: this is one of its kind) */
    char *functions;
    /* the camera's properties */
    CharFrontend chr;
    char *res;
    uint32_t fps;
    char *transfer;
    char *identity;

    UvcCam *cam;
    bool storage;
    USBDescEndpoint msc_eps_full[2], msc_eps_high[2];
    USBDescIface msc_full, msc_high;
    USBDescConfig conf_full, conf_high;
    USBDescDevice dev_full, dev_high;
    USBDesc desc;
    USBDescStrings strings;
};

#define TYPE_SCRIBBLER_COMPOSITE "scribbler-composite"
OBJECT_DECLARE_SIMPLE_TYPE(CompState, SCRIBBLER_COMPOSITE)

/* usb-storage's own handlers (its class's, which this one's replace) */
static void (*msd_handle_control)(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data);
static void (*msd_handle_data)(USBDevice *dev, USBPacket *p);
static void (*msd_cancel_packet)(USBDevice *dev, USBPacket *p);

static const struct SCSIBusInfo comp_scsi_info = {
    .tcq = false,
    .max_target = 0,
    .max_lun = 0,
    .transfer_data = usb_msd_transfer_data,
    .complete = usb_msd_command_complete,
    .cancel = usb_msd_request_cancelled,
    .load_request = usb_msd_load_request,
};

static void comp_handle_reset(USBDevice *dev)
{
    CompState *s = SCRIBBLER_COMPOSITE(dev);

    if (s->storage) {
        usb_msd_handle_reset(dev);
    }
    if (s->cam) {
        uvc_cam_reset(s->cam);
    }
}

/*
 * Plugged in (at the start, or again by the launcher after a medium change): the card reader's
 * disk is reset as a newly powered reader's would be, so the unit attentions left over from the
 * change ("medium not present" while it was out - which Linux's sd takes as no medium at its
 * probe) give way to a reset's: the guest's probe then finds the medium and its partitions.
 */
static void comp_handle_attach(USBDevice *dev)
{
    CompState *s = SCRIBBLER_COMPOSITE(dev);

    usb_desc_attach(dev);
    if (s->storage && s->msd.scsi_dev) {
        device_cold_reset(DEVICE(s->msd.scsi_dev));
    }
}

static void comp_set_interface(USBDevice *dev, int iface, int alt_old, int alt_new)
{
    CompState *s = SCRIBBLER_COMPOSITE(dev);

    if (s->cam) {
        uvc_cam_set_interface(s->cam, iface, alt_new);
    }
}

static void comp_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    CompState *s = SCRIBBLER_COMPOSITE(dev);

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    if (s->cam && uvc_cam_control(s->cam, p, request, value, index, length, data)) {
        return;
    }
    if (s->storage) {
        msd_handle_control(dev, p, request, value, index, length, data);
        return;
    }
    p->status = USB_RET_STALL;
}

static void comp_handle_data(USBDevice *dev, USBPacket *p)
{
    CompState *s = SCRIBBLER_COMPOSITE(dev);

    if (s->cam && p->ep->nr == COMP_CAMERA_EP) {
        uvc_cam_data(s->cam, p);
    } else if (s->storage && p->ep->nr != COMP_CAMERA_EP) {
        msd_handle_data(dev, p);
    } else {
        p->status = USB_RET_STALL;
    }
}

static void comp_cancel_packet(USBDevice *dev, USBPacket *p)
{
    CompState *s = SCRIBBLER_COMPOSITE(dev);

    if (s->cam && p->ep->nr == COMP_CAMERA_EP) {
        uvc_cam_cancel(s->cam, p);
    } else if (s->storage) {
        msd_cancel_packet(dev, p);
    }
}

static char *comp_get_status(Object *obj, Error **errp)
{
    CompState *s = SCRIBBLER_COMPOSITE(obj);

    return s->cam ? uvc_cam_status(s->cam) : g_strdup("{}");
}

/* functions=: which, or why not */
static bool comp_functions(CompState *s, bool *camera, Error **errp)
{
    g_auto(GStrv) names = g_strsplit(s->functions ? s->functions : "camera,storage", ",", -1);

    *camera = false;
    s->storage = false;
    for (int i = 0; names[i]; i++) {
        const char *f = g_strstrip(names[i]);

        if (!strcmp(f, "camera") && !*camera) {
            *camera = true;
        } else if (!strcmp(f, "storage") && !s->storage) {
            s->storage = true;
        } else if (!strcmp(f, "net") || !strcmp(f, "serial") || !strcmp(f, "hid") || !strcmp(f, "hub")) {
            error_setg(errp, "functions: %s needs an interrupt endpoint (its status or reports), which makes the guest's "
                       "DWC2 driver take a start-of-frame interrupt every 125 us - what this device is there to avoid: "
                       "put it behind a hub instead", f);
            return false;
        } else if (!strcmp(f, "audio")) {
            error_setg(errp, "functions: audio needs isochronous endpoints (periodic, like an interrupt endpoint): put it behind a hub instead");
            return false;
        } else {
            error_setg(errp, "functions: camera and storage (each once), comma-separated; not \"%s\"", f);
            return false;
        }
    }
    if (!*camera && !s->storage) {
        error_setg(errp, "functions: at least one of camera, storage");
        return false;
    }
    return true;
}

static void comp_realize(USBDevice *dev, Error **errp)
{
    CompState *s = SCRIBBLER_COMPOSITE(dev);
    BlockBackend *blk = s->msd.conf.blk;
    const USBDescIfaceAssoc *iad[2] = { NULL, NULL };
    int nif = 0;
    bool camera;

    if (!comp_functions(s, &camera, errp)) {
        return;
    }
    if (s->storage && !blk) {
        error_setg(errp, "drive: the card reader's -drive if=none,id=... (without file= for an empty slot)");
        return;
    }
    if (!s->storage && blk) {
        error_setg(errp, "drive: only with the storage function");
        return;
    }
    if (camera) {
        if (s->transfer && strcmp(s->transfer, "bulk")) {
            error_setg(errp, "transfer: bulk only (an isochronous endpoint is periodic: the start-of-frame interrupt this device avoids)");
            return;
        }
        s->cam = uvc_cam_new(dev, &s->chr, s->res, s->fps, "bulk", s->identity, 0, COMP_CAMERA_EP, errp);
        if (!s->cam) {
            return;
        }
        iad[0] = uvc_cam_iad(s->cam, false);
        iad[1] = uvc_cam_iad(s->cam, true);
        nif = 2;
        for (int i = 1; i < STR_MSC; i++) {
            s->strings[i] = uvc_cam_strings(s->cam)[i];
        }
    } else {
        s->strings[UVC_STR_MANUFACTURER] = "scribbler";
        s->strings[UVC_STR_PRODUCT] = "scribbler card reader";
        s->strings[UVC_STR_SERIALNUMBER] = "SCRIBBLERUSB";
    }
    s->strings[STR_MSC] = "Mass Storage";
    s->strings[STR_READER] = "scribbler card reader";

    if (s->storage) {
        for (int i = 0; i < 2; i++) {
            USBDescEndpoint *e = i ? s->msc_eps_high : s->msc_eps_full;
            int mps = i ? 512 : 64;

            e[0] = (USBDescEndpoint) { .bEndpointAddress = USB_DIR_IN | 1, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = mps };
            e[1] = (USBDescEndpoint) { .bEndpointAddress = USB_DIR_OUT | 2, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = mps };
            *(i ? &s->msc_high : &s->msc_full) = (USBDescIface) {
                .bInterfaceNumber = nif, .bNumEndpoints = 2, .bInterfaceClass = USB_CLASS_MASS_STORAGE,
                .bInterfaceSubClass = 0x06,  /* SCSI */
                .bInterfaceProtocol = 0x50,  /* bulk-only */
                .iInterface = STR_MSC, .eps = e };
        }
        nif++;
    }
    for (int i = 0; i < 2; i++) {
        USBDescConfig *c = i ? &s->conf_high : &s->conf_full;

        *c = (USBDescConfig) { .bNumInterfaces = nif, .bConfigurationValue = 1, .bmAttributes = USB_CFG_ATT_ONE,
                               .bMaxPower = 250, .nif_groups = camera ? 1 : 0, .if_groups = iad[i],
                               .nif = s->storage ? 1 : 0, .ifs = i ? &s->msc_high : &s->msc_full };
    }
    /* an interface association needs the IAD device class (0xef/2/1); a card reader alone is described by its interface */
    s->dev_full = (USBDescDevice) { .bcdUSB = 0x0200, .bDeviceClass = camera ? 0xef : 0, .bDeviceSubClass = camera ? 2 : 0,
                                    .bDeviceProtocol = camera ? 1 : 0, .bMaxPacketSize0 = 64, .bNumConfigurations = 1, .confs = &s->conf_full };
    s->dev_high = s->dev_full;
    s->dev_high.confs = &s->conf_high;
    /* with the camera: its id (scribbler-uvc's: 1d6b:0102, identity=flashforge the Creator 5's camera's); a card reader alone: the Linux Foundation's multifunction gadget */
    s->desc = (USBDesc) { .id = camera ? uvc_cam_id(s->cam) : (USBDescID) { .idVendor = 0x1d6b, .idProduct = 0x0104, .bcdDevice = 0x0100 },
                          .full = &s->dev_full, .high = &s->dev_high, .str = s->strings };
    s->desc.id.iManufacturer = UVC_STR_MANUFACTURER;
    s->desc.id.iProduct = UVC_STR_PRODUCT;
    s->desc.id.iSerialNumber = UVC_STR_SERIALNUMBER;

    if (s->storage) {
        /* as usb-storage does (dev-storage-classic.c): the drive goes from this device to its SCSI disk */
        blk_ref(blk);
        blk_detach_dev(blk, DEVICE(s));
        s->msd.conf.blk = NULL;
    }
    dev->usb_desc = &s->desc;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    if (s->storage) {
        SCSIDevice *scsi_dev;

        dev->flags |= (1 << USB_DEV_FLAG_IS_SCSI_STORAGE);
        scsi_bus_init(&s->msd.bus, sizeof(s->msd.bus), DEVICE(dev), &comp_scsi_info);
        scsi_dev = scsi_bus_legacy_add_drive(&s->msd.bus, blk, 0, true, &s->msd.conf, dev->serial, errp);
        blk_unref(blk);
        if (!scsi_dev) {
            return;
        }
        usb_msd_handle_reset(dev);
        s->msd.scsi_dev = scsi_dev;
    }
}

static void comp_unrealize(USBDevice *dev)
{
    CompState *s = SCRIBBLER_COMPOSITE(dev);

    uvc_cam_free(s->cam);
    s->cam = NULL;
}

static const Property comp_properties[] = {
    DEFINE_PROP_STRING("functions", CompState, functions),
    DEFINE_BLOCK_PROPERTIES(CompState, msd.conf),
    DEFINE_PROP_CHR("chardev", CompState, chr),
    DEFINE_PROP_STRING("res", CompState, res),
    DEFINE_PROP_UINT32("fps", CompState, fps, 15),
    DEFINE_PROP_STRING("transfer", CompState, transfer),
    DEFINE_PROP_STRING("identity", CompState, identity),
};

static const VMStateDescription comp_vmstate = {
    .name = TYPE_SCRIBBLER_COMPOSITE,
    .unmigratable = 1,
};

static void comp_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    /* (usb-storage's class has set them: kept for its interface and endpoints) */
    msd_handle_control = uc->handle_control;
    msd_handle_data = uc->handle_data;
    msd_cancel_packet = uc->cancel_packet;

    uc->realize = comp_realize;
    uc->unrealize = comp_unrealize;
    uc->product_desc = "scribbler composite";
    uc->handle_attach = comp_handle_attach;
    uc->handle_reset = comp_handle_reset;
    uc->handle_control = comp_handle_control;
    uc->handle_data = comp_handle_data;
    uc->cancel_packet = comp_cancel_packet;
    uc->set_interface = comp_set_interface;
    uc->attached_settable = true;           /* the launcher re-plugs it after a medium change (composite.rs) */
    dc->desc = "EXPERIMENTAL: a camera and a card reader in one USB device with bulk endpoints only (no hub, no periodic transfers)";
    dc->vmsd = &comp_vmstate;
    dc->hotpluggable = true;
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
    device_class_set_props(dc, comp_properties);
    object_class_property_add_str(oc, "status", comp_get_status, NULL);
}

static const TypeInfo comp_type_info = {
    .name = TYPE_SCRIBBLER_COMPOSITE,
    .parent = TYPE_USB_STORAGE,
    .instance_size = sizeof(CompState),
    .class_init = comp_class_init,
};

static void comp_register_types(void)
{
    type_register_static(&comp_type_info);
}

type_init(comp_register_types)
