/*
 * SPDX-FileCopyrightText: 2015-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sdkconfig.h"
#include "usb_host_attr.h"
#include <stdlib.h>
#include <stdbool.h>
#include <sys/queue.h>
#include "esp_err.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_bit_defs.h"
#include "esp_private/critical_section.h"
#include "esp_log.h"
#include "usb_private.h"
#include "hcd.h"
#include "hub.h"
#include "usbh.h"

#if ENABLE_USB_HUBS
#include "ext_hub.h"
#else
// Forward declaration when hubs are disabled
typedef struct ext_hub_s *ext_hub_handle_t;
#endif // ENABLE_USB_HUBS

/*
Implementation of the HUB driver that supports Root HUB with 2 Root Ports.
*/

#ifdef CONFIG_USB_HOST_HW_BUFFER_BIAS_IN
#define HUB_ROOT_HCD_PORT_FIFO_BIAS                 HCD_PORT_FIFO_BIAS_RX
#elif CONFIG_USB_HOST_HW_BUFFER_BIAS_PERIODIC_OUT
#define HUB_ROOT_HCD_PORT_FIFO_BIAS                 HCD_PORT_FIFO_BIAS_PTX
#else   // CONFIG_USB_HOST_HW_BUFFER_BIAS_BALANCED
#define HUB_ROOT_HCD_PORT_FIFO_BIAS                 HCD_PORT_FIFO_BIAS_BALANCED
#endif

#define PORT_REQ_DISABLE                            BIT0
#define PORT_REQ_RECOVER                            BIT1
#define PORT_REQ_SUSPEND                            BIT2
#define PORT_REQ_RESUME                             BIT3
#ifdef AUTO_PM_LIGHT_SLEEP
#define PORT_REQ_EXIT_LIGHT_SLEEP                   BIT4
#endif // AUTO_PM_LIGHT_SLEEP

/**
 * @brief Hub driver action flags
 */
typedef enum {
    HUB_DRIVER_ACTION_NONE                = 0,
    HUB_DRIVER_ACTION_ROOT0_EVENT         = BIT0,
    HUB_DRIVER_ACTION_ROOT0_REQ           = BIT1,
#if HCD_NUM_PORTS > 1
    HUB_DRIVER_ACTION_ROOT1_EVENT         = BIT2,
    HUB_DRIVER_ACTION_ROOT1_REQ           = BIT3,
#endif // HCD_NUM_PORTS > 1
#if ENABLE_USB_HUBS
    HUB_DRIVER_ACTION_EXT_HUB             = BIT6,
    HUB_DRIVER_ACTION_EXT_PORT            = BIT7
#endif // ENABLE_USB_HUBS
} hub_flag_action_t;

/**
 * @brief Root port states
 */
typedef enum {
    ROOT_PORT_STATE_NOT_POWERED,    /**< Root port initialized and/or not powered */
    ROOT_PORT_STATE_POWERED,        /**< Root port is powered, device is not connected */
    ROOT_PORT_STATE_ENABLED,        /**< A device is connected, port has been reset, SOFs are sent */
    ROOT_PORT_STATE_SUSPENDED,      /**< Root port is suspended, no SOFs are sent */
} root_port_state_t;

/**
 * @brief Hub device tree node
 *
 * Object type of a node in the USB device tree that is maintained by the Hub driver
 */
struct dev_tree_node_s {
    TAILQ_ENTRY(dev_tree_node_s) tailq_entry;   /**< Entry for the device tree node object tailq */
    unsigned int uid;                           /**< Device's unique ID */
    ext_hub_handle_t parent;                    /**< Device's parent context (NULL for root hub ports, ext_hub_handle_t for external hub ports) */
    uint8_t port_num;                           /**< Device's parent port number */
    hcd_port_handle_t root_port_hdl;            /**< Root port handle this device ultimately hangs off */
};

typedef struct dev_tree_node_s dev_tree_node_t;

typedef struct {
    struct {
        hcd_port_handle_t hdl;
        int index;
    } constant;
    struct {
        unsigned int reqs;
        root_port_state_t state;                    /**< Root port state */
        uint32_t resume_retry: 1;                   /**< Resume was refused due to a pending port event, retry it once the event is handled */
#ifdef AUTO_PM_LIGHT_SLEEP
        uint32_t light_sleep_auto_pm: 1;            /**< This root port was automatically suspended from the light sleep callback */
#endif // AUTO_PM_LIGHT_SLEEP
    } dynamic;
} root_hub_port_t;

/**
 * @brief Power management outcome of the root port requests, collected over a single hub_process() call
 */
typedef struct {
    uint32_t dev_ctrl;                              /**< Device control commands (usbh_dev_ctrl_t flags) to be issued for all the devices */
    bool suspend_refused;                           /**< A root port with an active device refused to suspend */
} root_pm_outcome_t;

typedef struct {
    struct {
        union {
            struct {
                hub_flag_action_t actions: 8;       /**< Hub actions */
                uint32_t reserved24: 24;            /**< Reserved */
            };
            uint32_t val;                           /**< Hub flag action value */
        } flags;                                    /**< Hub flags */
    } dynamic;                                      /**< Dynamic members. Require a critical section */

    struct {
        TAILQ_HEAD(tailhead_devs, dev_tree_node_s) dev_nodes_tailq;     /**< Tailq of attached devices */
    } single_thread;                                /**< Single thread members don't require a critical section so long as they are never accessed from multiple threads */

    root_hub_port_t root_hub_ports[HCD_NUM_PORTS];

    struct {
        usb_proc_req_cb_t proc_req_cb;              /**< Process request callback */
        void *proc_req_cb_arg;                      /**< Process request callback argument */
        hub_event_cb_t event_cb;                    /**< Hub Driver event callback */
        void *event_cb_arg;                         /**< Event callback argument */
    } constant;                                     /**< Constant members. Do not change after installation thus do not require a critical section or mutex */
} hub_driver_t;

static hub_driver_t *p_hub_driver_obj = NULL;

const char *HUB_DRIVER_TAG = "HUB";

DEFINE_CRIT_SECTION_LOCK_STATIC(hub_driver_lock);
#define HUB_DRIVER_ENTER_CRITICAL_ISR()       esp_os_enter_critical_isr(&hub_driver_lock)
#define HUB_DRIVER_EXIT_CRITICAL_ISR()        esp_os_exit_critical_isr(&hub_driver_lock)
#define HUB_DRIVER_ENTER_CRITICAL()           esp_os_enter_critical(&hub_driver_lock)
#define HUB_DRIVER_EXIT_CRITICAL()            esp_os_exit_critical(&hub_driver_lock)
#define HUB_DRIVER_ENTER_CRITICAL_SAFE()      esp_os_enter_critical_safe(&hub_driver_lock)
#define HUB_DRIVER_EXIT_CRITICAL_SAFE()       esp_os_exit_critical_safe(&hub_driver_lock)

#define HUB_DRIVER_CHECK(cond, ret_val) ({              \
            if (unlikely(!(cond))) {                    \
                return (ret_val);                       \
            }                                           \
})
#define HUB_DRIVER_CHECK_FROM_CRIT(cond, ret_val) ({    \
            if (unlikely(!(cond))) {                    \
                HUB_DRIVER_EXIT_CRITICAL();             \
                return ret_val;                         \
            }                                           \
})

// ------------------------------------------------- Forward Declare ---------------------------------------------------

/**
 * @brief HCD port callback for a root port
 *
 * - This callback is called from the context of the HCD, so any event handling should be deferred to hub_process()
 * - Under the current HCD implementation, this callback should only be ever be called in an ISR
 * - This callback needs to call proc_req_cb to ensure that hub_process() gets a chance to run
 *
 * @param port_hdl HCD port handle
 * @param port_event HCD port event
 * @param user_arg Callback argument
 * @param in_isr Whether callback is in an ISR context
 * @return Whether a yield is required
 */
static bool root_port_callback(hcd_port_handle_t port_hdl, hcd_port_event_t port_event, void *user_arg, bool in_isr);

// ---------------------- Internal Logic ------------------------

/**
 * @brief Check whether a root port was selected by the port map during Hub driver installation
 *
 * @param[in] root_hub_port Root port object
 * @return
 *    - true: Root port is installed and can be commanded
 *    - false: Root port is not present in this configuration
 */
static inline bool root_port_is_installed(const root_hub_port_t *root_hub_port)
{
    return root_hub_port->constant.hdl != NULL;
}

