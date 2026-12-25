/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/queue.h>
#include <sys/param.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_system.h"

#include "usb/usb_host.h"
#include "usb/uvc_host.h"
#include "uvc_control.h"
#include "uvc_stream.h"
#include "uvc_esp_video.h"
#include "uvc_types_priv.h"
#include "uvc_frame_priv.h"
#include "uvc_descriptors_priv.h"
#include "uvc_check_priv.h"
#include "uvc_critical_priv.h"
#include "uvc_idf_version_priv.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"

#if CONFIG_USB_HOST_CLIENT_EVENT_HANDLING_ALL_CLIENTS
#define UVC_HOST_COMMON_CLIENT_HANDLING_ENABLED 1
#else
#define UVC_HOST_COMMON_CLIENT_HANDLING_ENABLED 0
#endif

static const char *TAG = "uvc";

// Closing a stream waits up to 500 ms for transfers that are still in flight
#define UVC_INTERFACE_RELEASE_TIMEOUT_MS (500)
#define UVC_INTERFACE_RELEASE_RETRY_MS   (20)

/* Retries for a control transfer whose pipe a transaction error left halted. The USB host
 * library clears EP0 from its own task, so a retry has to yield first; three attempts, 10 ms
 * apart, covers that with room to spare. A STALL is not retried - see uvc_host_usb_ctrl(). */
#define UVC_CTRL_MAX_ATTEMPTS    3
#define UVC_CTRL_RETRY_DELAY_MS  10

// UVC spinlock (extern linkage, shared among all UVC driver files, declared in uvc_critical_priv.h)
DEFINE_CRIT_SECTION_LOCK(uvc_lock);

// UVC driver status
#define UVC_STARTED           BIT0 // UVC driver events handling started
#define UVC_TEARDOWN          BIT1 // UVC is being uninstalled
#define UVC_TEARDOWN_COMPLETE BIT2 // UVC uninstall finished

// Transfer callbacks
static void ctrl_xfer_cb(usb_transfer_t *transfer);
void isoc_transfer_callback(usb_transfer_t *transfer);
void bulk_transfer_callback(usb_transfer_t *transfer);

// UVC driver object
typedef struct {
    usb_host_client_handle_t usb_client_hdl;    /*!< USB Host handle reused for all UVC devices in the system */
    SemaphoreHandle_t open_close_mutex;         /*!< Protects list of opened devices from concurrent access */
    EventGroupHandle_t driver_status;           /*!< Holds status of the driver */
    usb_transfer_t *ctrl_transfer;              /*!< CTRL (endpoint 0) transfer */
    SemaphoreHandle_t ctrl_mutex;               /*!< CTRL mutex */
    uvc_host_driver_event_callback_t user_cb;   /*!< Callback function to handle events */
    void *user_ctx;
    SLIST_HEAD(list_dev, uvc_host_stream_s) uvc_stream_list;   /*!< List of open streams */
} uvc_host_driver_t;

static uvc_host_driver_t *p_uvc_host_driver = NULL;

static esp_err_t uvc_host_interface_check(uint8_t addr, const usb_config_desc_t *config_desc)
{
    assert(config_desc);
    size_t total_length = config_desc->wTotalLength;
    int iface_offset = 0;
    bool is_uvc_interface = false;
    uint8_t uvc_stream_index = 0;

    // Get first Interface descriptor
    // Check every uac stream interface
    const usb_standard_desc_t *current_desc = (const usb_standard_desc_t *)config_desc;
    while ((current_desc = usb_parse_next_descriptor_of_type((const usb_standard_desc_t *)current_desc, total_length, USB_B_DESCRIPTOR_TYPE_INTERFACE, &iface_offset))) {
        const usb_intf_desc_t *iface_desc = (const usb_intf_desc_t *)current_desc;
        if (USB_CLASS_VIDEO == iface_desc->bInterfaceClass && UVC_SC_VIDEOCONTROL == iface_desc->bInterfaceSubClass) {
            // notify user about the connected Interfaces
            is_uvc_interface = true;

            if (p_uvc_host_driver->user_cb) {
                size_t frame_info_num = 0;
                if (uvc_desc_get_frame_list(config_desc, uvc_stream_index, NULL, &frame_info_num) != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to get frame list for uvc_stream_index %d", uvc_stream_index);
                    return ESP_FAIL;
                }

                const uvc_host_driver_event_data_t conn_event = {
                    .type = UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED,
                    .device_connected.dev_addr = addr,
                    .device_connected.uvc_stream_index = uvc_stream_index,
                    .device_connected.frame_info_num = frame_info_num
                };
                p_uvc_host_driver->user_cb(&conn_event, p_uvc_host_driver->user_ctx);
            }
            uvc_stream_index++;
        }
    }

    return is_uvc_interface ? ESP_OK : ESP_ERR_NOT_FOUND;
}

/**
 * @brief Handler for USB device connected event
 *
 * @param[in] addr   USB device physical address
 * @return esp_err_t
 */
static esp_err_t uvc_host_device_connected(uint8_t addr)
{
    bool is_uvc_device = false;
    usb_device_handle_t dev_hdl;
    const usb_config_desc_t *config_desc = NULL;

    if (usb_host_device_open(p_uvc_host_driver->usb_client_hdl, addr, &dev_hdl) == ESP_OK) {
        if (usb_host_get_active_config_descriptor(dev_hdl, &config_desc) == ESP_OK) {
            is_uvc_device = uvc_desc_is_uvc_device(config_desc);
        }
        ESP_RETURN_ON_ERROR(usb_host_device_close(p_uvc_host_driver->usb_client_hdl, dev_hdl), TAG, "Unable to close USB device");
    }

    // Create UAC interfaces list in RAM, connected to the particular USB dev
    if (is_uvc_device) {
#ifdef CONFIG_UVC_PRINTF_CONFIGURATION_DESCRIPTOR
        usb_print_config_descriptor(config_desc, &uvc_print_desc);
#endif // CONFIG_UVC_PRINTF_CONFIGURATION_DESCRIPTOR
        // Create Interfaces list for a possibility to claim Interface
        ESP_RETURN_ON_ERROR(uvc_host_interface_check(addr, config_desc), TAG, "uvc stream interface not found");
    } else {
        ESP_LOGW(TAG, "USB device with addr(%d) is not UVC device", addr);
    }

    return is_uvc_device ? ESP_OK : ESP_ERR_NOT_FOUND;
}

#ifdef UVC_HOST_SUSPEND_RESUME_API_SUPPORTED

/**
 * @brief Handler for USB device suspend event
 *
 * Function pauses the stream and returns all frames
 *
 * @param[in] stream_hdl UVC handle obtained from uvc_host_stream_open()
 * @return
 *     - ESP_OK: Device was successfully suspended
 *     - ESP_ERR_NOT_FOUND: Device was disconnected, while processing the client event
 *     - ESP_ERR_INVALID_STATE: uvc driver not installed, or frames are not returned
 *     - ESP_ERR_INVALID_ARG: Invalid argument
 */
static esp_err_t uvc_host_device_suspended(uvc_host_stream_hdl_t stream_hdl)
{
    UVC_CHECK(UVC_ATOMIC_LOAD(p_uvc_host_driver), ESP_ERR_INVALID_STATE);
    UVC_CHECK(stream_hdl, ESP_ERR_INVALID_ARG);

    esp_err_t ret = ESP_OK;
    xSemaphoreTake(p_uvc_host_driver->open_close_mutex, portMAX_DELAY);

    // Make sure that the device is in the devices list (that it is not already closed)
    uvc_stream_t *uvc_stream;
    bool device_found = false;
    UVC_ENTER_CRITICAL();
    SLIST_FOREACH(uvc_stream, &p_uvc_host_driver->uvc_stream_list, list_entry) {
        if (uvc_stream == (uvc_stream_t *)stream_hdl) {
            device_found = true;
            break;
        }
    }
    UVC_EXIT_CRITICAL();

    // Device was not found in the uvc_stream_list; it was already closed,
    // return not found error and don't deliver suspend event
    if (!device_found) {
        ret = ESP_ERR_NOT_FOUND;
        goto exit;
    }

    if (UVC_ATOMIC_LOAD(uvc_stream->dynamic.streaming)) {
        ESP_ERROR_CHECK(uvc_host_stream_pause(stream_hdl)); // This should never fail
    }

    if (!uvc_frame_are_all_returned(uvc_stream)) {
        vTaskDelay(pdMS_TO_TICKS(70)); // Wait 70ms so the user can return all frames
        if (!uvc_frame_are_all_returned(uvc_stream)) {
            ESP_LOGW(TAG, "Not all frames are returned");
            ret = ESP_ERR_INVALID_STATE;
            goto exit;
        }
    }

exit:
    xSemaphoreGive(p_uvc_host_driver->open_close_mutex);
    return ret;
}

