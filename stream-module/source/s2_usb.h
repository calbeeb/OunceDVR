// SPDX-License-Identifier: MIT
// Native Switch 2 usb:ds (DsControllerOunce) USB 2.0 + USB 3.0 SuperSpeed Transport
// VID=0x1209 PID=0xBEEB, Bulk EP1_IN (0x81: S2ST video + SW2A audio), Bulk EP1_OUT (0x01: STRT/STOP/RES/BRAT)
#pragma once

#include <switch.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#define S2_USB_VID           0x1209u
#define S2_USB_PID           0xBEEBu

#define S2_USB_CMD_START     0x54525453u /* "STRT" */
#define S2_USB_CMD_STOP      0x504F5453u /* "STOP" */
#define S2_USB_CMD_RES       0x20534552u /* "RES " */
#define S2_USB_CMD_BRAT      0x54415242u /* "BRAT" */

#define S2_USB_FLAG_VIDEO    (1u << 0)
#define S2_USB_FLAG_AUDIO    (1u << 1)

#define S2_USB_CTRL_BUF_SZ   0x1000u       /* 4 KiB page-aligned */
#define S2_USB_AUDIO_BUF_SZ  0x4000u       /* 16 KiB page-aligned (>= 8 + 7680) */
#define S2_USB_TX_TIMEOUT_NS 2000000000ULL /* 2s timeout to detect unplugged/dead PC viewer */
#define S2_USB_TX_SLICE_NS   50000000ULL   /* 50ms eventWait slice for prompt STOP/STRT/detach abort */

typedef struct __attribute__((packed)) {
    u32 magic;
    u32 arg;
} S2UsbCtrlPacket;
_Static_assert(sizeof(S2UsbCtrlPacket) == 8, "S2UsbCtrlPacket size");

typedef struct {
    bool    initialized;
    Service s;
    Event   setup_event;
} S2UsbInterface;

typedef struct {
    bool    initialized;
    Service s;
    Event   completion_event;
} S2UsbEndpoint;

typedef struct {
    bool           active;
    bool           rx_posted; /* Protected by g_usb_rx_mtx */
    S2UsbInterface intf;
    S2UsbEndpoint  ep_in;
    S2UsbEndpoint  ep_out;
} S2UsbDevice;

/* Lock order whenever both are taken (s2_usb_dev_open / s2_usb_dev_close):
 *   1. g_usb_tx_mtx (protects dev->active and ep_in IPC)
 *   2. g_usb_rx_mtx (protects dev->rx_posted and ep_out IPC; never held across eventWait) */
static Mutex       g_usb_tx_mtx;
static Mutex       g_usb_rx_mtx;
static S2UsbDevice g_usb_dev = {0};
/* Packed atomic session state: (gen << 1) | (streaming ? 1u : 0u), gen in 1..0x7FFFFFFF */
static atomic_uint g_usb_session_state = (1u << 1);
static atomic_bool g_usb_want_video    = true;
static atomic_bool g_usb_want_audio    = false;

static Result s2_usb_register_interface(S2UsbInterface* out, u8 intf_num) {
    memset(out, 0, sizeof(*out));
    Service* ds = usbDsGetServiceSession();
    Result rc = serviceDispatchIn(ds, 1, intf_num,
        .out_num_objects = 1,
        .out_objects = &out->s,
    );
    if (R_FAILED(rc)) return rc;

    Handle ev = INVALID_HANDLE;
    rc = serviceDispatch(&out->s, 1,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &ev,
    );
    if (R_SUCCEEDED(rc)) {
        eventLoadRemote(&out->setup_event, ev, false);
        out->initialized = true;
    } else {
        serviceClose(&out->s);
    }
    return rc;
}

static void s2_usb_interface_close(S2UsbInterface* intf) {
    if (!intf->initialized) return;
    eventClose(&intf->setup_event);
    serviceClose(&intf->s);
    intf->initialized = false;
}

static Result s2_usb_interface_append_config(S2UsbInterface* intf, UsbDeviceSpeed speed,
                                             const void* buf, size_t size) {
    u32 spd = (u32)speed;
    return serviceDispatchIn(&intf->s, 6, spd,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
        .buffers = { { buf, size } },
    );
}