/**
 * @brief Get the Hub driver action flag that schedules processing of the root port's requests
 *
 * @param[in] root_hub_port Root port object
 * @return Hub driver action flag of the root port
 */
static inline hub_flag_action_t root_port_req_action(const root_hub_port_t *root_hub_port)
{
#if HCD_NUM_PORTS > 1
    if (root_hub_port->constant.index != 0) {
        return HUB_DRIVER_ACTION_ROOT1_REQ;
    }
#endif // HCD_NUM_PORTS > 1
    assert(root_hub_port->constant.index == 0);
    return HUB_DRIVER_ACTION_ROOT0_REQ;
}

/**
 * @brief Add a request to a root port and schedule the Hub driver to process it
 *
 * @note This function must be called from a critical section
 * @note The caller is responsible for calling the processing request callback
 *
 * @param[in] root_hub_port Root port object
 * @param[in] port_req Port request flag (PORT_REQ_*)
 */
static inline void _root_port_set_req(root_hub_port_t *root_hub_port, unsigned int port_req)
{
    root_hub_port->dynamic.reqs |= port_req;
    p_hub_driver_obj->dynamic.flags.actions |= root_port_req_action(root_hub_port);
}

/**
 * @brief Issue the collected device control commands to all the devices
 *
 * @param[inout] pm Power management outcome
 */
static void root_pm_flush(root_pm_outcome_t *pm)
{
    if (pm->dev_ctrl != 0) {
        // The whole USB Host (all the root ports) changed its power management state.
        // Issue the device actions once, so that every client receives exactly one suspended/resumed event
        usbh_devs_set_pm_actions_all((usbh_dev_ctrl_t)pm->dev_ctrl);    // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange)
        pm->dev_ctrl = 0;
    }
}

/**
 * @brief Add device control commands to the power management outcome
 *
 * Commands of an opposite transition are never merged, as the devices must observe the suspend before the resume
 * (and vice versa).
 *
 * @param[inout] pm Power management outcome
 * @param[in] dev_ctrl Device control commands (usbh_dev_ctrl_t flags)
 */
static void root_pm_add_dev_ctrl(root_pm_outcome_t *pm, uint32_t dev_ctrl)
{
    const uint32_t suspend_ctrl = USBH_DEV_SUSPEND_EVT;
    const uint32_t resume_ctrl = USBH_DEV_RESUME | USBH_DEV_RESUME_EVT;
    if (((pm->dev_ctrl & suspend_ctrl) && (dev_ctrl & resume_ctrl)) ||
            ((pm->dev_ctrl & resume_ctrl) && (dev_ctrl & suspend_ctrl))) {
        root_pm_flush(pm);
    }
    pm->dev_ctrl |= dev_ctrl;
}

/**
 * @brief Check whether any root port is waiting for a port event before retrying its resume
 *
 * @return
 *    - true: Resume of at least one root port is still in progress
 *    - false: No root port resume is pending
 */
static bool root_pm_resume_retry_pending(void)
{
    bool pending = false;
    HUB_DRIVER_ENTER_CRITICAL();
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        if (p_hub_driver_obj->root_hub_ports[i].dynamic.resume_retry) {
            pending = true;
            break;
        }
    }
    HUB_DRIVER_EXIT_CRITICAL();
    return pending;
}

/**
 * @brief Abort a global suspend, after a root port with an active device failed to suspend
 *
 * All root ports share a single PM state and an active root port makes the whole Host active. Thus, the root ports
 * that were suspended are resumed again. If no root port was suspended, only the endpoints that were halted in
 * preparation for the suspend are cleared.
 *
 * @note The caller is responsible for not propagating the suspended event to the clients
 */
static void root_pm_abort_suspend(void)
{
    ESP_LOGW(HUB_DRIVER_TAG, "Root port failed to suspend, keeping the Host active");
    if (hub_root_mark_resume() != ESP_OK) {
        usbh_devs_set_pm_actions_all(USBH_DEV_RESUME);
    }
}

static dev_tree_node_t *dev_tree_node_get_by_uid(unsigned int node_uid)
{
    dev_tree_node_t *dev_tree_node = NULL;
    dev_tree_node_t *dev_tree_iter;
    // Search the device tree nodes list for a device node with the specified parent
    TAILQ_FOREACH(dev_tree_iter, &p_hub_driver_obj->single_thread.dev_nodes_tailq, tailq_entry) {
        if (dev_tree_iter->uid == node_uid) {
            dev_tree_node = dev_tree_iter;
            break;
        }
    }
    return dev_tree_node;
}

/**
 * @brief Creates new device tree node and propagate HUB_EVENT_CONNECTED event
 *
 * @param parent Parent hub handle (NULL for root port devices)
 * @param port_num Root port index (for root devices) or downstream port number (for external hubs)
 * @param speed Enumerated device speed
 * @return esp_err_t
 */
static esp_err_t dev_tree_node_new(ext_hub_handle_t parent, uint8_t port_num, usb_speed_t speed)
{
    esp_err_t ret;

    // Get root port handle of the new device
    hcd_port_handle_t root_port_hdl = NULL;
    if (parent == NULL) {
        assert(port_num < HCD_NUM_PORTS);
        root_port_hdl = p_hub_driver_obj->root_hub_ports[port_num].constant.hdl;
    } else {
#ifdef ENABLE_USB_HUBS
        root_port_hdl = ext_hub_get_root_port(parent);
#else
        abort(); // External hub support is not enabled. parent must be NULL for root port devices
#endif // ENABLE_USB_HUBS
    }
    HUB_DRIVER_CHECK(root_port_hdl != NULL, ESP_ERR_INVALID_ARG);

    // Allocate memory for a new device tree node
    dev_tree_node_t *dev_tree_node = heap_caps_calloc(1, sizeof(dev_tree_node_t), MALLOC_CAP_DEFAULT);
    if (dev_tree_node == NULL) {
        return ESP_ERR_NO_MEM;
    }
    // Assign initial UID based on the current number of registered devices
    int device_num = 0;
    ESP_ERROR_CHECK(usbh_devs_num(&device_num));
    dev_tree_node->uid = device_num + 1;
    // Ensure the UID is unique
    while (usbh_devs_is_uid_in_use(dev_tree_node->uid)) {
        dev_tree_node->uid++;
        assert(dev_tree_node->uid != 0); // No overflow possible
    }

    dev_tree_node->parent = parent;
    dev_tree_node->port_num = port_num;
    dev_tree_node->root_port_hdl = root_port_hdl;

    // Initialize and register a new USBH Device with the assigned UID
    usbh_dev_params_t params = {
        .uid = dev_tree_node->uid,
        .speed = speed,
        .root_port_hdl = root_port_hdl,
        // TODO: IDF-10023 Move parent-child tree management responsibility to Hub Driver
        .parent_dev_hdl = NULL,
        .parent_port_num = port_num,
    };

    ret = usbh_devs_add(&params);
    if (ret != ESP_OK) {
        // Device registration may fail if there are no available HCD channels.
        goto fail;
    }

    TAILQ_INSERT_TAIL(&p_hub_driver_obj->single_thread.dev_nodes_tailq, dev_tree_node, tailq_entry);

    ESP_LOGD(HUB_DRIVER_TAG, "Device tree node (port %d, uid %d): new", dev_tree_node->port_num, dev_tree_node->uid);

    hub_event_data_t event_data = {
        .event = HUB_EVENT_CONNECTED,
        .connected = {
            .uid = dev_tree_node->uid,
        },
    };
    p_hub_driver_obj->constant.event_cb(&event_data, p_hub_driver_obj->constant.event_cb_arg);

    return ret;

fail:
    heap_caps_free(dev_tree_node);
    return ret;
}

static esp_err_t dev_tree_node_reset_completed(ext_hub_handle_t parent, uint8_t port_num)
{
    dev_tree_node_t *dev_tree_node = NULL;
    dev_tree_node_t *dev_tree_iter;
    // Search the device tree nodes list for a device node with the specified parent
    TAILQ_FOREACH(dev_tree_iter, &p_hub_driver_obj->single_thread.dev_nodes_tailq, tailq_entry) {
        if (dev_tree_iter->parent == parent &&
                dev_tree_iter->port_num == port_num) {
            dev_tree_node = dev_tree_iter;
            break;
        }
    }

    if (dev_tree_node == NULL) {
        ESP_LOGE(HUB_DRIVER_TAG, "Reset completed, but device tree node (port %d) not found", port_num);
        return ESP_ERR_NOT_FOUND;
    }

    hub_event_data_t event_data = {
        .event = HUB_EVENT_RESET_COMPLETED,
        .reset_completed = {
            .uid = dev_tree_node->uid,
        },
    };
    p_hub_driver_obj->constant.event_cb(&event_data, p_hub_driver_obj->constant.event_cb_arg);
    return ESP_OK;
}