#endif // UVC_HOST_SUSPEND_RESUME_API_SUPPORTED

/**
 * @brief Inform the user that the device was disconnected
 *
 * @note The user can close the stream in the callback, so it must not be used after calling this function
 * @param[in] uvc_stream UVC stream
 */
static void uvc_notify_disconnected(uvc_stream_t *uvc_stream)
{
    if (uvc_stream->constant.stream_cb) {
        const uvc_host_stream_event_data_t disconn_event = {
            .type = UVC_HOST_DEVICE_DISCONNECTED,
            .device_disconnected.stream_hdl = (uvc_host_stream_hdl_t) uvc_stream,
        };
        uvc_stream->constant.stream_cb(&disconn_event, uvc_stream->constant.cb_arg);
    }
}

/**
 * @brief USB Host Client event callback
 *
 * Handling of USB device connection/disconnection to/from USB device tree.
 *
 * @param[in] event_msg Event message type
 * @param[in] arg Caller's argument (not used in this driver)
 */
static void usb_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    switch (event_msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        ESP_LOGD(TAG, "New device connected");
        uvc_host_device_connected(event_msg->new_dev.address);
        break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE: {
        ESP_LOGD(TAG, "Device suddenly disconnected");
        // Find UVC pseudo-devices associated with this USB device and close them
        uvc_stream_t *uvc_stream;
        uvc_stream_t *tusb_stream;
        // We are using 'SAFE' version of 'SLIST_FOREACH' which enables user to close the disconnected device in the callback
        SLIST_FOREACH_SAFE(uvc_stream, &p_uvc_host_driver->uvc_stream_list, list_entry, tusb_stream) {
            if (uvc_stream->constant.dev_hdl == event_msg->dev_gone.dev_hdl) {
                // The suddenly disconnected device was opened by this driver: pause the stream and inform user about this
                ESP_ERROR_CHECK(uvc_host_stream_pause(uvc_stream)); // This should never fail
                if (UVC_HOST_COMMON_CLIENT_HANDLING_ENABLED) {
                    uvc_notify_disconnected(uvc_stream); // uvc_host_handle_events() is not used in this mode
                } else {
                    // Transfers of this device can still wait to be returned in the next pass of the event handling,
                    // and the user could not close the stream in the callback. uvc_host_handle_events() informs the user
                    uvc_stream->single_thread.notify_disconnected = true;
                }
            }
        }
        break;
    }
#ifdef UVC_HOST_SUSPEND_RESUME_API_SUPPORTED
    case USB_HOST_CLIENT_EVENT_DEV_SUSPENDED: {
        ESP_LOGD(TAG, "Device suspended");
        // Find UVC pseudo-devices associated with this USB device and deliver suspend event to the user
        uvc_stream_t *uvc_stream;
        uvc_stream_t *t_uvc_stream;

        SLIST_FOREACH_SAFE(uvc_stream, &p_uvc_host_driver->uvc_stream_list, list_entry, t_uvc_stream) {
            if (uvc_stream->constant.dev_hdl == event_msg->dev_suspend_resume.dev_hdl) {
                // The suspended device was opened by this driver: suspend the device and inform user about this
                esp_err_t ret = uvc_host_device_suspended((uvc_host_stream_hdl_t) uvc_stream);
                // Make sure the device is connected, otherwise don't deliver suspend event
                if (ret != ESP_ERR_NOT_FOUND) {

                    // We will deliver the suspend event, if the uvc_host_device_suspended fails with other errors,
                    // as the usb_host_lib has already suspended the root port anyway
                    if (uvc_stream->constant.stream_cb) {
                        const uvc_host_stream_event_data_t suspend_event = {
                            .type = UVC_HOST_DEVICE_SUSPENDED,
                            .device_suspended_resumed.stream_hdl = (uvc_host_stream_hdl_t) uvc_stream,
                        };
                        uvc_stream->constant.stream_cb(&suspend_event, uvc_stream->constant.cb_arg);
                    }
                }

            }
        }
        break;
    }
    case USB_HOST_CLIENT_EVENT_DEV_RESUMED: {
        ESP_LOGD(TAG, "Device resumed");
        // Find UVC pseudo-devices associated with this USB device and deliver resume event to the user
        uvc_stream_t *uvc_stream;
        uvc_stream_t *t_uvc_stream;

        SLIST_FOREACH_SAFE(uvc_stream, &p_uvc_host_driver->uvc_stream_list, list_entry, t_uvc_stream) {
            if (uvc_stream->constant.dev_hdl == event_msg->dev_suspend_resume.dev_hdl) {
                // The resumed device was opened by this driver: just inform user about this,
                // streaming must be resumed (started) explicitly by the user
                if (uvc_stream->constant.stream_cb) {
                    const uvc_host_stream_event_data_t resume_event = {
                        .type = UVC_HOST_DEVICE_RESUMED,
                        .device_suspended_resumed.stream_hdl = (uvc_host_stream_hdl_t) uvc_stream,
                    };
                    uvc_stream->constant.stream_cb(&resume_event, uvc_stream->constant.cb_arg);
                }
            }
        }
        break;
    }
#endif // UVC_HOST_SUSPEND_RESUME_API_SUPPORTED
    default:
        assert(false);
        break;
    }
}

esp_err_t uvc_host_handle_events(unsigned long timeout)
{
    uvc_host_driver_t *uvc_obj = UVC_ATOMIC_LOAD(p_uvc_host_driver); // Make local copy of the driver's handle
    UVC_CHECK(uvc_obj, ESP_ERR_INVALID_STATE);
    ESP_RETURN_ON_FALSE(!UVC_HOST_COMMON_CLIENT_HANDLING_ENABLED,
                        ESP_ERR_INVALID_STATE,
                        TAG,
                        "All-clients handling enabled");

    ESP_LOGV(TAG, "USB UVC handling");
    // Get driver status
    EventBits_t events = xEventGroupGetBits(uvc_obj->driver_status);

    // If this is the first call to this function, we need to set the UVC_STARTED bit
    if ((events & UVC_STARTED) == 0) {
        xEventGroupSetBits(uvc_obj->driver_status, UVC_STARTED);
    }

    esp_err_t ret = usb_host_client_handle_events(uvc_obj->usb_client_hdl, timeout);

    // All transfers of disconnected devices have been returned now: inform the users
    uvc_stream_t *uvc_stream = SLIST_FIRST(&uvc_obj->uvc_stream_list);
    while (uvc_stream) {
        if (uvc_stream->single_thread.notify_disconnected) {
            uvc_stream->single_thread.notify_disconnected = false;
            uvc_notify_disconnected(uvc_stream);
            uvc_stream = SLIST_FIRST(&uvc_obj->uvc_stream_list); // Any stream could be closed in the callback: start over
        } else {
            uvc_stream = SLIST_NEXT(uvc_stream, list_entry);
        }
    }

    // check if the driver is being uninstalled
    events = xEventGroupGetBits(uvc_obj->driver_status);

    // We return ESP_FAIL to signal that the driver is being uninstalled
    // and we should stop handling events
    if (events & UVC_TEARDOWN) {
        xEventGroupSetBits(uvc_obj->driver_status, UVC_TEARDOWN_COMPLETE);
        ret = ESP_FAIL;
    }
    return ret;
}

/**
 * @brief UVC driver handling task
 *
 * @param[in] arg User's argument. Handle of a task that started this task.
 */
static void uvc_client_task(void *arg)
{
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    ESP_LOGD(TAG, "USB UVC handling start");
    // Start handling client's events
    while (uvc_host_handle_events(portMAX_DELAY) != ESP_FAIL) {
    }
    ESP_LOGD(TAG, "USB UVC handling stop");
    vTaskDelete(NULL);
}

/**
 * @brief Free USB transfers used by this device
 *
 * @note There can be no transfers in flight, at the moment of calling this function.
 * @param[in] uvc_stream Pointer to UVC stream
 */