static Result s2_usb_interface_set_winusb_guid(S2UsbInterface* intf, const char guid38[38]) {
    return serviceDispatch(&intf->s, 7,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
        .buffers = { { guid38, 0x26u } },
    );
}

static Result s2_usb_interface_register_endpoint(S2UsbInterface* intf, S2UsbEndpoint* out, u8 ep_addr) {
    memset(out, 0, sizeof(*out));
    Result rc = serviceDispatchIn(&intf->s, 0, ep_addr,
        .out_num_objects = 1,
        .out_objects = &out->s,
    );
    if (R_FAILED(rc)) return rc;

    Handle ev = INVALID_HANDLE;
    rc = serviceDispatch(&out->s, 2,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &ev,
    );
    if (R_SUCCEEDED(rc)) {
        eventLoadRemote(&out->completion_event, ev, false);
        out->initialized = true;
    } else {
        serviceClose(&out->s);
    }
    return rc;
}

static void s2_usb_endpoint_close(S2UsbEndpoint* ep) {
    if (!ep->initialized) return;
    eventClose(&ep->completion_event);
    serviceClose(&ep->s);
    ep->initialized = false;
}

static Result s2_usb_ep_post_async(S2UsbEndpoint* ep, void* buf, u32 size, u32* urb_id) {
    const struct {
        u32 size;
        u32 pad;
        u64 buffer;
    } in = { size, 0, (u64)(uintptr_t)buf };
    return serviceDispatchInOut(&ep->s, 0, in, *urb_id);
}

static Result s2_usb_ep_cancel(S2UsbEndpoint* ep) {
    return serviceDispatch(&ep->s, 1);
}

static Result s2_usb_ep_get_report(S2UsbEndpoint* ep, UsbDsReportData* out) {
    return serviceDispatchOut(&ep->s, 3, *out);
}

static Result s2_usb_ep_set_zlt(S2UsbEndpoint* ep, bool zlt) {
    u8 val = zlt ? 1 : 0;
    return serviceDispatchIn(&ep->s, 5, val);
}

static void s2_usb_dev_close(S2UsbDevice* dev) {
    mutexLock(&g_usb_tx_mtx);
    mutexLock(&g_usb_rx_mtx);
    if (dev->active) {
        if (dev->ep_out.initialized && dev->rx_posted) {
            (void)s2_usb_ep_cancel(&dev->ep_out);
            UsbDsReportData drep;
            memset(&drep, 0, sizeof(drep));
            (void)s2_usb_ep_get_report(&dev->ep_out, &drep);
            eventClear(&dev->ep_out.completion_event);
            dev->rx_posted = false;
        }
        usbDsDisable();
        s2_usb_endpoint_close(&dev->ep_in);
        s2_usb_endpoint_close(&dev->ep_out);
        s2_usb_interface_close(&dev->intf);
        usbDsExit();
        dev->active = false;
    }
    mutexUnlock(&g_usb_rx_mtx);
    mutexUnlock(&g_usb_tx_mtx);
}