static esp_err_t dev_tree_node_dev_gone(ext_hub_handle_t parent, uint8_t port_num)
{
    dev_tree_node_t *dev_tree_node = NULL;
    dev_tree_node_t *dev_tree_iter;
    // Search the device tree nodes list for a device node with the specified parent
    TAILQ_FOREACH(dev_tree_iter, &p_hub_driver_obj->single_thread.dev_nodes_tailq, tailq_entry) {
        if (dev_tree_iter->parent == parent &&
                dev_tree_iter->port_num == port_num) {
            dev_tree_node = dev_tree_iter;
            break;
        }
    }

    if (dev_tree_node == NULL) {
        ESP_LOGD(HUB_DRIVER_TAG, "Device tree node (port %d): not found on device gone", port_num);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGD(HUB_DRIVER_TAG, "Device tree node (port %d, uid=%d): device gone", port_num, dev_tree_node->uid);

    hub_event_data_t event_data = {
        .event = HUB_EVENT_DISCONNECTED,
        .disconnected = {
            .uid = dev_tree_node->uid,
        },
    };
    p_hub_driver_obj->constant.event_cb(&event_data, p_hub_driver_obj->constant.event_cb_arg);

    return ESP_OK;
}

/**
 * @brief Frees device tree node
 *
 * @return esp_err_t
 */
static esp_err_t dev_tree_node_remove_by_parent(ext_hub_handle_t parent, uint8_t port_num)
{
    dev_tree_node_t *dev_tree_node = NULL;
    dev_tree_node_t *dev_tree_iter;
    // Search the device tree nodes list for a device node with the specified parent
    TAILQ_FOREACH(dev_tree_iter, &p_hub_driver_obj->single_thread.dev_nodes_tailq, tailq_entry) {
        if (dev_tree_iter->parent == parent &&
                dev_tree_iter->port_num == port_num) {
            dev_tree_node = dev_tree_iter;
            break;
        }
    }

    if (dev_tree_node == NULL) {
        ESP_LOGW(HUB_DRIVER_TAG, "Device tree node (port %d): not found", port_num);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGD(HUB_DRIVER_TAG, "Device tree node (port %d, uid %d): freeing", port_num, dev_tree_node->uid);

    TAILQ_REMOVE(&p_hub_driver_obj->single_thread.dev_nodes_tailq, dev_tree_node, tailq_entry);
    heap_caps_free(dev_tree_node);
    return ESP_OK;
}

// ---------------------- Callbacks ------------------------

static bool USB_HOST_ISR_ATTR root_port_callback(hcd_port_handle_t port_hdl, hcd_port_event_t port_event, void *user_arg, bool in_isr)
{
    root_hub_port_t *root_hub_port = (root_hub_port_t *)user_arg;
    HUB_DRIVER_ENTER_CRITICAL_SAFE();
    if (root_hub_port->constant.index == 0) {
        p_hub_driver_obj->dynamic.flags.actions |= HUB_DRIVER_ACTION_ROOT0_EVENT;
    } else {
#if HCD_NUM_PORTS > 1
        p_hub_driver_obj->dynamic.flags.actions |= HUB_DRIVER_ACTION_ROOT1_EVENT;
#else
        abort();    // Should never occur
#endif // HCD_NUM_PORTS > 1
    }
    HUB_DRIVER_EXIT_CRITICAL_SAFE();
    assert(in_isr); // Currently, this callback should only ever be called from an ISR context
    return p_hub_driver_obj->constant.proc_req_cb(USB_PROC_REQ_SOURCE_HUB, in_isr, p_hub_driver_obj->constant.proc_req_cb_arg);
}

#ifdef ENABLE_USB_HUBS
static bool USB_HOST_ISR_ATTR ext_hub_callback(bool in_isr, void *user_arg)
{
    HUB_DRIVER_ENTER_CRITICAL_SAFE();
    p_hub_driver_obj->dynamic.flags.actions |= HUB_DRIVER_ACTION_EXT_HUB;
    HUB_DRIVER_EXIT_CRITICAL_SAFE();
    return p_hub_driver_obj->constant.proc_req_cb(USB_PROC_REQ_SOURCE_HUB, in_isr, p_hub_driver_obj->constant.proc_req_cb_arg);
}

static void ext_port_callback(void *user_arg)
{
    HUB_DRIVER_ENTER_CRITICAL();
    p_hub_driver_obj->dynamic.flags.actions |= HUB_DRIVER_ACTION_EXT_PORT;
    HUB_DRIVER_EXIT_CRITICAL();
    p_hub_driver_obj->constant.proc_req_cb(USB_PROC_REQ_SOURCE_HUB, false, p_hub_driver_obj->constant.proc_req_cb_arg);
}

static void ext_port_event_callback(ext_port_hdl_t port_hdl, ext_port_event_t event, void *arg)
{
    uint8_t port_num;
    ext_hub_handle_t ext_hub_hdl = (ext_hub_handle_t) ext_port_get_context(port_hdl);
    ESP_ERROR_CHECK(ext_port_get_port_num(port_hdl, &port_num));

    switch (event) {
    case EXT_PORT_CONNECTED:
        // First reset is done by ext_port logic
        usb_speed_t port_speed;

        if (ext_hub_port_get_speed(ext_hub_hdl, port_num, &port_speed) != ESP_OK) {
            goto new_ds_dev_err;
        }

        usb_speed_t parent_speed;
        ESP_ERROR_CHECK(ext_hub_get_speed(ext_hub_hdl, &parent_speed));
        if (parent_speed == USB_SPEED_HIGH) {
            if (port_speed != parent_speed) {
                ESP_LOGE(HUB_DRIVER_TAG, "Connected device is %s, transaction translator (TT) is not supported",
                (const char *[]) {
                    "LS", "FS", "HS"
                }[port_speed]);
                goto new_ds_dev_err;
            }
        }

        if (dev_tree_node_new(ext_hub_hdl, port_num, port_speed) != ESP_OK) {
            ESP_LOGE(HUB_DRIVER_TAG, "Failed to add new downstream device");
            goto new_ds_dev_err;
        }
        break;
new_ds_dev_err:
        ext_hub_port_disable(ext_hub_hdl, port_num);
        break;
    case EXT_PORT_RESET_COMPLETED:
        ESP_ERROR_CHECK(dev_tree_node_reset_completed(ext_hub_hdl, port_num));
        break;
    case EXT_PORT_DISCONNECTED:
        // The node could be freed by now, no need to verify the result here
        dev_tree_node_dev_gone(ext_hub_hdl, port_num);
        break;
    default:
        // Should never occur
        abort();
        break;
    }
}
#endif // ENABLE_USB_HUBS

// ---------------------- Handlers -------------------------
static void root_port_handle_events(root_hub_port_t *root_hub_port)
{
    hcd_port_handle_t root_port_hdl = root_hub_port->constant.hdl;
    hcd_port_event_t port_event = hcd_port_handle_event(root_port_hdl);
    switch (port_event) {
    case HCD_PORT_EVENT_NONE:
        // Nothing to do
        break;
    case HCD_PORT_EVENT_CONNECTION: {
        if (hcd_port_command(root_port_hdl, HCD_PORT_CMD_RESET) != ESP_OK) {
            ESP_LOGE(HUB_DRIVER_TAG, "Root port reset failed");
            break;
        }
        ESP_LOGD(HUB_DRIVER_TAG, "Root port reset");
        usb_speed_t speed;
        if (hcd_port_get_speed(root_port_hdl, &speed) != ESP_OK) {
            goto new_dev_err;
        }

        if (dev_tree_node_new(NULL, root_hub_port->constant.index, speed) != ESP_OK) {
            ESP_LOGE(HUB_DRIVER_TAG, "Failed to add new device");
            goto new_dev_err;
        }

        // Change Port state
        bool sibling_suspended = false;
        HUB_DRIVER_ENTER_CRITICAL();
        root_hub_port->dynamic.state = ROOT_PORT_STATE_ENABLED;
        for (int i = 0; i < HCD_NUM_PORTS; i++) {
            if (p_hub_driver_obj->root_hub_ports[i].dynamic.state == ROOT_PORT_STATE_SUSPENDED) {
                sibling_suspended = true;
                break;
            }
        }
        HUB_DRIVER_EXIT_CRITICAL();

        // All root ports share a single PM state. A device attaching to one bus makes the whole Host active,
        // so any bus that is still suspended must be resumed together with this connection.
        if (sibling_suspended) {
            esp_err_t ret = hub_root_mark_resume();
            if (ret != ESP_OK) {
                ESP_LOGE(HUB_DRIVER_TAG, "Root hub resume err: %s", esp_err_to_name(ret));
            }
        }
        break;
new_dev_err:
        // We allow this to fail in case a disconnect/port error happens while disabling.
        hcd_port_command(root_port_hdl, HCD_PORT_CMD_DISABLE);
        break;
    }
    case HCD_PORT_EVENT_DISCONNECTION:
    case HCD_PORT_EVENT_ERROR:
    case HCD_PORT_EVENT_OVERCURRENT: {
        bool port_has_device = false;
        HUB_DRIVER_ENTER_CRITICAL();
        switch (root_hub_port->dynamic.state) {
        case ROOT_PORT_STATE_POWERED: // This occurred before enumeration
            // Therefore, there's no device object to clean up, and we can go straight to port recovery
            _root_port_set_req(root_hub_port, PORT_REQ_RECOVER);
            break;
        case ROOT_PORT_STATE_NOT_POWERED: // The user turned off ports' power. Indicate to USBH that the device is gone
        case ROOT_PORT_STATE_ENABLED: // There is an enabled (active) device. Indicate to USBH that the device is gone
            port_has_device = true;
            break;
        case ROOT_PORT_STATE_SUSPENDED: // Device disconnected while hub still marked suspended (e.g. during light sleep)
            port_has_device = true;
            // Clear stale suspended state so resume-by-transfer is not attempted on a recovery port
            root_hub_port->dynamic.state = ROOT_PORT_STATE_ENABLED;
#ifdef AUTO_PM_LIGHT_SLEEP
            // Clear this port's auto-PM flag only. Sibling root ports that stayed connected must still
            // receive the deferred suspend notification after wake-up
            root_hub_port->dynamic.light_sleep_auto_pm = 0;
#endif // AUTO_PM_LIGHT_SLEEP
            break;
        default:
            abort();    // Should never occur
            break;
        }
        HUB_DRIVER_EXIT_CRITICAL();

        if (port_has_device) {
            // The dev tree node may have already been removed via the recycle path
            // (USBH_EVENT_DEV_FREE -> hub_node_recycle) if the device was freed by
            // its clients before this disconnect event was processed by the hub
            // driver. In that case there is nothing more to report, so treat
            // ESP_ERR_NOT_FOUND as benign.
            const esp_err_t ret = dev_tree_node_dev_gone(NULL, root_hub_port->constant.index);
            if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
                ESP_ERROR_CHECK(ret);
            }
        }

        break;
    }
    case HCD_PORT_EVENT_REMOTE_WAKEUP:
        // Mark root port as ready to be resumed
        // We allow this to fail in case a disconnect/port error happens while remote wakeup.
        hub_root_mark_resume();
        break;
    default:
        abort();    // Should never occur
        break;
    }

    // The pending port event, which made the resume command fail, is handled now. Retry the resume, unless the event
    // changed the root port's state (for example, the device disconnected)
    HUB_DRIVER_ENTER_CRITICAL();
    if (root_hub_port->dynamic.resume_retry) {
        root_hub_port->dynamic.resume_retry = 0;
        if (root_hub_port->dynamic.state == ROOT_PORT_STATE_SUSPENDED) {
            _root_port_set_req(root_hub_port, PORT_REQ_RESUME);
        }
    }
    HUB_DRIVER_EXIT_CRITICAL();
}

/**
 * @brief Handle all pending requests of a single root port
 *
 * @note The power management device actions are not issued here, but collected in the outcome. In dual host
 *       configurations all root ports are suspended/resumed together, so the device actions (and the client
 *       events they produce) must be issued only once for the whole transition.
 *
 * A root port failing a power management command is handled based on its HCD state after the failure:
 * - The HCD port is no longer enabled/suspended: The device disconnected (or a port error occurred) during the
 *   command. The root port is recovered from its port event and its device is gone, so the other root ports
 *   proceed with the transition.
 * - The HCD port is still enabled and refused to suspend: The device is still active, thus the Host as a whole is
 *   active. The caller must abort the global suspend.
 * - The HCD port is still suspended and refused to resume: A port event is pending. The resume is retried once
 *   the event is handled.
 *
 * @param[in] root_hub_port Root port object
 * @param[inout] pm Power management outcome, collecting the results of all the root ports
 */
static void root_port_req(root_hub_port_t *root_hub_port, root_pm_outcome_t *pm)
{
    unsigned int port_reqs;
    hcd_port_handle_t root_port_hdl = root_hub_port->constant.hdl;

    HUB_DRIVER_ENTER_CRITICAL();
    port_reqs = root_hub_port->dynamic.reqs;
    root_hub_port->dynamic.reqs = 0;
    HUB_DRIVER_EXIT_CRITICAL();

    if (port_reqs & PORT_REQ_DISABLE) {
        ESP_LOGD(HUB_DRIVER_TAG, "Disabling root port %d",  root_hub_port->constant.index);
        // We allow this to fail in case a disconnect/port error happens while disabling.
        hcd_port_command(root_port_hdl, HCD_PORT_CMD_DISABLE);
    }
    if (port_reqs & PORT_REQ_RECOVER) {
        ESP_LOGD(HUB_DRIVER_TAG, "Recovering root port %d",  root_hub_port->constant.index);
        ESP_ERROR_CHECK(hcd_port_recover(root_port_hdl));

        // In case the port's power was turned off with usb_host_lib_set_root_port_power(false)
        // we will not turn on the power during port recovery
        HUB_DRIVER_ENTER_CRITICAL();
        const root_port_state_t root_state = root_hub_port->dynamic.state;
        HUB_DRIVER_EXIT_CRITICAL();

        if (root_state != ROOT_PORT_STATE_NOT_POWERED) {
            ESP_ERROR_CHECK(hcd_port_command(root_port_hdl, HCD_PORT_CMD_POWER_ON));
            HUB_DRIVER_ENTER_CRITICAL();
            root_hub_port->dynamic.state = ROOT_PORT_STATE_POWERED;
            HUB_DRIVER_EXIT_CRITICAL();
        }
    }
    if (port_reqs & PORT_REQ_SUSPEND) {
        ESP_LOGD(HUB_DRIVER_TAG, "Suspending root port %d",  root_hub_port->constant.index);

        HUB_DRIVER_ENTER_CRITICAL();
        const root_port_state_t root_state = root_hub_port->dynamic.state;
        HUB_DRIVER_EXIT_CRITICAL();

        // In case the port's state changed (disconnection, reconnection) prior to issuing PORT_REQ_SUSPEND request,
        // we will not proceed with the resuming sequence
        if (root_state != ROOT_PORT_STATE_ENABLED) {
            return;
        }

        const esp_err_t port_cmd_err = hcd_port_command(root_port_hdl, HCD_PORT_CMD_SUSPEND);
        switch (port_cmd_err) {
        case ESP_OK:
            // Root port suspended correctly
            break;
        case ESP_ERR_INVALID_RESPONSE:
        case ESP_ERR_INVALID_STATE:
            if (hcd_port_get_state(root_port_hdl) == HCD_PORT_STATE_ENABLED) {
                // Root port refused the suspend (for example, a pipe is not halted), but its device is still active
                ESP_LOGW(HUB_DRIVER_TAG, "Root port %d refused to suspend: %s",
                         root_hub_port->constant.index, esp_err_to_name(port_cmd_err));
                pm->suspend_refused = true;
            }
            // Otherwise, the root port's state machine changed during the suspend command execution (port disconnect)
            // The root port is already in recovery state, which was set by dconn event interrupt, no further action needed
            return;
        default:
            // Fatal error occurred: Do ESP_ERROR_CHECK for backtrace
            ESP_ERROR_CHECK(port_cmd_err);
            return;
        }

        // Suspend command executed successfully, finish the suspend procedure
        HUB_DRIVER_ENTER_CRITICAL();
        root_hub_port->dynamic.state = ROOT_PORT_STATE_SUSPENDED;
        HUB_DRIVER_EXIT_CRITICAL();

        // Root port, including all the connected devices were suspended (global suspend)
        // Propagate the suspended event to clients
        root_pm_add_dev_ctrl(pm, USBH_DEV_SUSPEND_EVT);
    }
    if (port_reqs & PORT_REQ_RESUME) {
        ESP_LOGD(HUB_DRIVER_TAG, "Resuming root port %d",  root_hub_port->constant.index);

        HUB_DRIVER_ENTER_CRITICAL();
        const root_port_state_t root_state = root_hub_port->dynamic.state;
        HUB_DRIVER_EXIT_CRITICAL();

        // In case the port's state changed (disconnection, reconnection) prior to issuing PORT_REQ_RESUME request,
        // we will not proceed with the resuming sequence
        if (root_state != ROOT_PORT_STATE_SUSPENDED) {
            return;
        }

        const esp_err_t port_cmd_err = hcd_port_command(root_port_hdl, HCD_PORT_CMD_RESUME);
        switch (port_cmd_err) {
        case ESP_OK:
            // Root port resumed correctly
            break;
        case ESP_ERR_INVALID_RESPONSE:
        case ESP_ERR_INVALID_STATE:
            if (hcd_port_get_state(root_port_hdl) == HCD_PORT_STATE_SUSPENDED) {
                // Root port refused the resume because a port event (for example, a remote wakeup) is pending.
                // Retry once the event is handled, the resumed event is held back until then
                ESP_LOGD(HUB_DRIVER_TAG, "Root port %d resume deferred after port event",  root_hub_port->constant.index);
                HUB_DRIVER_ENTER_CRITICAL();
                root_hub_port->dynamic.resume_retry = 1;
                HUB_DRIVER_EXIT_CRITICAL();
            }
            // Otherwise, the root port's state machine changed during resume (port disconnect).
            // The root port is already in recovery state, which was set by dconn event interrupt, no further action needed
            return;
        default:
            // Fatal error occurred: Do ESP_ERROR_CHECK for backtrace
            ESP_ERROR_CHECK(port_cmd_err);
            return;
        }

        // Resume command executed successfully, finish the resume procedure
        HUB_DRIVER_ENTER_CRITICAL();
        root_hub_port->dynamic.state = ROOT_PORT_STATE_ENABLED;
        HUB_DRIVER_EXIT_CRITICAL();

        // Root port, including all the connected devices were resumed (global resume)
        // Clear all EPs and propagate the resumed event to clients
        root_pm_add_dev_ctrl(pm, USBH_DEV_RESUME | USBH_DEV_RESUME_EVT);
    }
#ifdef AUTO_PM_LIGHT_SLEEP
    if (port_reqs & PORT_REQ_EXIT_LIGHT_SLEEP) {
        ESP_LOGD(HUB_DRIVER_TAG, "Root port %d exit light sleep sequence",  root_hub_port->constant.index);

        const hcd_port_state_t hcd_port_state = hcd_port_get_state(root_port_hdl);
        if (hcd_port_state == HCD_PORT_STATE_RECOVERY) {
            // We are about to deliver a deferred root port suspend event and the HCD port is currently in recovery state
            // That indicates, that the device has been disconnected during light sleep
            // Clock gating will be disabled by recovery routine, nothing to do here
            // Deferred suspend event will not be delivered
            return;
        }

        // Root port, including all the connected devices were suspended (global suspend)
        // Propagate the suspended event to clients
        root_pm_add_dev_ctrl(pm, USBH_DEV_SUSPEND_EVT);
    }
#endif // AUTO_PM_LIGHT_SLEEP
}

static esp_err_t root_port_recycle(root_hub_port_t *root_hub_port)
{
    // Device is free, we can now request its port be recycled
    hcd_port_state_t port_state = hcd_port_get_state(root_hub_port->constant.hdl);
    HUB_DRIVER_ENTER_CRITICAL();
    // How the port is recycled will depend on the port's state
    switch (port_state) {
    case HCD_PORT_STATE_ENABLED:
    case HCD_PORT_STATE_SUSPENDED:
        _root_port_set_req(root_hub_port, PORT_REQ_DISABLE);
        break;
    case HCD_PORT_STATE_RECOVERY:
        _root_port_set_req(root_hub_port, PORT_REQ_RECOVER);
        break;
    default:
        abort();    // Should never occur
        break;
    }
    HUB_DRIVER_EXIT_CRITICAL();

    p_hub_driver_obj->constant.proc_req_cb(USB_PROC_REQ_SOURCE_HUB, false, p_hub_driver_obj->constant.proc_req_cb_arg);

    return ESP_OK;
}

static esp_err_t root_port_disable(root_hub_port_t *root_hub_port)
{
    hcd_port_state_t port_state = hcd_port_get_state(root_hub_port->constant.hdl);
    HUB_DRIVER_CHECK(port_state == HCD_PORT_STATE_ENABLED, ESP_ERR_INVALID_STATE);

    HUB_DRIVER_ENTER_CRITICAL();
    _root_port_set_req(root_hub_port, PORT_REQ_DISABLE);
    HUB_DRIVER_EXIT_CRITICAL();

    p_hub_driver_obj->constant.proc_req_cb(USB_PROC_REQ_SOURCE_HUB, false, p_hub_driver_obj->constant.proc_req_cb_arg);
    return ESP_OK;
}

// ---------------------------------------------- Hub Driver Functions -------------------------------------------------

esp_err_t hub_install(hub_config_t *hub_config, void **client_ret)
{
    HUB_DRIVER_CHECK(hub_config != NULL && client_ret != NULL && hub_config->port_map != 0, ESP_ERR_INVALID_ARG);
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj == NULL, ESP_ERR_INVALID_STATE);
    HUB_DRIVER_EXIT_CRITICAL();
    esp_err_t ret = ESP_FAIL;

    // Allocate Hub driver object
    hub_driver_t *hub_driver_obj = heap_caps_calloc(1, sizeof(hub_driver_t), MALLOC_CAP_DEFAULT);
    if (hub_driver_obj == NULL) {
        return ESP_ERR_NO_MEM;
    }

#if ENABLE_USB_HUBS
    // Install External Port driver
    ext_port_driver_config_t ext_port_config = {
        .proc_req_cb = ext_port_callback,
        .event_cb = ext_port_event_callback,
        .hub_request_cb = ext_hub_request,
    };
    ret = ext_port_install(&ext_port_config);
    if (ret != ESP_OK) {
        goto err_ext_port;
    }

    // Install External HUB driver
    ext_hub_config_t ext_hub_config = {
        .proc_req_cb = ext_hub_callback,
        .port_driver = ext_port_get_driver(),
    };
    ret = ext_hub_install(&ext_hub_config);
    if (ret != ESP_OK) {
        ESP_LOGE(HUB_DRIVER_TAG, "Ext hub install error: %s", esp_err_to_name(ret));
        goto err_ext_hub;
    }
    *client_ret = ext_hub_get_client();
#else
    *client_ret = NULL;
#endif // ENABLE_USB_HUBS

    // Initialize HCD port(s)
    root_hub_port_t *root_hub_port = hub_driver_obj->root_hub_ports;
    for (int i = 0; i < HCD_NUM_PORTS; i++, root_hub_port++) {
        if (hub_config->port_map & BIT(i)) {
            const hcd_port_config_t port_config = {
                .callback = root_port_callback,
                .callback_arg = root_hub_port, // To access the root hub port from the callback which is called from an ISR
                .context = root_hub_port,
                .intr_flags = hub_config->intr_flags,
                .fifo_config = hub_config->fifo_config,
                .fsls_only = hub_config->fsls_only,
            };
            ret = hcd_port_init(i, &port_config, &root_hub_port->constant.hdl);
            if (ret != ESP_OK) {
                ESP_LOGE(HUB_DRIVER_TAG, "HCD Port %d init error: %s", i, esp_err_to_name(ret));
                goto err;
            }
            root_hub_port->constant.index = i;
            root_hub_port->dynamic.state = ROOT_PORT_STATE_NOT_POWERED;
        }
    }

    // Initialize Hub driver object
    hub_driver_obj->constant.proc_req_cb = hub_config->proc_req_cb;
    hub_driver_obj->constant.proc_req_cb_arg = hub_config->proc_req_cb_arg;
    hub_driver_obj->constant.event_cb = hub_config->event_cb;
    hub_driver_obj->constant.event_cb_arg = hub_config->event_cb_arg;
    TAILQ_INIT(&hub_driver_obj->single_thread.dev_nodes_tailq);

    HUB_DRIVER_ENTER_CRITICAL();
    if (p_hub_driver_obj != NULL) {
        HUB_DRIVER_EXIT_CRITICAL();
        ret = ESP_ERR_INVALID_STATE;
        goto err;
    }
    p_hub_driver_obj = hub_driver_obj;
    HUB_DRIVER_EXIT_CRITICAL();

    return ret;

err:
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        if (hub_driver_obj->root_hub_ports[i].constant.hdl) {
            ESP_ERROR_CHECK(hcd_port_deinit(hub_driver_obj->root_hub_ports[i].constant.hdl));
        }
    }