static void uvc_transfers_free(uvc_stream_t *uvc_stream)
{
    assert(uvc_stream);
    for (unsigned i = 0; i < uvc_stream->constant.num_of_xfers; i++) {
        usb_host_transfer_free(uvc_stream->constant.xfers[i]);
    }
    free(uvc_stream->constant.xfers);
}

/**
 * @brief Allocate UVC transfers
 *
 * This function can allocate more memory than the caller requested.
 * The requested size is rounded up to integer multiple of MPS.
 *
 * @param[in] uvc_stream       Pointer to UVC stream
 * @param[in] num_of_transfers Number of USB transfers allocated for this stream
 * @param[in] transfer_size    Size of 1 USB transfer in bytes. If 0, the transfer size will be set to 4 times MPS
 * @param[in] ep_desc          Descriptor of the streaming endpoint
 * @return
 *     - ESP_OK:              Success
 *     - ESP_ERR_NO_MEM:      Not enough memory for transfers allocation
 *     - ESP_ERR_INVALID_ARG: Max packet size is invalid or ep_desc is NULL
 */
static esp_err_t uvc_transfers_allocate(uvc_stream_t *uvc_stream, unsigned num_of_transfers, size_t transfer_size, const usb_ep_desc_t *ep_desc)
{
    esp_err_t ret = ESP_OK;
    UVC_CHECK(ep_desc, ESP_ERR_INVALID_ARG);
    unsigned num_isoc_packets = 0;
    const bool is_isoc = (USB_EP_DESC_GET_XFERTYPE(ep_desc) == USB_BM_ATTRIBUTES_XFER_ISOC);
    uint16_t max_packet_size = USB_EP_DESC_GET_MPS(ep_desc);
    UVC_CHECK(max_packet_size > 0, ESP_ERR_INVALID_ARG);

    if (is_isoc) {
        // Multiply MPS by number of transactions in microframe: This is the minimum size we can request in IN transfer
        max_packet_size *= (USB_EP_DESC_GET_MULT(ep_desc) + 1);
    } else {
        uvc_stream->constant.bulk_mps = max_packet_size;
    }

    if (transfer_size == 0) {
        // If the caller doesn't specify transfer size, we will allocate 4 MPS buffer
        // This is a reasonable compromise between performance and memory consumption
        transfer_size = 4 * max_packet_size;
    }

    if (is_isoc) {
        // Divide the transfer data buffer into ISOC packets
        num_isoc_packets = usb_round_up_to_mps(transfer_size, max_packet_size) / max_packet_size;
    }

    // Make sure that we allocate size integer multiple of MPS buffer: This is required for all IN transfers
    transfer_size = usb_round_up_to_mps(transfer_size, max_packet_size);

    ESP_LOGI(TAG, "Allocating %d USB transfers for %s. Each: %zu bytes, %d ISOC packets, %d MPS",
             num_of_transfers, is_isoc ? "ISOC" : "BULK", transfer_size, num_isoc_packets, max_packet_size);

    // Allocate array of transfers
    uvc_stream->constant.xfers = malloc(num_of_transfers * sizeof(usb_transfer_t *));
    UVC_CHECK(uvc_stream->constant.xfers, ESP_ERR_NO_MEM);

    // Allocate and init all the transfers
    for (unsigned i = 0; i < num_of_transfers; i++) {
        ESP_GOTO_ON_ERROR(
            usb_host_transfer_alloc(transfer_size, num_isoc_packets, &uvc_stream->constant.xfers[i]),
            err, TAG, "Could not allocate USB transfers");

        uvc_stream->constant.num_of_xfers++;
        usb_transfer_t *this_transfer = uvc_stream->constant.xfers[i];
        this_transfer->device_handle = uvc_stream->constant.dev_hdl;
        this_transfer->context = uvc_stream;
        this_transfer->timeout_ms = 1000;
        this_transfer->bEndpointAddress = ep_desc->bEndpointAddress;

        if (is_isoc) {
            this_transfer->callback = isoc_transfer_callback;
            this_transfer->num_bytes = num_isoc_packets * max_packet_size;
            for (unsigned j = 0; j < num_isoc_packets; j++) {
                this_transfer->isoc_packet_desc[j].num_bytes = max_packet_size;
            }
        } else {
            this_transfer->callback = bulk_transfer_callback;
            this_transfer->num_bytes = transfer_size;
        }
    }
    return ESP_OK;

err:
    uvc_transfers_free(uvc_stream);
    return ret;
}

/**
 * @brief Helper function that releases resources claimed by UVC device
 *
 * Close underlying USB device, free device driver memory
 *
 * @note All interfaces claimed by this device must be release before calling this function
 * @param uvc_stream UVC stream handle to be removed
 */
static void uvc_device_remove(uvc_stream_t *uvc_stream)
{
    assert(uvc_stream);
    uvc_transfers_free(uvc_stream);
    uvc_frame_free(uvc_stream);
    // We don't check the error code of usb_host_device_close, as the close might fail, if someone else is still using the device (not all interfaces are released)
    usb_host_device_close(p_uvc_host_driver->usb_client_hdl, uvc_stream->constant.dev_hdl); // Gracefully continue on error
    free(uvc_stream);
}

/**
 * @brief Open USB device with requested VID/PID
 *
 * This function has two regular return paths:
 * 1. USB device with matching VID/PID/dev_addr is already opened by this driver: allocate new UVC device on top of the already opened USB device.
 * 2. USB device with matching VID/PID/dev_addr is NOT opened by this driver yet: poll USB connected devices until it is found.
 *
 * @note This function will block for timeout_ticks, if the device is not enumerated at the moment of calling this function.
 * @param[in]  dev_addr      Device address
 * @param[in]  vid           Vendor ID
 * @param[in]  pid           Product ID
 * @param[in]  timeout_ticks Connection timeout in FreeRTOS ticks
 * @param[out] dev           UVC device
 * @return
 *     - ESP_OK: Success - device opened
 *     - ESP_ERR_NOT_FOUND: Device not found in given timeout
 */