static Result s2_usb_dev_open(S2UsbDevice* dev) {
    memset(dev, 0, sizeof(*dev));

    Result rc = usbDsInitialize();
    if (R_FAILED(rc)) return rc;

    rc = usbDsClearDeviceData();
    if (R_FAILED(rc)) goto fail;

    u8 i_lang = 0, i_manuf = 0, i_prod = 0, i_serial = 0;
    const u16 lang_us = 0x0409;
    rc = usbDsAddUsbLanguageStringDescriptor(&i_lang, &lang_us, 1);
    if (R_FAILED(rc)) goto fail;
    rc = usbDsAddUsbStringDescriptor(&i_manuf, "beebStream");
    if (R_FAILED(rc)) goto fail;
    rc = usbDsAddUsbStringDescriptor(&i_prod, "OunceDVR");
    if (R_FAILED(rc)) goto fail;
    rc = usbDsAddUsbStringDescriptor(&i_serial, "SW2USB01");
    if (R_FAILED(rc)) goto fail;

    struct usb_device_descriptor dev_desc = {
        .bLength            = USB_DT_DEVICE_SIZE,
        .bDescriptorType    = USB_DT_DEVICE,
        .bcdUSB             = 0x0210,
        .bDeviceClass       = 0x00,
        .bDeviceSubClass    = 0x00,
        .bDeviceProtocol    = 0x00,
        .bMaxPacketSize0    = 0x40,
        .idVendor           = S2_USB_VID,
        .idProduct          = S2_USB_PID,
        .bcdDevice          = 0x0102,
        .iManufacturer      = i_manuf,
        .iProduct           = i_prod,
        .iSerialNumber      = i_serial,
        .bNumConfigurations = 0x01,
    };
    rc = usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Full, &dev_desc);
    if (R_FAILED(rc)) goto fail;
    rc = usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_High, &dev_desc);
    if (R_FAILED(rc)) goto fail;

    struct usb_device_descriptor ss_dev_desc = dev_desc;
    ss_dev_desc.bcdUSB          = 0x0300;
    ss_dev_desc.bMaxPacketSize0 = 0x09;
    rc = usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Super, &ss_dev_desc);
    if (R_FAILED(rc)) goto fail;

    static const u8 bos_desc[0x16] = {
        0x05, 0x0F, 0x16, 0x00, 0x02,
        0x07, 0x10, 0x02, 0x02, 0x00, 0x00, 0x00,
        0x0A, 0x10, 0x03, 0x00, 0x0E, 0x00, 0x03, 0x00, 0x00, 0x00,
    };
    rc = usbDsSetBinaryObjectStore(bos_desc, sizeof(bos_desc));
    if (R_FAILED(rc)) goto fail;

    rc = s2_usb_register_interface(&dev->intf, 0);
    if (R_FAILED(rc)) goto fail;

    /* Native Switch 2 usb.gen2 MS OS 2.0 WinUSB auto-bind (IDsInterface cmd 7, exact 0x26 ASCII bytes, no NUL) */
    static const char k_winusb_guid_str[] = "{8E4C1B2A-7F39-4D62-9A51-BEEB52573201}";
    _Static_assert(sizeof(k_winusb_guid_str) == 39u, "WinUSB GUID must be 38 ASCII chars + NUL");
    char winusb_guid[38];
    memcpy(winusb_guid, k_winusb_guid_str, sizeof(winusb_guid));
    _Static_assert(sizeof(winusb_guid) == 0x26u, "WinUSB GUID buffer must be exact 0x26 bytes");
    rc = s2_usb_interface_set_winusb_guid(&dev->intf, winusb_guid);
    if (R_FAILED(rc)) goto fail;

    struct usb_interface_descriptor intf_desc = {
        .bLength            = USB_DT_INTERFACE_SIZE,
        .bDescriptorType    = USB_DT_INTERFACE,
        .bInterfaceNumber   = 0x00,
        .bAlternateSetting  = 0x00,
        .bNumEndpoints      = 0x02,
        .bInterfaceClass    = USB_CLASS_VENDOR_SPEC,
        .bInterfaceSubClass = 0xFF,
        .bInterfaceProtocol = 0xFF,
        .iInterface         = 0x00,
    };
    struct usb_endpoint_descriptor ep_out_desc = {
        .bLength          = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType  = USB_DT_ENDPOINT,
        .bEndpointAddress = USB_ENDPOINT_OUT | 0x01,
        .bmAttributes     = USB_TRANSFER_TYPE_BULK,
        .wMaxPacketSize   = 0x0040,
        .bInterval        = 0x00,
    };
    struct usb_endpoint_descriptor ep_in_desc = {
        .bLength          = USB_DT_ENDPOINT_SIZE,
        .bDescriptorType  = USB_DT_ENDPOINT,
        .bEndpointAddress = USB_ENDPOINT_IN | 0x01,
        .bmAttributes     = USB_TRANSFER_TYPE_BULK,
        .wMaxPacketSize   = 0x0040,
        .bInterval        = 0x00,
    };

    rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_Full, &intf_desc, sizeof(intf_desc));
    if (R_SUCCEEDED(rc)) rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_Full, &ep_out_desc, sizeof(ep_out_desc));
    if (R_SUCCEEDED(rc)) rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_Full, &ep_in_desc, sizeof(ep_in_desc));
    if (R_FAILED(rc)) goto fail;

    ep_out_desc.wMaxPacketSize = 0x0200;
    ep_in_desc.wMaxPacketSize  = 0x0200;
    rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_High, &intf_desc, sizeof(intf_desc));
    if (R_SUCCEEDED(rc)) rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_High, &ep_out_desc, sizeof(ep_out_desc));
    if (R_SUCCEEDED(rc)) rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_High, &ep_in_desc, sizeof(ep_in_desc));
    if (R_FAILED(rc)) goto fail;

    ep_out_desc.wMaxPacketSize = 0x0400;
    ep_in_desc.wMaxPacketSize  = 0x0400;
    struct usb_ss_endpoint_companion_descriptor ss_comp = {
        .bLength           = USB_DT_SS_ENDPOINT_COMPANION_SIZE,
        .bDescriptorType   = USB_DT_SS_ENDPOINT_COMPANION,
        .bMaxBurst         = 0x0F,
        .bmAttributes      = 0x00,
        .wBytesPerInterval = 0x0000,
    };
    rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_Super, &intf_desc, sizeof(intf_desc));
    if (R_SUCCEEDED(rc)) rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_Super, &ep_out_desc, sizeof(ep_out_desc));
    if (R_SUCCEEDED(rc)) rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_Super, &ss_comp, sizeof(ss_comp));
    if (R_SUCCEEDED(rc)) rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_Super, &ep_in_desc, sizeof(ep_in_desc));
    if (R_SUCCEEDED(rc)) rc = s2_usb_interface_append_config(&dev->intf, UsbDeviceSpeed_Super, &ss_comp, sizeof(ss_comp));
    if (R_FAILED(rc)) goto fail;

    rc = s2_usb_interface_register_endpoint(&dev->intf, &dev->ep_out, USB_ENDPOINT_OUT | 0x01);
    if (R_FAILED(rc)) goto fail;
    rc = s2_usb_interface_register_endpoint(&dev->intf, &dev->ep_in, USB_ENDPOINT_IN | 0x01);
    if (R_FAILED(rc)) goto fail;

    s2_usb_ep_set_zlt(&dev->ep_in, true);

    rc = usbDsEnable();
    if (R_FAILED(rc)) goto fail;

    mutexLock(&g_usb_tx_mtx);
    mutexLock(&g_usb_rx_mtx);
    dev->active = true;
    dev->rx_posted = false;
    mutexUnlock(&g_usb_rx_mtx);
    mutexUnlock(&g_usb_tx_mtx);
    return 0;