#if ENABLE_USB_HUBS
    ext_hub_uninstall();
err_ext_hub:
    ext_port_uninstall();
err_ext_port:
#endif // ENABLE_USB_HUBS
    heap_caps_free(hub_driver_obj);
    return ret;
}

esp_err_t hub_uninstall(void)
{
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        if (p_hub_driver_obj->root_hub_ports[i].constant.hdl == NULL) {
            continue;
        }
        HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj->root_hub_ports[i].dynamic.state == ROOT_PORT_STATE_NOT_POWERED,
                                   ESP_ERR_INVALID_STATE);
    }
    hub_driver_t *hub_driver_obj = p_hub_driver_obj;
    p_hub_driver_obj = NULL;
    HUB_DRIVER_EXIT_CRITICAL();

#if ENABLE_USB_HUBS
    ESP_ERROR_CHECK(ext_hub_uninstall());
    ESP_ERROR_CHECK(ext_port_uninstall());
#endif // ENABLE_USB_HUBS

    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        if (hub_driver_obj->root_hub_ports[i].constant.hdl) {
            ESP_ERROR_CHECK(hcd_port_deinit(hub_driver_obj->root_hub_ports[i].constant.hdl));
        }
    }
    // Free Hub driver resources
    heap_caps_free(hub_driver_obj);
    return ESP_OK;
}