static esp_err_t uvc_find_and_open_usb_device(uint8_t dev_addr, uint16_t vid, uint16_t pid, TickType_t timeout_ticks, uvc_stream_t **dev)
{
    assert(p_uvc_host_driver);
    assert(dev);

    *dev = calloc(1, sizeof(uvc_stream_t));
    if (*dev == NULL) {
        return ESP_ERR_NO_MEM;
    }

    // First, check list of already opened UVC devices
    ESP_LOGD(TAG, "Checking list of opened USB devices");
    uvc_stream_t *uvc_stream;
    SLIST_FOREACH(uvc_stream, &p_uvc_host_driver->uvc_stream_list, list_entry) {
        const usb_device_desc_t *device_desc;
        usb_device_info_t dev_info;
        ESP_ERROR_CHECK(usb_host_device_info(uvc_stream->constant.dev_hdl, &dev_info));
        ESP_ERROR_CHECK(usb_host_get_device_descriptor(uvc_stream->constant.dev_hdl, &device_desc));
        if ((vid == device_desc->idVendor || vid == UVC_HOST_ANY_VID) &&
                (pid == device_desc->idProduct || pid == UVC_HOST_ANY_PID) &&
                (dev_addr == dev_info.dev_addr || dev_addr == UVC_HOST_ANY_DEV_ADDR)) {
            // Return path 1: t
            (*dev)->constant.dev_hdl = uvc_stream->constant.dev_hdl;
            return ESP_OK;
        }
    }

    // Second, poll connected devices until new device is connected or timeout
    TickType_t timeout = timeout_ticks;
    TimeOut_t connection_timeout;
    vTaskSetTimeOutState(&connection_timeout);

    ESP_LOGD(TAG, "Checking list of connected USB devices");
    do {
        uint8_t dev_addr_list[10];
        int num_of_devices;
        ESP_ERROR_CHECK(usb_host_device_addr_list_fill(sizeof(dev_addr_list), dev_addr_list, &num_of_devices));

        // Go through device address list and find the one we are looking for
        for (int i = 0; i < num_of_devices; i++) {
            usb_device_handle_t current_device;
            bool is_uvc_device = false;
            const usb_config_desc_t *config_desc = NULL;

            // Open USB device
            if (usb_host_device_open(p_uvc_host_driver->usb_client_hdl, dev_addr_list[i], &current_device) != ESP_OK) {
                continue; // In case we failed to open this device, continue with next one in the list
            }
            // Skip non-UVC devices
            if (usb_host_get_active_config_descriptor(current_device, &config_desc) == ESP_OK) {
                is_uvc_device = uvc_desc_is_uvc_device(config_desc);
            }
            if (is_uvc_device) {
                assert(current_device);
                const usb_device_desc_t *device_desc;
                ESP_ERROR_CHECK(usb_host_get_device_descriptor(current_device, &device_desc));
                if ((vid == device_desc->idVendor || vid == UVC_HOST_ANY_VID) &&
                        (pid == device_desc->idProduct || pid == UVC_HOST_ANY_PID) &&
                        (dev_addr == dev_addr_list[i] || dev_addr == UVC_HOST_ANY_DEV_ADDR)) {
                    // Return path 2:
                    (*dev)->constant.dev_hdl = current_device;
                    return ESP_OK;
                }
            }
            usb_host_device_close(p_uvc_host_driver->usb_client_hdl, current_device);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    } while (xTaskCheckForTimeOut(&connection_timeout, &timeout) == pdFALSE);

    // Timeout was reached, clean-up
    free(*dev);
    *dev = NULL;
    return ESP_ERR_NOT_FOUND;
}

/**
 * @brief Send SetInterface USB command to the camera
 *
 * @note Only for ISOC streams
 * @param[in] stream_hdl UVC stream handle
 * @param[in] stream_on  true: Set streaming alternate interface. false: Set alternative setting to 0
 * @return
 *     - ESP_OK: Success
 *     - Other:  CTRL transfer error
 */
static inline esp_err_t uvc_set_interface(uvc_host_stream_hdl_t stream_hdl, bool stream_on)
{
    return uvc_host_usb_ctrl(
               stream_hdl,
               USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_STANDARD | USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
               USB_B_REQUEST_SET_INTERFACE,
               stream_on ? stream_hdl->constant.bAlternateSetting : 0,
               stream_hdl->constant.bInterfaceNumber,
               0,
               NULL);
}

/**
 * @brief Select and claim the alternate setting that fits a given payload size
 *
 * @param[in]  uvc_stream      Stream whose bInterfaceNumber is already resolved
 * @param[in]  max_payload     Largest payload the chosen endpoint may have to carry
 * @param[in]  already_claimed Release the currently claimed alternate setting first
 * @param[out] ep_desc_ret     Endpoint descriptor of the selected alternate setting
 * @return
 *     - ESP_OK:              Alternate setting selected and claimed
 *     - ESP_ERR_INVALID_ARG: Input parameter is NULL
 *     - ESP_ERR_NOT_FOUND:   No alternate setting fits max_payload
 *     - Other:               Error during interface claim
 */
static esp_err_t uvc_select_alt_setting(uvc_stream_t *uvc_stream, uint32_t max_payload,
                                        bool already_claimed, const usb_ep_desc_t **ep_desc_ret)
{
    UVC_CHECK(uvc_stream && ep_desc_ret, ESP_ERR_INVALID_ARG);

    const usb_config_desc_t *cfg_desc;
    const usb_intf_desc_t *intf_desc;
    const usb_ep_desc_t *ep_desc;

    ESP_RETURN_ON_ERROR(
        usb_host_get_active_config_descriptor(uvc_stream->constant.dev_hdl, &cfg_desc),
        TAG, "Could not read the active configuration descriptor");
    /* The host IN FIFO is the hard ceiling whatever the camera asks for. */
    const uint32_t capped_payload = MIN(max_payload, (uint32_t)MAX_MPS_IN);
    if (capped_payload != max_payload) {
        ESP_LOGW(TAG, "Negotiated payload %"PRIu32" B exceeds the host IN FIFO, capping at %d B",
                 max_payload, MAX_MPS_IN);
    }

    ESP_RETURN_ON_ERROR(
        uvc_desc_get_streaming_intf_and_ep(cfg_desc, uvc_stream->constant.bInterfaceNumber,
                                           capped_payload, &intf_desc, &ep_desc),
        TAG, "No alternate setting of interface %d carries %"PRIu32" B",
        uvc_stream->constant.bInterfaceNumber, capped_payload);

    *ep_desc_ret = ep_desc;

    if (already_claimed) {
        if (intf_desc->bAlternateSetting == uvc_stream->constant.bAlternateSetting) {
            return ESP_OK;   // Already on the right one
        }
        ESP_LOGI(TAG, "Alternate setting %d -> %d to match negotiated payload %"PRIu32" B",
                 uvc_stream->constant.bAlternateSetting, intf_desc->bAlternateSetting, capped_payload);
        usb_host_interface_release(p_uvc_host_driver->usb_client_hdl,
                                   uvc_stream->constant.dev_hdl,
                                   uvc_stream->constant.bInterfaceNumber);
    }

    ESP_RETURN_ON_ERROR(
        usb_host_interface_claim(p_uvc_host_driver->usb_client_hdl,
                                 uvc_stream->constant.dev_hdl,
                                 intf_desc->bInterfaceNumber,
                                 intf_desc->bAlternateSetting),
        TAG, "Could not claim streaming interface %d-%d",
        intf_desc->bInterfaceNumber, intf_desc->bAlternateSetting);

    uvc_stream->constant.bAlternateSetting = intf_desc->bAlternateSetting;
    uvc_stream->constant.bEndpointAddress  = ep_desc->bEndpointAddress;
    return ESP_OK;
}

/**
 * @brief Find and claim interface for selected frame format
 *
 * @param[in]  uvc_stream  Pointer to UVC stream
 * @param[in]  uvc_index   Index of UVC function you want to use
 * @param[in]  vs_format   Desired frame format
 * @param[out] ep_desc_ret EP descriptor for this stream
 * @return
 *     - ESP_OK:              Success, interface found and claimed
 *     - ESP_ERR_INVALID_ARG: Input parameter is NULL
 *     - ESP_ERR_NOT_FOUND:   Selected format was not found
 *     - Other:               Error during interface claim
 */
static esp_err_t uvc_claim_interface(uvc_stream_t *uvc_stream, uint8_t uvc_index, const uvc_host_stream_format_t *vs_format, const usb_ep_desc_t **ep_desc_ret)
{
    UVC_CHECK(uvc_stream && vs_format && ep_desc_ret, ESP_ERR_INVALID_ARG);

    const usb_config_desc_t *cfg_desc;
    ESP_ERROR_CHECK(usb_host_get_active_config_descriptor(uvc_stream->constant.dev_hdl, &cfg_desc));

    // Find UVC USB function with desired index
    uint16_t bcdUVC = 0;
    uint8_t bInterfaceNumber = 0;

    ESP_RETURN_ON_ERROR(
        uvc_desc_get_streaming_interface_num(cfg_desc, uvc_index, vs_format, &bcdUVC, &bInterfaceNumber),
        TAG, "Could not find frame format %dx%d@%2.1fFPS",
        vs_format->h_res, vs_format->v_res, vs_format->fps);

    // Unit and terminal controls are addressed to the VideoControl interface, not to the
    // VideoStreaming interface claimed below. Resolve it once here.
    const uvc_vc_header_desc_t *vc_header = uvc_desc_get_control_interface_header(
                                                cfg_desc, uvc_index, &uvc_stream->constant.bControlInterfaceNumber);
    ESP_RETURN_ON_FALSE(vc_header, ESP_ERR_NOT_FOUND, TAG,
                        "Could not find VideoControl interface of UVC function %d", uvc_index);

    // Save all constant information about the UVC stream
    uvc_stream->constant.bInterfaceNumber  = bInterfaceNumber;
    uvc_stream->constant.bcdUVC            = bcdUVC;
    uvc_stream->constant.uvc_index         = uvc_index;

    return uvc_select_alt_setting(uvc_stream, MAX_MPS_IN, false, ep_desc_ret);
}

esp_err_t uvc_host_install(const uvc_host_driver_config_t *driver_config)
{
    UVC_CHECK(!UVC_ATOMIC_LOAD(p_uvc_host_driver), ESP_ERR_INVALID_STATE);
    const bool host_uses_common_handling = UVC_HOST_COMMON_CLIENT_HANDLING_ENABLED;

    // In case user did not provide driver_config, use default settings
    const uvc_host_driver_config_t default_driver_config = {
        .driver_task_stack_size = 5 * 1024,
        .driver_task_priority = 5,
        .xCoreID = tskNO_AFFINITY,
        .create_background_task = !host_uses_common_handling,
    };
    if (driver_config == NULL) {
        driver_config = &default_driver_config;
    }

    // Allocate all we need for this driver
    esp_err_t ret;
    uvc_host_driver_t *uvc_obj = heap_caps_calloc(1, sizeof(uvc_host_driver_t), MALLOC_CAP_DEFAULT);
    EventGroupHandle_t driver_status = xEventGroupCreate();
    SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
    SemaphoreHandle_t ctrl_mutex = xSemaphoreCreateMutex();
    SemaphoreHandle_t ctrl_sem = xSemaphoreCreateBinary();
    usb_transfer_t *ctrl_xfer = NULL;
    usb_host_transfer_alloc(64, 0, &ctrl_xfer); // Worst case HS MPS
    TaskHandle_t driver_task_h = NULL;
    usb_host_client_handle_t usb_client = NULL;

    // Common mode cannot also create a private background task
    if (host_uses_common_handling && driver_config->create_background_task) {
        ret = ESP_ERR_INVALID_ARG;
        goto err;
    }

    if (driver_config->create_background_task) {
        xTaskCreatePinnedToCore(
            uvc_client_task, "USB-UVC", driver_config->driver_task_stack_size, NULL,
            driver_config->driver_task_priority, &driver_task_h, driver_config->xCoreID);
    }

    if (uvc_obj == NULL || (driver_task_h == NULL && driver_config->create_background_task) || driver_status == NULL ||
            mutex == NULL || ctrl_mutex == NULL || ctrl_xfer == NULL || ctrl_sem == NULL) {
        ret = ESP_ERR_NO_MEM;
        goto err;
    }

    // Register USB Host client
    const usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 3,
        .async.client_event_callback = usb_event_cb,
        .async.callback_arg = NULL
    };
    ESP_GOTO_ON_ERROR(usb_host_client_register(&client_config, &usb_client), err, TAG, "Failed to register USB host client");

    // Initialize UVC driver structure
    SLIST_INIT(&(uvc_obj->uvc_stream_list));
    uvc_obj->driver_status = driver_status;
    uvc_obj->open_close_mutex = mutex;
    uvc_obj->ctrl_mutex = ctrl_mutex;
    uvc_obj->usb_client_hdl = usb_client;
    uvc_obj->ctrl_transfer = ctrl_xfer;
    uvc_obj->ctrl_transfer->context = ctrl_sem;
    uvc_obj->ctrl_transfer->bEndpointAddress = 0;
    uvc_obj->ctrl_transfer->timeout_ms = 5000;
    uvc_obj->ctrl_transfer->callback = ctrl_xfer_cb;
    uvc_obj->user_cb = driver_config->event_cb;
    uvc_obj->user_ctx = driver_config->user_ctx;
    // Publish the driver only if no parallel install won the race
    if (!UVC_ATOMIC_SET_IF_NULL(p_uvc_host_driver, uvc_obj)) {
        ret = ESP_ERR_INVALID_STATE;
        goto err;
    }

    // Everything OK: Start UVC-Driver task and return
    if (driver_task_h) {
        xTaskNotifyGive(driver_task_h);
    }
    return ESP_OK;
err: // Clean-up
    // Deregister only if client registration already succeeded
    if (usb_client != NULL) {
        usb_host_client_deregister(usb_client);
    }
    free(uvc_obj);
    if (driver_status) {
        vEventGroupDelete(driver_status);
    }
    if (driver_task_h) {
        vTaskDelete(driver_task_h);
    }
    if (mutex) {
        vSemaphoreDelete(mutex);
    }
    if (ctrl_mutex) {
        vSemaphoreDelete(ctrl_mutex);
    }
    if (ctrl_xfer) {
        usb_host_transfer_free(ctrl_xfer);
    }
    if (ctrl_sem) {
        vSemaphoreDelete(ctrl_sem);
    }
    return ret;
}