fail:
    s2_usb_endpoint_close(&dev->ep_in);
    s2_usb_endpoint_close(&dev->ep_out);
    s2_usb_interface_close(&dev->intf);
    usbDsExit();
    return rc;
}

static inline u32 s2_usb_next_gen(u32 gen) {
    u32 next = (gen + 1u) & 0x7FFFFFFFu;
    return (next == 0u) ? 1u : next;
}

static inline bool s2_usb_is_streaming(void) {
    return (atomic_load(&g_usb_session_state) & 1u) != 0u;
}

static inline u32 s2_usb_get_gen(void) {
    return atomic_load(&g_usb_session_state) >> 1;
}

static inline bool s2_usb_is_streaming_gen(u32 expected_gen) {
    return atomic_load(&g_usb_session_state) == ((expected_gen << 1) | 1u);
}

static inline bool s2_usb_get_streaming_gen(u32* out_gen) {
    unsigned int st = atomic_load(&g_usb_session_state);
    if ((st & 1u) == 0u) return false;
    if (out_gen) *out_gen = (u32)(st >> 1);
    return true;
}

static inline u32 s2_usb_start_session(void) {
    unsigned int cur = atomic_load(&g_usb_session_state);
    for (;;) {
        u32 next_gen = s2_usb_next_gen((u32)(cur >> 1));
        unsigned int desired = (unsigned int)((next_gen << 1) | 1u);
        if (atomic_compare_exchange_weak(&g_usb_session_state, &cur, desired)) {
            return next_gen;
        }
    }
}