esp_err_t hub_root_start(void)
{
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        if (p_hub_driver_obj->root_hub_ports[i].constant.hdl == NULL) {
            continue;
        }
        HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj->root_hub_ports[i].dynamic.state == ROOT_PORT_STATE_NOT_POWERED,
                                   ESP_ERR_INVALID_STATE);
    }
    HUB_DRIVER_EXIT_CRITICAL();
    // Power ON all enabled root ports
    esp_err_t ret = ESP_OK;
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        hcd_port_handle_t root_port_hdl = p_hub_driver_obj->root_hub_ports[i].constant.hdl;
        if (root_port_hdl == NULL) {
            continue;
        }
        const esp_err_t port_ret = hcd_port_command(root_port_hdl, HCD_PORT_CMD_POWER_ON);
        if (port_ret != ESP_OK) {
            ESP_LOGD(HUB_DRIVER_TAG, "Root port %d power on failed", i);
            ret = port_ret;
            goto fail;
        }
        HUB_DRIVER_ENTER_CRITICAL();
        p_hub_driver_obj->root_hub_ports[i].dynamic.state = ROOT_PORT_STATE_POWERED;
        HUB_DRIVER_EXIT_CRITICAL();
    }
    return ret;
fail:
    // Roll back to a consistent state
    hub_root_stop();
    return ret;
}