esp_err_t uvc_host_uninstall()
{
    esp_err_t ret;
    uvc_host_driver_t *uvc_obj = UVC_ATOMIC_LOAD(p_uvc_host_driver); // Save Driver's handle to temporary handle
    UVC_CHECK(uvc_obj, ESP_ERR_INVALID_STATE);

    xSemaphoreTake(uvc_obj->open_close_mutex, portMAX_DELAY); // Wait for all open/close calls to finish
    xSemaphoreTake(uvc_obj->ctrl_mutex, portMAX_DELAY); // Wait for all CTRL transfers to finish

    UVC_ENTER_CRITICAL();
    if (SLIST_EMPTY(&uvc_obj->uvc_stream_list)) { // Check that device list is empty (all devices closed)
        p_uvc_host_driver = NULL; // NULL static driver pointer: No open/close calls form this point
    } else {
        ret = ESP_ERR_INVALID_STATE;
        UVC_EXIT_CRITICAL();
        goto unblock;
    }
    UVC_EXIT_CRITICAL();

    // Per-client mode must stop and join the private UVC task before uninstall continues
    if (!UVC_HOST_COMMON_CLIENT_HANDLING_ENABLED) {
        // Signal to UVC task to stop, unblock it and wait for its deletion
        xEventGroupSetBits(uvc_obj->driver_status, UVC_TEARDOWN);
        usb_host_client_unblock(uvc_obj->usb_client_hdl);
        taskYIELD(); // Give the now unblocked UVC handling task a chance to run

        EventBits_t driver_status = xEventGroupGetBits(uvc_obj->driver_status);
        // Wait only if the background task had already started
        if (driver_status & UVC_STARTED) {
            // Wait for the UVC task to finish
            ESP_GOTO_ON_FALSE(
                xEventGroupWaitBits(uvc_obj->driver_status, UVC_TEARDOWN_COMPLETE, pdFALSE, pdFALSE, pdMS_TO_TICKS(100)),
                ESP_ERR_NOT_FINISHED, unblock, TAG, "Timeout waiting for UVC_TEARDOWN_COMPLETE");
        }
    }

    // Common mode deregisters directly; on failure restore the published driver and abort uninstall
    ESP_LOGD(TAG, "Deregistering client");
    if (UVC_HOST_COMMON_CLIENT_HANDLING_ENABLED) {
        ret = usb_host_client_deregister(uvc_obj->usb_client_hdl);
        // Restore the published driver if common-mode deregistration fails
        if (ret != ESP_OK) {
            __atomic_store_n(&p_uvc_host_driver, uvc_obj, __ATOMIC_SEQ_CST);
            goto unblock;
        }
    } else {
        ESP_ERROR_CHECK(usb_host_client_deregister(uvc_obj->usb_client_hdl));
    }

    // Free remaining resources and return
    vEventGroupDelete(uvc_obj->driver_status);
    xSemaphoreGive(uvc_obj->open_close_mutex);
    vSemaphoreDelete(uvc_obj->open_close_mutex);
    xSemaphoreGive(uvc_obj->ctrl_mutex);
    vSemaphoreDelete(uvc_obj->ctrl_mutex);
    vSemaphoreDelete(uvc_obj->ctrl_transfer->context);
    usb_host_transfer_free(uvc_obj->ctrl_transfer);
    free(uvc_obj);
    return ESP_OK;

unblock:
    xSemaphoreGive(uvc_obj->open_close_mutex);
    xSemaphoreGive(uvc_obj->ctrl_mutex);
    return ret;
}

/**
 * @brief Saves format to stream handle and all its frame buffers
 *
 * @param[in] uvc_stream Stream handle
 * @param[in] vs_format  Format to save
 * @param[in] dwMaxVideoFrameSize Maximum video frame size of this format
 * @param[in] dwMaxPayloadTransferSize Maximum bulk payload size of this format
 */
