/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Reboots an Airspy each time it is attached, before it is used.
 *
 * The USB-A port stays powered when the board resets, so the Airspy goes on
 * receiving with nobody listening. Its firmware can end up in a state in which
 * it locks up as soon as it is configured or started again, and then only
 * unplugging it helps. A reboot always gives it a clean start.
 *
 * The reboot has to come before the USB host library configures the device. The
 * library has no hook at that point, so its internal submit function is wrapped
 * by the linker (see CMakeLists.txt). This is why the library version is pinned.
 *
 * Each attach therefore happens twice: the first ends with the reboot, and the
 * second is passed through.
 */
#include "airspy.h"

#include "esp_log.h"
#include "usb/usb_host.h"
#include "usb_private.h"
#include "usbh.h"

/* Vendor request 0 only restarts the Airspy's processor. */
#define REQ_REBOOT 0

static usb_transfer_t *s_reboot;
static urb_t *s_held;        /* the library's request that the reboot replaced */
static bool s_rebooted;      /* the next attach is the fresh one */
static void (*s_on_reboot)(void);

esp_err_t __real_usbh_dev_submit_ctrl_urb(usb_device_handle_t dev, urb_t *urb);

/* The Airspy never answers this request: it ends with an error or a disconnect.
 * Fail the held request too, so that the library gives up on this attach. */
static void reboot_done(usb_transfer_t *t)
{
    urb_t *held = s_held;
    s_held = NULL;
    held->transfer.status = t->status == USB_TRANSFER_STATUS_COMPLETED ? USB_TRANSFER_STATUS_ERROR : t->status;
    held->transfer.actual_num_bytes = 0;
    s_on_reboot();
    held->transfer.callback(&held->transfer);
}

esp_err_t __wrap_usbh_dev_submit_ctrl_urb(usb_device_handle_t dev, urb_t *urb)
{
    const usb_setup_packet_t *setup = (const usb_setup_packet_t *)urb->transfer.data_buffer;
    const usb_device_desc_t *desc = NULL;
    if (!s_reboot || s_held || usbh_dev_get_desc(dev, &desc) != ESP_OK || !desc ||
            desc->idVendor != AIRSPY_VID || desc->idProduct != AIRSPY_PID) {
        return __real_usbh_dev_submit_ctrl_urb(dev, urb);
    }
    if (s_rebooted) {
        if (setup->bmRequestType == 0 && setup->bRequest == USB_B_REQUEST_SET_CONFIGURATION) {
            s_rebooted = false; /* attach complete */
        }
        return __real_usbh_dev_submit_ctrl_urb(dev, urb);
    }
    if (setup->bmRequestType != 0x80 || setup->bRequest != USB_B_REQUEST_GET_DESCRIPTOR) {
        return __real_usbh_dev_submit_ctrl_urb(dev, urb); /* already in use */
    }

    *(usb_setup_packet_t *)s_reboot->data_buffer = (usb_setup_packet_t) {
        .bmRequestType = USB_BM_REQUEST_TYPE_TYPE_VENDOR,
        .bRequest = REQ_REBOOT,
    };
    s_reboot->num_bytes = sizeof(usb_setup_packet_t);
    s_reboot->device_handle = dev;
    s_reboot->bEndpointAddress = 0;
    s_reboot->callback = reboot_done;
    urb_t *reboot = __containerof(s_reboot, urb_t, transfer);
    reboot->usb_host_client = urb->usb_host_client; /* completion goes to the same owner */
    s_held = urb;
    s_rebooted = true;
    esp_err_t err = __real_usbh_dev_submit_ctrl_urb(dev, reboot);
    if (err != ESP_OK) {
        s_held = NULL;
    }
    return err;
}

esp_err_t airspy_attach_init(void (*on_reboot)(void))
{
    s_on_reboot = on_reboot;
    return usb_host_transfer_alloc(sizeof(usb_setup_packet_t), 0, &s_reboot);
}