esp_err_t hub_root_stop(void)
{
    bool needs_power_off[HCD_NUM_PORTS] = {0};
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    bool all_stopped = true;
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        if (p_hub_driver_obj->root_hub_ports[i].constant.hdl == NULL) {
            continue;
        }
        if (p_hub_driver_obj->root_hub_ports[i].dynamic.state != ROOT_PORT_STATE_NOT_POWERED) {
            all_stopped = false;
            needs_power_off[i] = true;
            p_hub_driver_obj->root_hub_ports[i].dynamic.state = ROOT_PORT_STATE_NOT_POWERED;
        }
    }
    if (all_stopped) {
        // The HUB was already stopped by usb_host_lib_set_root_port_power(false)
        HUB_DRIVER_EXIT_CRITICAL();
        return ESP_OK;
    }
    HUB_DRIVER_EXIT_CRITICAL();

    // HCD_PORT_CMD_POWER_OFF will only fail if the port is already powered_off or if HW fails to enable clock for the port (if stopping suspended port).
    // This should never happen, so we assert ret == ESP_OK
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        hcd_port_handle_t root_port_hdl = p_hub_driver_obj->root_hub_ports[i].constant.hdl;
        if (root_port_hdl == NULL || !needs_power_off[i]) {
            continue;
        }
        const esp_err_t ret = hcd_port_command(root_port_hdl, HCD_PORT_CMD_POWER_OFF);
        assert(ret == ESP_OK);
    }
    return ESP_OK;
}

bool hub_root_is_suspended(void)
{
    hcd_port_handle_t suspended_hdls[HCD_NUM_PORTS];
    int num_suspended = 0;

    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, false);
    // All root ports share a single PM state: the Host is suspended only if no bus is active
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        root_hub_port_t *root_hub_port = &p_hub_driver_obj->root_hub_ports[i];
        if (!root_port_is_installed(root_hub_port)) {
            continue;
        }
        // An enabled port has a device and is sending SOFs
        HUB_DRIVER_CHECK_FROM_CRIT(root_hub_port->dynamic.state != ROOT_PORT_STATE_ENABLED, false);
        if (root_hub_port->dynamic.state == ROOT_PORT_STATE_SUSPENDED) {
            suspended_hdls[num_suspended++] = root_hub_port->constant.hdl;
        }
    }
    HUB_DRIVER_EXIT_CRITICAL();

    // Hub suspend state can be stale if disconnect occurred before the hub event was processed
    for (int i = 0; i < num_suspended; i++) {
        const hcd_port_state_t port_state = hcd_port_get_state(suspended_hdls[i]);
        if (port_state == HCD_PORT_STATE_SUSPENDED || port_state == HCD_PORT_STATE_SUSPENDING) {
            return true;
        }
    }

    // No root port is suspended, or all suspend states were stale
    return false;
}

esp_err_t hub_root_can_suspend(void)
{
    hcd_port_handle_t enabled_hdls[HCD_NUM_PORTS];
    int num_enabled = 0;

    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        root_hub_port_t *root_hub_port = &p_hub_driver_obj->root_hub_ports[i];
        if (root_port_is_installed(root_hub_port) && root_hub_port->dynamic.state == ROOT_PORT_STATE_ENABLED) {
            enabled_hdls[num_enabled++] = root_hub_port->constant.hdl;
        }
    }
    HUB_DRIVER_EXIT_CRITICAL();

    // Ports without a device (powered or not powered) are not suspended, so there must be at least one enabled port
    HUB_DRIVER_CHECK(num_enabled > 0, ESP_ERR_NOT_ALLOWED);

    int num_suspending = 0;
    esp_err_t ret = ESP_OK;
    for (int i = 0; i < num_enabled; i++) {
        if (hcd_port_get_state(enabled_hdls[i]) == HCD_PORT_STATE_SUSPENDING) {
            // Root port is already issuing suspend command and is within a SUSPEND_ENTRY_MS timeout,
            // no need to issue the suspend command again
            num_suspending++;
            continue;
        }
        if (hcd_port_check_all_pipes_idle(enabled_hdls[i]) != ESP_OK) {
            ret = ESP_ERR_NOT_FINISHED;
        }
    }

    if (num_suspending == num_enabled) {
        // Every enabled root port is already being suspended
        return ESP_ERR_TIMEOUT;
    }

    return ret;
}

esp_err_t hub_root_can_resume(void)
{
    hcd_port_handle_t suspended_hdls[HCD_NUM_PORTS];
    int num_suspended = 0;

    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        root_hub_port_t *root_hub_port = &p_hub_driver_obj->root_hub_ports[i];
        if (root_port_is_installed(root_hub_port) && root_hub_port->dynamic.state == ROOT_PORT_STATE_SUSPENDED) {
            suspended_hdls[num_suspended++] = root_hub_port->constant.hdl;
        }
    }
    HUB_DRIVER_EXIT_CRITICAL();

    HUB_DRIVER_CHECK(num_suspended > 0, ESP_ERR_NOT_ALLOWED);

    bool any_resumable = false;
    bool any_resuming = false;
    for (int i = 0; i < num_suspended; i++) {
        switch (hcd_port_get_state(suspended_hdls[i])) {
        case HCD_PORT_STATE_SUSPENDED:
            any_resumable = true;
            break;
        case HCD_PORT_STATE_RESUMING:
            // Root port is already issuing resume command and is within a RESUME_RECOVERY_MS or a RESUME_HOLD_MS timeout,
            // no need to issue the resume command again
            any_resuming = true;
            break;
        default:
            // Port disconnected, in recovery, or otherwise not resumable
            break;
        }
    }

    esp_err_t ret;
    if (any_resumable) {
        ret = ESP_OK;
    } else if (any_resuming) {
        ret = ESP_ERR_TIMEOUT;
    } else {
        ret = ESP_ERR_NOT_ALLOWED;
    }

    return ret;
}