static void uvc_format_save(uvc_stream_t *uvc_stream, const uvc_host_stream_format_t *vs_format,
                            uint32_t dwMaxVideoFrameSize, uint32_t dwMaxPayloadTransferSize)
{
    assert(uvc_stream && vs_format);

    UVC_ENTER_CRITICAL();
    // Save to video format to this stream
    memcpy((uvc_host_stream_format_t *)&uvc_stream->dynamic.vs_format, vs_format, sizeof(uvc_host_stream_format_t));
    uvc_stream->dynamic.dwMaxVideoFrameSize = dwMaxVideoFrameSize;
    uvc_stream->dynamic.dwMaxPayloadTransferSize = dwMaxPayloadTransferSize;
    UVC_EXIT_CRITICAL();

    // Save to all frame buffers
    assert(uvc_frame_are_all_returned(uvc_stream));
    uvc_frame_format_update(uvc_stream, vs_format);
}
esp_err_t uvc_host_stream_open(const uvc_host_stream_config_t *stream_config, int timeout, uvc_host_stream_hdl_t *stream_hdl_ret)
{
    esp_err_t ret;
    UVC_CHECK(UVC_ATOMIC_LOAD(p_uvc_host_driver), ESP_ERR_INVALID_STATE);
    UVC_CHECK(stream_config, ESP_ERR_INVALID_ARG);
    UVC_CHECK(stream_hdl_ret, ESP_ERR_INVALID_ARG);

    // Validate user-provided frame buffers configuration
    if (stream_config->advanced.user_frame_buffers != NULL) {
        UVC_CHECK(stream_config->advanced.number_of_frame_buffers > 0, ESP_ERR_INVALID_ARG);
        UVC_CHECK(stream_config->advanced.frame_size > 0, ESP_ERR_INVALID_ARG);
        // Verify that all user-provided buffers are not NULL
        for (int i = 0; i < stream_config->advanced.number_of_frame_buffers; i++) {
            if (stream_config->advanced.user_frame_buffers[i] == NULL) {
                ESP_LOGE(TAG, "User-provided frame buffer[%d] is NULL", i);
                return ESP_ERR_INVALID_ARG;
            }
        }
    }

    uvc_stream_t *uvc_stream;
    xSemaphoreTake(p_uvc_host_driver->open_close_mutex, portMAX_DELAY);

    // Find underlying USB device
    ret = uvc_find_and_open_usb_device(stream_config->usb.dev_addr, stream_config->usb.vid, stream_config->usb.pid, timeout, &uvc_stream);
    if (ESP_OK != ret) {
        goto not_found;
    }

    // Find the streaming interface and endpoint and claim it
    const usb_ep_desc_t *ep_desc;
    ESP_GOTO_ON_ERROR(
        uvc_claim_interface(uvc_stream, stream_config->usb.uvc_stream_index, &stream_config->vs_format, &ep_desc),
        claim_err, TAG, "Could not find/claim streaming interface");
    ESP_LOGD(TAG, "Claimed interface index %d with MPS %d", uvc_stream->constant.bInterfaceNumber, USB_EP_DESC_GET_MPS(ep_desc));

    /*
    * Although not strictly required by the UVC specification, some UVC ISOC
    * cameras require explicitly entering the NOT STREAMING state by setting
    * the interface's Alternate Setting to 0.
    */
    if (uvc_stream->constant.bAlternateSetting != 0) {
        // We do not check return code here on purpose. We can silently continue
        uvc_set_interface(uvc_stream, false);
    }

    // Note: The maximum frame size (dwMaxVideoFrameSize) is not provided in the device descriptors.
    // Instead, it is retrieved via a negotiation process that involves:
    //   1. Setting the desired video format on the camera.
    //   2. Receiving the negotiation result, which includes the maximum supported frame size (dwMaxVideoFrameSize).
    //
    // Important: This negotiation only computes the potential maximum frame size.
    // The selected video frame format is not committed until uvc_host_stream_start() is executed.
    // Negotiate the frame format
    uvc_vs_ctrl_t vs_result;
    uvc_host_stream_format_t real_format;
    memcpy(&real_format, &stream_config->vs_format, sizeof(uvc_host_stream_format_t)); // Memcpy to avoid overwriting the original format
    ESP_GOTO_ON_ERROR(
        uvc_host_stream_control_probe(uvc_stream, &real_format, &vs_result),
        err, TAG, "Failed to negotiate requested Video Stream format");

    /* Now that the camera has said how much it will actually send per microframe, re-select
     * the alternate setting to match. uvc_claim_interface() could only cap on MAX_MPS_IN and
     * takes the largest endpoint the target supports.
     *
     * Isochronous only. bAlternateSetting == 0 is how this driver spells "bulk stream"
     * throughout, and a bulk streaming interface has no alternate settings to choose
     * between, so re-selecting there could only re-derive what open already claimed. */
    if (uvc_stream->constant.bAlternateSetting != 0 && vs_result.dwMaxPayloadTransferSize > 0) {
        ESP_GOTO_ON_ERROR(
            uvc_select_alt_setting(uvc_stream, vs_result.dwMaxPayloadTransferSize, true, &ep_desc),
            err, TAG, "Could not match the alternate setting to the negotiated payload");
    }

    // Allocate USB transfers
    ESP_GOTO_ON_ERROR(
        uvc_transfers_allocate(uvc_stream, stream_config->advanced.number_of_urbs, stream_config->advanced.urb_size, ep_desc),
        err, TAG,);
    // Allocate Frame buffers
    ESP_GOTO_ON_ERROR(
        uvc_frame_allocate(
            uvc_stream,
            stream_config->advanced.number_of_frame_buffers,
            stream_config->advanced.frame_size ? stream_config->advanced.frame_size : vs_result.dwMaxVideoFrameSize,
            stream_config->advanced.frame_heap_caps,
            stream_config->advanced.user_frame_buffers),
        err, TAG,);

    // Save info
    uvc_format_save(uvc_stream, &real_format, vs_result.dwMaxVideoFrameSize, vs_result.dwMaxPayloadTransferSize);
    uvc_stream->constant.stream_cb = stream_config->event_cb;
    uvc_stream->constant.frame_cb = stream_config->frame_cb;
    uvc_stream->constant.cb_arg = stream_config->user_ctx;

    // Everything OK, add the device into list
    UVC_ENTER_CRITICAL();
    SLIST_INSERT_HEAD(&p_uvc_host_driver->uvc_stream_list, uvc_stream, list_entry);
    UVC_EXIT_CRITICAL();
    *stream_hdl_ret = (uvc_host_stream_hdl_t)uvc_stream;
    xSemaphoreGive(p_uvc_host_driver->open_close_mutex);
    return ESP_OK;

err:
    usb_host_interface_release(p_uvc_host_driver->usb_client_hdl, uvc_stream->constant.dev_hdl, uvc_stream->constant.bInterfaceNumber);
claim_err:
    uvc_device_remove(uvc_stream); // Including transfers and frames free
not_found:
    xSemaphoreGive(p_uvc_host_driver->open_close_mutex);
    *stream_hdl_ret = NULL;
    return ret;
}

esp_err_t uvc_host_stream_close(uvc_host_stream_hdl_t stream_hdl)
{
    UVC_CHECK(UVC_ATOMIC_LOAD(p_uvc_host_driver), ESP_ERR_INVALID_STATE);
    UVC_CHECK(stream_hdl, ESP_ERR_INVALID_ARG);

    esp_err_t ret = ESP_OK;
    xSemaphoreTake(p_uvc_host_driver->open_close_mutex, portMAX_DELAY);

    // Make sure that the device is in the devices list (that it is not already closed)
    uvc_stream_t *uvc_stream;
    bool device_found = false;
    UVC_ENTER_CRITICAL();
    SLIST_FOREACH(uvc_stream, &p_uvc_host_driver->uvc_stream_list, list_entry) {
        if (uvc_stream == (uvc_stream_t *)stream_hdl) {
            device_found = true;
            break;
        }
    }
    UVC_EXIT_CRITICAL();

    // Device was not found in the uvc_stream_list; it was already closed, return OK
    if (!device_found) {
        ret = ESP_OK;
        goto exit;
    }

    if (UVC_ATOMIC_LOAD(uvc_stream->dynamic.streaming)) {
        uvc_host_stream_stop(stream_hdl);
    }

    if (!uvc_frame_are_all_returned(uvc_stream)) {
        vTaskDelay(pdMS_TO_TICKS(70)); // Wait 70ms so the user can return all frames
        if (!uvc_frame_are_all_returned(uvc_stream)) {
            ESP_LOGW(TAG, "Not all frames are returned, cannot close!");
            ret = ESP_ERR_INVALID_STATE;
            goto exit;
        }
    }

    // Release all interfaces
    // ESP_ERR_INVALID_STATE means that some transfers are still in flight. This happens when the device stops responding.
    // The transfers must not be freed in this state and the device could not be closed either: give them time to finish.
    // The endpoint is not halted here, because usb_host_endpoint_halt() can block forever on an unresponsive device.
    // usb_host_interface_release() can block for several ticks too, so the elapsed time is limited, not the number of retries.
    esp_err_t release_ret;
    TickType_t ticks_to_wait = pdMS_TO_TICKS(UVC_INTERFACE_RELEASE_TIMEOUT_MS);
    TimeOut_t release_timeout;
    vTaskSetTimeOutState(&release_timeout);
    while (true) {
        release_ret = usb_host_interface_release(p_uvc_host_driver->usb_client_hdl, uvc_stream->constant.dev_hdl, uvc_stream->constant.bInterfaceNumber);
        if (release_ret != ESP_ERR_INVALID_STATE || xTaskCheckForTimeOut(&release_timeout, &ticks_to_wait) == pdTRUE) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(UVC_INTERFACE_RELEASE_RETRY_MS));
    }
    if (release_ret == ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Transfers are still in flight, cannot close!");
        ret = ESP_ERR_INVALID_STATE;
        goto exit; // The stream stays open, the user can try to close it again
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(release_ret);

    UVC_ENTER_CRITICAL();
    SLIST_REMOVE(&p_uvc_host_driver->uvc_stream_list, uvc_stream, uvc_host_stream_s, list_entry);
    UVC_EXIT_CRITICAL();

    uvc_device_remove(uvc_stream);

exit:
    xSemaphoreGive(p_uvc_host_driver->open_close_mutex);
    return ret;
}