static inline bool s2_usb_stop_session(void) {
    unsigned int cur = atomic_load(&g_usb_session_state);
    while ((cur & 1u) != 0u) {
        u32 next_gen = s2_usb_next_gen((u32)(cur >> 1));
        unsigned int desired = (unsigned int)(next_gen << 1);
        if (atomic_compare_exchange_weak(&g_usb_session_state, &cur, desired)) {
            return true;
        }
    }
    return false;
}

static inline void s2_usb_stop_session_if_gen(u32 expected_gen) {
    unsigned int expected = (unsigned int)((expected_gen << 1) | 1u);
    unsigned int desired  = (unsigned int)(expected_gen << 1);
    atomic_compare_exchange_strong(&g_usb_session_state, &expected, desired);
}

/* Quiesce any in-flight EP1_IN URB under g_usb_tx_mtx before starting a new USB session gen,
 * preventing a stale prior-gen packet from completing into the PC viewer's first read after STRT. */
static u32 s2_usb_restart_session(bool want_video, bool want_audio) {
    s2_usb_stop_session();
    mutexLock(&g_usb_tx_mtx);
    if (g_usb_dev.active && g_usb_dev.ep_in.initialized) {
        if (R_SUCCEEDED(eventWait(&g_usb_dev.ep_in.completion_event, 0))) {
            UsbDsReportData drep;
            memset(&drep, 0, sizeof(drep));
            (void)s2_usb_ep_get_report(&g_usb_dev.ep_in, &drep);
            eventClear(&g_usb_dev.ep_in.completion_event);
        }
    }
    atomic_store(&g_usb_want_video, want_video);
    atomic_store(&g_usb_want_audio, want_audio);
    u32 new_gen = s2_usb_start_session();
    mutexUnlock(&g_usb_tx_mtx);
    return new_gen;
}

static void s2_usb_cancel_ep_out_safe(void) {
    mutexLock(&g_usb_rx_mtx);
    if (g_usb_dev.active && g_usb_dev.ep_out.initialized && g_usb_dev.rx_posted) {
        (void)s2_usb_ep_cancel(&g_usb_dev.ep_out);
    }
    mutexUnlock(&g_usb_rx_mtx);
}

static bool s2_usb_rx_is_posted(void) {
    mutexLock(&g_usb_rx_mtx);
    bool posted = g_usb_dev.active && g_usb_dev.rx_posted;
    mutexUnlock(&g_usb_rx_mtx);
    return posted;
}

static Result s2_usb_rx_post(void* rx_buf, u32 size, u32* out_urb_id) {
    mutexLock(&g_usb_rx_mtx);
    if (!g_usb_dev.active || !g_usb_dev.ep_out.initialized) {
        mutexUnlock(&g_usb_rx_mtx);
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }
    eventClear(&g_usb_dev.ep_out.completion_event);
    armDCacheFlush(rx_buf, size);
    Result rc = s2_usb_ep_post_async(&g_usb_dev.ep_out, rx_buf, size, out_urb_id);
    if (R_SUCCEEDED(rc)) {
        g_usb_dev.rx_posted = true;
    }
    mutexUnlock(&g_usb_rx_mtx);
    return rc;
}

static bool s2_usb_rx_complete(u32 urb_id, u32* out_xfer_sz) {
    if (out_xfer_sz) *out_xfer_sz = 0u;
    mutexLock(&g_usb_rx_mtx);
    if (!g_usb_dev.active || !g_usb_dev.ep_out.initialized) {
        g_usb_dev.rx_posted = false;
        mutexUnlock(&g_usb_rx_mtx);
        return false;
    }
    eventClear(&g_usb_dev.ep_out.completion_event);
    g_usb_dev.rx_posted = false;
    UsbDsReportData rep;
    memset(&rep, 0, sizeof(rep));
    u32 req_sz = 0, xfer_sz = 0;
    bool ok = R_SUCCEEDED(s2_usb_ep_get_report(&g_usb_dev.ep_out, &rep)) &&
              R_SUCCEEDED(usbDsParseReportData(&rep, urb_id, &req_sz, &xfer_sz));
    if (ok) {
        if (out_xfer_sz) *out_xfer_sz = xfer_sz;
    } else {
        (void)s2_usb_ep_cancel(&g_usb_dev.ep_out);
        memset(&rep, 0, sizeof(rep));
        (void)s2_usb_ep_get_report(&g_usb_dev.ep_out, &rep);
        eventClear(&g_usb_dev.ep_out.completion_event);
    }
    mutexUnlock(&g_usb_rx_mtx);
    return ok;
}