esp_err_t hub_root_mark_suspend(void)
{
    int num_marked = 0;

    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    // Mark every root port that has an active device. Root ports without a device are left untouched
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        root_hub_port_t *root_hub_port = &p_hub_driver_obj->root_hub_ports[i];
        if (root_port_is_installed(root_hub_port) && root_hub_port->dynamic.state == ROOT_PORT_STATE_ENABLED) {
            _root_port_set_req(root_hub_port, PORT_REQ_SUSPEND);
            num_marked++;
        }
    }
    HUB_DRIVER_EXIT_CRITICAL();

    HUB_DRIVER_CHECK(num_marked > 0, ESP_ERR_NOT_ALLOWED);

    // Call processing callback
    p_hub_driver_obj->constant.proc_req_cb(USB_PROC_REQ_SOURCE_HUB, false, p_hub_driver_obj->constant.proc_req_cb_arg);
    return ESP_OK;
}

esp_err_t hub_root_mark_resume(void)
{
    int num_marked = 0;

    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    // Resume every suspended root port, so all the buses end up in the same PM state
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        root_hub_port_t *root_hub_port = &p_hub_driver_obj->root_hub_ports[i];
        if (root_port_is_installed(root_hub_port) && root_hub_port->dynamic.state == ROOT_PORT_STATE_SUSPENDED) {
            _root_port_set_req(root_hub_port, PORT_REQ_RESUME);
            num_marked++;
        }
    }
    HUB_DRIVER_EXIT_CRITICAL();

    HUB_DRIVER_CHECK(num_marked > 0, ESP_ERR_NOT_ALLOWED);

    // Call processing callback
    p_hub_driver_obj->constant.proc_req_cb(USB_PROC_REQ_SOURCE_HUB, false, p_hub_driver_obj->constant.proc_req_cb_arg);
    return ESP_OK;
}

#ifdef AUTO_PM_LIGHT_SLEEP

esp_err_t hub_root_mark_exit_light_sleep(void)
{
    int num_auto_pm = 0;
    int num_marked = 0;

    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);

    // Each root port that was auto-suspended from the light sleep callback gets a deferred suspend event.
    // A sibling port that disconnected during light sleep already cleared its own flag, so it is skipped
    // and does not prevent the remaining ports from being marked.
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        root_hub_port_t *root_hub_port = &p_hub_driver_obj->root_hub_ports[i];
        if (!root_port_is_installed(root_hub_port) || root_hub_port->dynamic.light_sleep_auto_pm == 0) {
            continue;
        }
        num_auto_pm++;
        root_hub_port->dynamic.light_sleep_auto_pm = 0;
        // Root port must be in suspended state
        // This state is a stale state taken when entering light sleep, port might have undergone reset or error,
        // but the usb host lib has not have a chance to run, thus to update the port state
        if (root_hub_port->dynamic.state == ROOT_PORT_STATE_SUSPENDED) {
            _root_port_set_req(root_hub_port, PORT_REQ_EXIT_LIGHT_SLEEP);
            num_marked++;
        }
    }
    HUB_DRIVER_EXIT_CRITICAL();

    // Return early if no root port was auto-suspended from the light sleep callback
    // (suspend event already delivered, or the auto-suspended port(s) disconnected during sleep)
    HUB_DRIVER_CHECK(num_auto_pm > 0, ESP_OK);
    HUB_DRIVER_CHECK(num_marked > 0, ESP_ERR_NOT_ALLOWED);

    // Call processing callback
    p_hub_driver_obj->constant.proc_req_cb(USB_PROC_REQ_SOURCE_HUB, false, p_hub_driver_obj->constant.proc_req_cb_arg);
    return ESP_OK;
}

esp_err_t hub_root_light_sleep_suspend_bus(void)
{
    root_hub_port_t *ports_to_suspend[HCD_NUM_PORTS];
    int num_to_suspend = 0;

    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    // Collect the root ports with an active device; the others are already suspended, powered off or have no device
    for (int i = 0; i < HCD_NUM_PORTS; i++) {
        root_hub_port_t *root_hub_port = &p_hub_driver_obj->root_hub_ports[i];
        if (root_port_is_installed(root_hub_port) && root_hub_port->dynamic.state == ROOT_PORT_STATE_ENABLED) {
            ports_to_suspend[num_to_suspend++] = root_hub_port;
        }
    }
    HUB_DRIVER_EXIT_CRITICAL();

    // Check the state of every port before issuing any command, so we never enter light sleep with one bus suspended
    // and another one active
    int num_pending = 0;
    for (int i = 0; i < num_to_suspend; i++) {
        const hcd_port_state_t hcd_port_state = hcd_port_get_state(ports_to_suspend[i]->constant.hdl);
        switch (hcd_port_state) {
        case HCD_PORT_STATE_SUSPENDED:      // Already suspended
        case HCD_PORT_STATE_SUSPENDING:     // Inside suspend entry delay, already suspending
        case HCD_PORT_STATE_NOT_POWERED:    // No suspend routine needed for not powered port
            // no further actions
            break;
        case HCD_PORT_STATE_ENABLED:
            // Continue with auto suspend from light sleep callback
            ports_to_suspend[num_pending++] = ports_to_suspend[i];
            break;
        default:
            // In other state (port resetting, in recovery, resuming..) it does not make sense to continue
            // with the auto suspend sequence, the port state is not correct for the suspend
            return ESP_ERR_NOT_FINISHED;
        }
    }

    if (num_pending == 0) {
        return ESP_OK;
    }

    // Endpoints of all the devices are halted and flushed at once, regardless of the root port they hang off
    ESP_RETURN_ON_ERROR(usbh_devs_halt_flush_all_sync(), HUB_DRIVER_TAG, "Devs halt/flush failed");

    for (int i = 0; i < num_pending; i++) {
        const esp_err_t ret = hcd_port_command(ports_to_suspend[i]->constant.hdl, HCD_PORT_CMD_SUSPEND_LIGHT_SLEEP);
        if (ret != ESP_OK) {
            ESP_LOGE(HUB_DRIVER_TAG, "Root port %d suspend cmd failed: %s",
                     ports_to_suspend[i]->constant.index, esp_err_to_name(ret));
            // Never leave one bus suspended and another one active. The root ports that were already suspended are
            // resumed (resume blocks, so it is deferred to hub_process()) and no deferred suspend event is delivered
            HUB_DRIVER_ENTER_CRITICAL();
            for (int j = 0; j < i; j++) {
                ports_to_suspend[j]->dynamic.light_sleep_auto_pm = 0;
            }
            HUB_DRIVER_EXIT_CRITICAL();
            root_pm_abort_suspend();
            return ret;
        }
        HUB_DRIVER_ENTER_CRITICAL();
        ports_to_suspend[i]->dynamic.light_sleep_auto_pm = 1;
        ports_to_suspend[i]->dynamic.state = ROOT_PORT_STATE_SUSPENDED;
        HUB_DRIVER_EXIT_CRITICAL();
    }

    return ESP_OK;
}

#endif // AUTO_PM_LIGHT_SLEEP


esp_err_t hub_node_recycle(unsigned int node_uid)
{
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    HUB_DRIVER_EXIT_CRITICAL();
    esp_err_t ret;

    dev_tree_node_t *dev_tree_node = dev_tree_node_get_by_uid(node_uid);
    HUB_DRIVER_CHECK(dev_tree_node != NULL, ESP_ERR_NOT_FOUND);

    if (dev_tree_node->parent == NULL) {
        // Root Hub Ports
        root_hub_port_t *root_hub_port = (root_hub_port_t *)hcd_port_get_context(dev_tree_node->root_port_hdl);
        HUB_DRIVER_CHECK(root_hub_port != NULL, ESP_ERR_NOT_FOUND);
        ret = root_port_recycle(root_hub_port);
    } else {
#if ENABLE_USB_HUBS
        ret = ext_hub_port_recycle(dev_tree_node->parent, dev_tree_node->port_num);
        if (ret != ESP_OK) {
            ESP_LOGE(HUB_DRIVER_TAG, "Ext hub port recycle error: %s", esp_err_to_name(ret));
        }
#else
        ESP_LOGW(HUB_DRIVER_TAG, "Recycling External Port is not available (External Hub support disabled)");
        ret = ESP_ERR_NOT_SUPPORTED;
#endif // ENABLE_USB_HUBS
    }

    if (ret == ESP_OK) {
        ESP_ERROR_CHECK(dev_tree_node_remove_by_parent(dev_tree_node->parent, dev_tree_node->port_num));
    }

    return ret;
}