static esp_err_t uvc_clear_endpoint_feature(uvc_host_stream_hdl_t stream_hdl)
{
    usb_host_endpoint_halt(stream_hdl->constant.dev_hdl, stream_hdl->constant.bEndpointAddress);
    usb_host_endpoint_flush(stream_hdl->constant.dev_hdl, stream_hdl->constant.bEndpointAddress);

#ifdef USB_HOST_RESET_ENDPOINT_PID_SUPPORTED
    // The ClearFeature(ENDPOINT_HALT) request below reinitializes the device endpoint's data toggle
    // to DATA0 (USB 2.0 §9.4.5): resync the host-side data toggle while the endpoint is still halted
    usb_host_endpoint_reset_data_toggle(stream_hdl->constant.dev_hdl, stream_hdl->constant.bEndpointAddress);
#endif // USB_HOST_RESET_ENDPOINT_PID_SUPPORTED
    usb_host_endpoint_clear(stream_hdl->constant.dev_hdl, stream_hdl->constant.bEndpointAddress);

    return uvc_host_usb_ctrl(
               stream_hdl,
               USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_STANDARD | USB_BM_REQUEST_TYPE_RECIP_ENDPOINT,
               USB_B_REQUEST_CLEAR_FEATURE,
               0, // 0 means HALT
               stream_hdl->constant.bEndpointAddress,
               0,
               NULL);
}

esp_err_t uvc_host_stream_start(uvc_host_stream_hdl_t stream_hdl)
{
    UVC_CHECK(stream_hdl, ESP_ERR_INVALID_ARG);
    UVC_ENTER_CRITICAL();
    UVC_CHECK_FROM_CRIT(stream_hdl->dynamic.streaming == false, ESP_ERR_INVALID_STATE);
    const uvc_host_stream_format_t format = stream_hdl->dynamic.vs_format;
    UVC_EXIT_CRITICAL();

    // 1. Negotiate and commit the frame format
    // @see USB UVC specification ver 1.5, figure 4-1
    ESP_RETURN_ON_ERROR(
        uvc_host_stream_control_commit(stream_hdl, &format),
        TAG, "Failed to negotiate requested Video Stream format");
    vTaskDelay(pdMS_TO_TICKS(10)); // Some cameras need delay between format Commit and SetInterface

    // 2. Send command to the camera to start streaming: ISOC only
    if (stream_hdl->constant.bAlternateSetting != 0) {
        ESP_RETURN_ON_ERROR(
            uvc_set_interface(stream_hdl, true),
            TAG, "Could not Set Interface %d-%d", stream_hdl->constant.bInterfaceNumber, stream_hdl->constant.bAlternateSetting);
    }

    // 3. Unpause: Submit all URBs
    ESP_RETURN_ON_ERROR(
        uvc_host_stream_unpause(stream_hdl),
        TAG, "Could not unpause the stream");

    return ESP_OK;
}

esp_err_t uvc_host_stream_format_select(uvc_host_stream_hdl_t stream_hdl, uvc_host_stream_format_t *format)
{
    esp_err_t ret = ESP_OK;
    UVC_CHECK(stream_hdl && format, ESP_ERR_INVALID_ARG);

    // In case the stream is streaming when format change is requested,
    // we must stop the stream, reconfigure it and restart again
    const bool restart_required = UVC_ATOMIC_LOAD(stream_hdl->dynamic.streaming);
    if (restart_required) {
        ret = uvc_host_stream_stop(stream_hdl);
        if (ret != ESP_OK) {
            return ret;
        }
    }

    // Allow partial format change
    // If the user does not provide resolution/format, we use the **current one**
    // If the user does not provide FPS, we use the **default one**
    if (format->h_res == 0 || format->v_res == 0) {
        UVC_ENTER_CRITICAL();
        format->h_res = stream_hdl->dynamic.vs_format.h_res;
        format->v_res = stream_hdl->dynamic.vs_format.v_res;
        UVC_EXIT_CRITICAL();
    }

    if (format->format == UVC_VS_FORMAT_DEFAULT) {
        format->format = UVC_ATOMIC_LOAD(stream_hdl->dynamic.vs_format.format);
    }

    uvc_vs_ctrl_t vs_result;
    ESP_GOTO_ON_ERROR(
        uvc_host_stream_control_probe(stream_hdl, format, &vs_result),
        bailout, TAG, "Failed to negotiate requested Video Stream format");
    uvc_format_save(stream_hdl, format, vs_result.dwMaxVideoFrameSize, vs_result.dwMaxPayloadTransferSize);

bailout:
    if (restart_required) {
        ret |= uvc_host_stream_start(stream_hdl);
    }
    return ret;
}

esp_err_t uvc_host_stream_format_get(uvc_host_stream_hdl_t stream_hdl, uvc_host_stream_format_t *format)
{
    UVC_CHECK(stream_hdl && format, ESP_ERR_INVALID_ARG);
    UVC_ENTER_CRITICAL();
    memcpy(format, &stream_hdl->dynamic.vs_format, sizeof(uvc_host_stream_format_t));
    UVC_EXIT_CRITICAL();
    return ESP_OK;
}

esp_err_t uvc_host_buf_info_get(uvc_host_stream_hdl_t stream_hdl, uvc_host_buf_info_t *buf_info)
{
    UVC_CHECK(stream_hdl && buf_info, ESP_ERR_INVALID_ARG);
    buf_info->dwMaxVideoFrameSize = UVC_ATOMIC_LOAD(stream_hdl->dynamic.dwMaxVideoFrameSize);
    return ESP_OK;
}

esp_err_t uvc_host_stream_stop(uvc_host_stream_hdl_t stream_hdl)
{
    UVC_CHECK(stream_hdl, ESP_ERR_INVALID_ARG);

    ESP_RETURN_ON_ERROR(uvc_host_stream_pause(stream_hdl), TAG, "Could not pause the stream");

    //@todo this is not a clean solution
    // Note: Increased from 50ms to 100ms until proper fix is implemented
    vTaskDelay(pdMS_TO_TICKS(100)); // Wait for all transfers to finish

    if (stream_hdl->constant.bAlternateSetting != 0) { // if (is_isoc_stream)
        // ISOC streams are stopped by setting alternate interface 0
        return uvc_set_interface(stream_hdl, false);
    } else {
        // BULK streams are stopped by halting the endpoint
        return uvc_clear_endpoint_feature(stream_hdl);
    }
}

esp_err_t uvc_host_stream_pause(uvc_host_stream_hdl_t stream_hdl)
{
    UVC_CHECK(stream_hdl, ESP_ERR_INVALID_ARG);

    // We do not cancel the ongoing transfers here, it is not supported by USB Host Library
    // By setting stream_hdl->dynamic.streaming = false; no frame callbacks will be called and the transfer can gracefully finish
    UVC_ENTER_CRITICAL();
    UVC_CHECK_FROM_CRIT(stream_hdl->dynamic.streaming, ESP_OK); // Return immediately if already paused
    stream_hdl->dynamic.streaming = false;
    uvc_host_frame_t *current_frame = stream_hdl->dynamic.current_frame;
    stream_hdl->dynamic.current_frame = NULL;
    UVC_EXIT_CRITICAL();

    if (current_frame) {
        uvc_host_frame_return(stream_hdl, current_frame);
    }

    return ESP_OK;
}