static void s2_usb_rx_cancel_drain(void) {
    mutexLock(&g_usb_rx_mtx);
    if (g_usb_dev.active && g_usb_dev.ep_out.initialized && g_usb_dev.rx_posted) {
        (void)s2_usb_ep_cancel(&g_usb_dev.ep_out);
        UsbDsReportData drep;
        memset(&drep, 0, sizeof(drep));
        (void)s2_usb_ep_get_report(&g_usb_dev.ep_out, &drep);
        eventClear(&g_usb_dev.ep_out.completion_event);
        g_usb_dev.rx_posted = false;
    }
    mutexUnlock(&g_usb_rx_mtx);
}

/* Thread-safe, zero-copy page-aligned Bulk IN packet send (shared by S2ST video + SW2A audio).
 * Sole caller of s2_usb_ep_cancel(&ep_in), always under g_usb_tx_mtx, and only when eventWait
 * did not complete (timeout or session stop/gen change) so an idle/completed EP1_IN is never cancelled. */
static bool s2_usb_send_packet(void* page_aligned_buf, u32 size, u32 expected_gen) {
    if (!page_aligned_buf || size == 0u) return false;
    if (!s2_usb_is_streaming_gen(expected_gen)) return false;

    mutexLock(&g_usb_tx_mtx);
    if (!g_usb_dev.active || !s2_usb_is_streaming_gen(expected_gen)) {
        mutexUnlock(&g_usb_tx_mtx);
        return false;
    }

    S2UsbEndpoint* ep = &g_usb_dev.ep_in;
    u32 urb_id = 0;
    eventClear(&ep->completion_event);
    armDCacheFlush(page_aligned_buf, size);
    Result rc = s2_usb_ep_post_async(ep, page_aligned_buf, size, &urb_id);
    if (R_FAILED(rc)) {
        mutexUnlock(&g_usb_tx_mtx);
        return false;
    }

    bool completed = false;
    u64 start_ns = armTicksToNs(armGetSystemTick());
    for (;;) {
        rc = eventWait(&ep->completion_event, S2_USB_TX_SLICE_NS);
        if (R_SUCCEEDED(rc)) {
            completed = true;
            break;
        }
        if (!s2_usb_is_streaming_gen(expected_gen)) {
            break;
        }
        u64 now_ns = armTicksToNs(armGetSystemTick());
        if (now_ns >= start_ns && (now_ns - start_ns) >= S2_USB_TX_TIMEOUT_NS) {
            break;
        }
    }

    UsbDsReportData rep;
    if (!completed && R_SUCCEEDED(eventWait(&ep->completion_event, 0))) {
        completed = true;
    }
    if (!completed) {
        s2_usb_ep_cancel(ep);
        memset(&rep, 0, sizeof(rep));
        (void)s2_usb_ep_get_report(ep, &rep);
        eventClear(&ep->completion_event);
        mutexUnlock(&g_usb_tx_mtx);
        return false;
    }
    eventClear(&ep->completion_event);

    memset(&rep, 0, sizeof(rep));
    rc = s2_usb_ep_get_report(ep, &rep);
    if (R_FAILED(rc)) {
        mutexUnlock(&g_usb_tx_mtx);
        return false;
    }

    u32 req_sz = 0, xfer_sz = 0;
    rc = usbDsParseReportData(&rep, urb_id, &req_sz, &xfer_sz);
    bool ok = R_SUCCEEDED(rc) && xfer_sz == size;
    mutexUnlock(&g_usb_tx_mtx);
    return ok;
}