esp_err_t hub_node_reset(unsigned int node_uid)
{
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    HUB_DRIVER_EXIT_CRITICAL();
    esp_err_t ret;

    dev_tree_node_t *dev_tree_node = dev_tree_node_get_by_uid(node_uid);
    HUB_DRIVER_CHECK(dev_tree_node != NULL, ESP_ERR_NOT_FOUND);

    if (dev_tree_node->parent == NULL) {
        ret = hcd_port_command(dev_tree_node->root_port_hdl, HCD_PORT_CMD_RESET);
        if (ret != ESP_OK) {
            ESP_LOGE(HUB_DRIVER_TAG, "Failed to issue root port reset");
        } else {
            ret = dev_tree_node_reset_completed(NULL, dev_tree_node->port_num);
        }
    } else {
#if ENABLE_USB_HUBS
        ret = ext_hub_port_reset(dev_tree_node->parent, dev_tree_node->port_num);
        if (ret != ESP_OK) {
            ESP_LOGE(HUB_DRIVER_TAG, "Ext hub port reset error: %s", esp_err_to_name(ret));
        }
#else
        ESP_LOGW(HUB_DRIVER_TAG, "Resetting External Port is not available (External Hub support disabled)");
        ret = ESP_ERR_NOT_SUPPORTED;
#endif // ENABLE_USB_HUBS
    }
    return ret;
}

esp_err_t hub_node_active(unsigned int node_uid)
{
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    HUB_DRIVER_EXIT_CRITICAL();
    esp_err_t ret;

    dev_tree_node_t *dev_tree_node = dev_tree_node_get_by_uid(node_uid);
    HUB_DRIVER_CHECK(dev_tree_node != NULL, ESP_ERR_NOT_FOUND);

    if (dev_tree_node->parent == NULL) {
        // Root port no need to be activated
        ret = ESP_OK;
    } else {
#if ENABLE_USB_HUBS
        // External Hub port
        ret = ext_hub_port_active(dev_tree_node->parent, dev_tree_node->port_num);
        if (ret != ESP_OK) {
            ESP_LOGE(HUB_DRIVER_TAG, "Ext hub port activation error: %s", esp_err_to_name(ret));
        }
#else
        ESP_LOGW(HUB_DRIVER_TAG, "Activating External Port is not available (External Hub support disabled)");
        ret = ESP_ERR_NOT_SUPPORTED;
#endif // ENABLE_USB_HUBS
    }
    return ret;
}

esp_err_t hub_node_disable(unsigned int node_uid)
{
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    HUB_DRIVER_EXIT_CRITICAL();
    esp_err_t ret;

    dev_tree_node_t *dev_tree_node = dev_tree_node_get_by_uid(node_uid);
    HUB_DRIVER_CHECK(dev_tree_node != NULL, ESP_ERR_NOT_FOUND);

    if (dev_tree_node->parent == NULL) {
        root_hub_port_t *root_hub_port = (root_hub_port_t *)hcd_port_get_context(dev_tree_node->root_port_hdl);
        HUB_DRIVER_CHECK(root_hub_port != NULL, ESP_ERR_NOT_FOUND);
        ret = root_port_disable(root_hub_port);
    } else {
#if ENABLE_USB_HUBS
        // External Hub port
        ret = ext_hub_port_disable(dev_tree_node->parent, dev_tree_node->port_num);
#else
        ESP_LOGW(HUB_DRIVER_TAG, "Disabling External Port is not available (External Hub support disabled)");
        ret = ESP_ERR_NOT_SUPPORTED;
#endif // ENABLE_USB_HUBS
    }
    return ret;
}

esp_err_t hub_dev_new(uint8_t dev_addr)
{
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    HUB_DRIVER_EXIT_CRITICAL();

    esp_err_t ret;
#if ENABLE_USB_HUBS
    ret = ext_hub_new_dev(dev_addr);
#else
    // Verify the device descriptor and if the bDeviceClass is a Hub class,
    // show the warning message, that Hub support feature is not enabled
    usb_device_handle_t dev_hdl = NULL;
    const usb_device_desc_t *device_desc = NULL;
    // Open device
    if (usbh_devs_open(dev_addr, &dev_hdl) == ESP_OK) {
        // Get Device Descriptor
        if (usbh_dev_get_desc(dev_hdl, &device_desc) == ESP_OK) {
            if (device_desc->bDeviceClass == USB_CLASS_HUB) {
                ESP_LOGW(HUB_DRIVER_TAG, "External Hubs support disabled, Hub device was not initialized");
            }
        }
        // Close device
        ESP_ERROR_CHECK(usbh_dev_close(dev_hdl));
    }
    // Nothing to do, while Hubs support is not enabled
    ret = ESP_ERR_NOT_SUPPORTED;
#endif // ENABLE_USB_HUBS
    return ret;
}

esp_err_t hub_dev_gone(uint8_t dev_addr)
{
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    HUB_DRIVER_EXIT_CRITICAL();

    esp_err_t ret;
#if ENABLE_USB_HUBS
    ret = ext_hub_dev_gone(dev_addr);
#else
    // Nothing to do, while Hubs support is not enabled
    ret = ESP_ERR_NOT_SUPPORTED;
#endif // ENABLE_USB_HUBS
    return ret;
}

#if (ENABLE_USB_HUBS)
esp_err_t hub_notify_all_free(void)
{
    HUB_DRIVER_ENTER_CRITICAL();
    HUB_DRIVER_CHECK_FROM_CRIT(p_hub_driver_obj != NULL, ESP_ERR_INVALID_STATE);
    HUB_DRIVER_EXIT_CRITICAL();

    ext_hub_mark_all_free();

    return ESP_OK;
}
#endif // ENABLE_USB_HUBS

esp_err_t hub_process(void)
{
    HUB_DRIVER_ENTER_CRITICAL();
    uint32_t action_flags = p_hub_driver_obj->dynamic.flags.actions;
    p_hub_driver_obj->dynamic.flags.actions = HUB_DRIVER_ACTION_NONE;
    HUB_DRIVER_EXIT_CRITICAL();

    root_pm_outcome_t pm = { 0 };
    while (action_flags) {
#if ENABLE_USB_HUBS
        if (action_flags & HUB_DRIVER_ACTION_EXT_PORT) {
            ESP_ERROR_CHECK(ext_port_process());
        }
        if (action_flags & HUB_DRIVER_ACTION_EXT_HUB) {
            ESP_ERROR_CHECK(ext_hub_process());
        }
#endif // ENABLE_USB_HUBS
        if (action_flags & HUB_DRIVER_ACTION_ROOT0_EVENT) {
            root_port_handle_events(&p_hub_driver_obj->root_hub_ports[0]);
        }
        if (action_flags & HUB_DRIVER_ACTION_ROOT0_REQ) {
            root_port_req(&p_hub_driver_obj->root_hub_ports[0], &pm);
        }
#if HCD_NUM_PORTS > 1
        if (action_flags & HUB_DRIVER_ACTION_ROOT1_EVENT) {
            root_port_handle_events(&p_hub_driver_obj->root_hub_ports[1]);
        }
        if (action_flags & HUB_DRIVER_ACTION_ROOT1_REQ) {
            root_port_req(&p_hub_driver_obj->root_hub_ports[1], &pm);
        }
#endif // HCD_NUM_PORTS > 1
        if (pm.suspend_refused) {
            // A root port with an active device keeps the whole Host active: the suspend is not propagated to the
            // clients and the root ports that did suspend are resumed again
            pm.suspend_refused = false;
            pm.dev_ctrl &= ~USBH_DEV_SUSPEND_EVT;
            root_pm_abort_suspend();
        }
        if (!root_pm_resume_retry_pending()) {
            // Devices are resumed only once all the root ports are resumed
            root_pm_flush(&pm);
        }
        HUB_DRIVER_ENTER_CRITICAL();
        action_flags = p_hub_driver_obj->dynamic.flags.actions;
        p_hub_driver_obj->dynamic.flags.actions = HUB_DRIVER_ACTION_NONE;
        HUB_DRIVER_EXIT_CRITICAL();
    }
    // Do not hold the device actions back beyond this call, if the port event of a deferred resume did not arrive
    root_pm_flush(&pm);

    return ESP_OK;
}