esp_err_t uvc_host_stream_unpause(uvc_host_stream_hdl_t stream_hdl)
{
    UVC_CHECK(stream_hdl, ESP_ERR_INVALID_ARG);
    esp_err_t ret = ESP_OK;

    UVC_ENTER_CRITICAL();
    UVC_CHECK_FROM_CRIT(!stream_hdl->dynamic.streaming, ESP_ERR_INVALID_STATE);
    stream_hdl->dynamic.streaming = true;
    // Start of Frame is detected when received FrameID != current_frame_id
    // We set current_frame_id to illegal value (FrameID can be 0 or 1) so we catch SoF of the very first frame
    stream_hdl->single_thread.current_frame_id = 2;
    stream_hdl->single_thread.next_bulk_packet = UVC_STREAM_BULK_PACKET_SOF;
    stream_hdl->single_thread.bulk_payload_bytes_left = 0;
    stream_hdl->single_thread.bulk_payload_resync = false;
    stream_hdl->single_thread.bulk_payload_frame_end = false;
    UVC_EXIT_CRITICAL();

    for (int i = 0; i < stream_hdl->constant.num_of_xfers; i++) {
        ESP_GOTO_ON_ERROR(
            usb_host_transfer_submit(stream_hdl->constant.xfers[i]),
            stop_stream, TAG, "Could not submit transfer %d", i);
    }
    return ret;

stop_stream:
    uvc_host_stream_pause(stream_hdl);
    return ret;
}

static void ctrl_xfer_cb(usb_transfer_t *transfer)
{
    ESP_LOGD(TAG, "ctrl xfer cb");
    assert(transfer->context);
    xSemaphoreGive((SemaphoreHandle_t)transfer->context);
}

esp_err_t uvc_host_usb_ctrl(uvc_host_stream_hdl_t stream_hdl, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, uint16_t wLength, uint8_t *data)
{
    UVC_CHECK(stream_hdl, ESP_ERR_INVALID_ARG);
    if (wLength > 0) {
        UVC_CHECK(data, ESP_ERR_INVALID_ARG);
    }
    /* The data buffer size must account for the payload and the setup packet, which share it */
    UVC_CHECK(p_uvc_host_driver->ctrl_transfer->data_buffer_size >= wLength + sizeof(usb_setup_packet_t),
              ESP_ERR_INVALID_SIZE);

    esp_err_t ret;

    // Take Mutex and fill the CTRL request
    BaseType_t taken = xSemaphoreTake(p_uvc_host_driver->ctrl_mutex, pdMS_TO_TICKS(5000));
    if (!taken) {
        return ESP_ERR_TIMEOUT;
    }
    usb_setup_packet_t *req = (usb_setup_packet_t *)(p_uvc_host_driver->ctrl_transfer->data_buffer);
    uint8_t *start_of_data = (uint8_t *)req + sizeof(usb_setup_packet_t);
    req->bmRequestType = bmRequestType;
    req->bRequest = bRequest;
    req->wValue = wValue;
    req->wIndex = wIndex;
    req->wLength = wLength;

    // Bind the transfer and the device
    p_uvc_host_driver->ctrl_transfer->device_handle = stream_hdl->constant.dev_hdl;
    p_uvc_host_driver->ctrl_transfer->num_bytes = wLength + sizeof(usb_setup_packet_t);

    // For IN transfers we must transfer data ownership to the driver
    const bool in_transfer = bmRequestType & USB_BM_REQUEST_TYPE_DIR_IN;
    if (!in_transfer) {
        memcpy(start_of_data, data, wLength);
    }

    /* Submit, and let the USB host library's asynchronous EP0 recovery finish before giving up.
     *
     * ep0_pipe_callback() queues DEV_ACTION_EP0_DEQUEUE | DEV_ACTION_EP0_CLEAR on a STALL and
     * adds DEV_ACTION_EP0_FLUSH on a transaction error - but it does that on the USB host library
     * task not inline. Until that task runs, every usb_host_transfer_submit_control()
     * returns ESP_ERR_INVALID_STATE against the halted pipe. */
    esp_err_t attempt_err = ESP_ERR_INVALID_RESPONSE;
    bool completed = false;

    for (int attempt = 0; attempt < UVC_CTRL_MAX_ATTEMPTS; attempt++) {
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(UVC_CTRL_RETRY_DELAY_MS));   // Let USBH recover EP0
        }

        const esp_err_t sub = usb_host_transfer_submit_control(p_uvc_host_driver->usb_client_hdl,
                                                               p_uvc_host_driver->ctrl_transfer);
        if (sub != ESP_OK) {
            // ESP_ERR_INVALID_STATE means the default pipe is still halted from an earlier
            // failure and USBH has not finished recovering it yet. Anything else is our fault.
            if (sub != ESP_ERR_INVALID_STATE) {
                ret = sub;
                ESP_LOGE(TAG, "CTRL transfer failed: %s", esp_err_to_name(sub));
                goto unblock;
            }
            ESP_LOGD(TAG, "CTRL request 0x%02x: EP0 still halted, waiting for recovery", bRequest);
            attempt_err = sub;
            continue;
        }

        taken = xSemaphoreTake((SemaphoreHandle_t)p_uvc_host_driver->ctrl_transfer->context, pdMS_TO_TICKS(5000)); // This is a fixed timeout. Every device should be able to respond to CTRL transfer in 5 seconds
        ESP_GOTO_ON_FALSE(taken, ESP_ERR_TIMEOUT, unblock, TAG, "CTRL timeout");

        const usb_transfer_status_t status = p_uvc_host_driver->ctrl_transfer->status;
        if (status == USB_TRANSFER_STATUS_COMPLETED) {
            completed = true;
            break;
        }

        /* Retry a transaction error, never a stall. */
        if (status == USB_TRANSFER_STATUS_ERROR) {
            ESP_LOGD(TAG, "CTRL request 0x%02x errored; letting USBH clear EP0 and retrying (%d/%d)",
                     bRequest, attempt + 1, UVC_CTRL_MAX_ATTEMPTS);
            attempt_err = ESP_ERR_INVALID_RESPONSE;
            continue;
        }

        /* Report a stall apart from a bus failure. */
        if (status == USB_TRANSFER_STATUS_STALL) {
            ESP_LOGD(TAG, "CTRL request 0x%02x stalled: the device does not support it", bRequest);
            ret = ESP_ERR_NOT_SUPPORTED;
            goto unblock;
        }

        ESP_GOTO_ON_FALSE(false, ESP_ERR_INVALID_RESPONSE, unblock, TAG, "Control transfer error");
    }

    if (!completed) {
        ret = attempt_err;
        ESP_LOGE(TAG, "CTRL request 0x%02x gave up after %d attempts: %s",
                 bRequest, UVC_CTRL_MAX_ATTEMPTS, esp_err_to_name(ret));
        goto unblock;
    }

    ESP_GOTO_ON_FALSE(p_uvc_host_driver->ctrl_transfer->actual_num_bytes == p_uvc_host_driver->ctrl_transfer->num_bytes, ESP_ERR_INVALID_RESPONSE, unblock, TAG, "Incorrect number of bytes transferred");

    // For OUT transfers, we must transfer data ownership to user
    if (in_transfer) {
        memcpy(data, start_of_data, wLength);
    }
    ret = ESP_OK;

unblock:
    xSemaphoreGive(p_uvc_host_driver->ctrl_mutex);
    return ret;
}

esp_err_t uvc_host_get_frame_list(uint8_t dev_addr, uint8_t uvc_stream_index, uvc_host_frame_info_t (*frame_info_list)[], size_t *list_size)
{
    UVC_CHECK(list_size, ESP_ERR_INVALID_ARG);

    usb_device_handle_t dev_hdl;
    const usb_config_desc_t *config_desc = NULL;
    if (usb_host_device_open(p_uvc_host_driver->usb_client_hdl, dev_addr, &dev_hdl) == ESP_OK) {
        usb_host_get_active_config_descriptor(dev_hdl, &config_desc);
        ESP_RETURN_ON_ERROR(usb_host_device_close(p_uvc_host_driver->usb_client_hdl, dev_hdl), TAG, "Unable to close USB device");
    }

    return uvc_desc_get_frame_list(config_desc, uvc_stream_index, frame_info_list, list_size);
}
