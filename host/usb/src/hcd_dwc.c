/*
 * SPDX-FileCopyrightText: 2015-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>
#include <sys/queue.h>
#include "sdkconfig.h"
#include "usb_host_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_private/critical_section.h"
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_memory_utils.h"

#include "hal/usb_dwc_hal.h"
#include "hcd.h"
#include "usb_private.h"
#include "usb/usb_types_ch9.h"

#include "esp_cache.h"
#include "esp_private/esp_cache_private.h"

#include "esp_idf_version.h"
// For USB PHY Compatibility in IDF 5.x
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
#include "soc/usb_dwc_periph.h"
#else
#include "soc/usb_periph.h"
#endif

// ----------------------------------------------------- Macros --------------------------------------------------------

#define ALIGN_UP(num, align)    ((align) == 0 ? (num) : (((num) + ((align) - 1)) & ~((align) - 1)))

// --------------------- Constants -------------------------

#define INIT_DELAY_MS                           30  // A delay of at least 25ms to enter Host mode. Make it 30ms to be safe
#define DEBOUNCE_DELAY_MS                       CONFIG_USB_HOST_DEBOUNCE_DELAY_MS
#define RESET_HOLD_MS                           CONFIG_USB_HOST_RESET_HOLD_MS
#define RESET_RECOVERY_MS                       CONFIG_USB_HOST_RESET_RECOVERY_MS
#define RESUME_HOLD_MS                          CONFIG_USB_HOST_RESUME_HOLD_MS
#define RESUME_RECOVERY_MS                      CONFIG_USB_HOST_RESUME_RECOVERY_MS
#define SUSPEND_ENTRY_MS                        CONFIG_USB_HOST_SUSPEND_ENTRY_MS

// ----------------------- Configs -------------------------

#ifdef CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM      // In esp32p4 and esp32s31, the USB-DWC internal DMA can access external RAM
#define XFER_DESC_LIST_CAPS                     (MALLOC_CAP_DMA | MALLOC_CAP_CACHE_ALIGNED | MALLOC_CAP_SPIRAM)
#else
#define XFER_DESC_LIST_CAPS                     (MALLOC_CAP_DMA | MALLOC_CAP_CACHE_ALIGNED | MALLOC_CAP_INTERNAL)
#endif

#define FRAME_LIST_LEN                          USB_HAL_FRAME_LIST_LEN_32
#define NUM_XFER_SLOTS                          2
#define XACT_ERR_RETRY_LIMIT                    2 // Max retries of a transfer after a XactErr (3 attempts in total, per the DWC_otg programming guide)

#define XFER_LIST_LEN_CTRL                      3   // One descriptor for each stage
#define XFER_LIST_LEN_BULK                      2   // One descriptor for transfer, one to support an extra zero length packet
// Periodic transfer descriptor lists: Same length as the frame list makes it easier to schedule. Must be power of 2
// FS: Must be 2-64. HS: Must be 8-256. See USB-OTG databook Table 5-47
#define XFER_LIST_LEN_INTR                      FRAME_LIST_LEN
#define XFER_LIST_LEN_ISOC                      64  // Implement longer ISOC transfer list to give us enough space for additional timing margin
#define XFER_LIST_ISOC_MARGIN                   3   // The 1st ISOC transfer is scheduled 3 (micro)frames later so we have enough timing margin

/*
 * Buffer DMA mode requires buffer DMA support in the esp-idf HAL (USB_DWC_HAL_HAS_BUFFER_DMA).
 * On misconfiguration (Buffer DMA selected in Kconfig, HAL without support), fail the build here.
 */
#if defined(CONFIG_USB_HOST_DMA_MODE_BUFFER) && !defined(USB_DWC_HAL_HAS_BUFFER_DMA)
#error "Buffer DMA mode is not supported by the esp-idf HAL. Use the Scatter-Gather DMA mode instead"
#endif

// ------------------------ Internal --------------------------

/**
 * @brief Values for the HCD to use in the URBs hcd_var field
 *
 * The URB object has a hcd_var member for host stack's internal use. The following values will be set in
 * hcd_var in order to keep track of state of an URB within the HCD.
 */
#define URB_HCD_STATE_IDLE                      0   // The URB is not enqueued in an HCD pipe
#define URB_HCD_STATE_PENDING                   1   // The URB is enqueued and pending execution
#define URB_HCD_STATE_INFLIGHT                  2   // The URB is currently in flight
#define URB_HCD_STATE_DONE                      3   // The URB has completed execution or is retired, and is waiting to be dequeued

// -------------------- Convenience ------------------------

const char *HCD_DWC_TAG = "HCD DWC";

DEFINE_CRIT_SECTION_LOCK_STATIC(hcd_lock);
#define HCD_ENTER_CRITICAL_ISR()       esp_os_enter_critical_isr(&hcd_lock)
#define HCD_EXIT_CRITICAL_ISR()        esp_os_exit_critical_isr(&hcd_lock)
#define HCD_ENTER_CRITICAL()           esp_os_enter_critical(&hcd_lock)
#define HCD_EXIT_CRITICAL()            esp_os_exit_critical(&hcd_lock)

#define HCD_CHECK(cond, ret_val) ({                                         \
            if (!(cond)) {                                                  \
                return (ret_val);                                           \
            }                                                               \
})
#define HCD_CHECK_FROM_CRIT(cond, ret_val) ({                               \
            if (!(cond)) {                                                  \
                HCD_EXIT_CRITICAL();                                        \
                return ret_val;                                             \
            }                                                               \
})

// ----------------------- Cache sync ----------------------

/**
 * @brief Cache sync macros
 *
 * Cache sync is required when DMA capable memory can reside in cached memory:
 * either internal RAM is cached (SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE, e.g. esp32p4),
 * or DMA capable memory is allocated in PSRAM (CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM).
 * For SOCs where all DMA capable memory is in non-cacheable memory this is no-operation
 *
 * esp32p4:     Both the internal and external RAM is cached, thus we must awlays compile the CACHED_MEMORY_SYNC
 *              regardless the CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM is enabled or not, to cache sync both RAM types
 * esp32s31:    Only the external RAM is cached, thus we must compile the CACHED_MEMORY_SYNC only when the
 *              CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM is enabled to cache-sync only the external RAM.
 * other SOCs:  Either the DMA Capable memory reside in non-cached memory
 *              Or the DWC2 internal DMA can't access the external RAM
 *              Both, the CACHED_MEMORY_SYNC and CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM are coplied out
 */
#if SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE || CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM
#define CACHED_MEMORY_SYNC                          1
#else
#define CACHED_MEMORY_SYNC                          0
#endif // SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE || CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM

#if CACHED_MEMORY_SYNC
#define CACHE_SYNC_FRAME_LIST(frame_list)           cache_sync_frame_list(frame_list)
#if DWC_DMA_MODE_DESC
#define CACHE_SYNC_XFER_DESCRIPTOR_LIST_M2C(urb_slot)   cache_sync_xfer_descriptor_list(urb_slot, true)
#define CACHE_SYNC_XFER_DESCRIPTOR_LIST_C2M(urb_slot)   cache_sync_xfer_descriptor_list(urb_slot, false)
#else // DWC_DMA_MODE_DESC
#define CACHE_SYNC_XFER_DESCRIPTOR_LIST_M2C(urb_slot)
#define CACHE_SYNC_XFER_DESCRIPTOR_LIST_C2M(urb_slot)
#endif // DWC_DMA_MODE_DESC
#define CACHE_SYNC_DATA_BUFFER_M2C(pipe, urb)           cache_sync_data_buffer(pipe, urb, true)
#define CACHE_SYNC_DATA_BUFFER_C2M(pipe, urb)           cache_sync_data_buffer(pipe, urb, false)
#else // CACHED_MEMORY_SYNC
#define CACHE_SYNC_FRAME_LIST(frame_list)
#define CACHE_SYNC_XFER_DESCRIPTOR_LIST_M2C(urb_slot)
#define CACHE_SYNC_XFER_DESCRIPTOR_LIST_C2M(urb_slot)
#define CACHE_SYNC_DATA_BUFFER_M2C(pipe, urb)
#define CACHE_SYNC_DATA_BUFFER_C2M(pipe, urb)
#endif // CACHED_MEMORY_SYNC

// ------------------------------------------------------ Types --------------------------------------------------------

typedef struct pipe_obj pipe_t;
typedef struct port_obj port_t;

/**
 * @brief Control transfer stage index
 */
typedef enum {
    CTRL_XFER_STAGE_SETUP = 0,   /**< Setup stage */
    CTRL_XFER_STAGE_DATA = 1,    /**< Data stage */
    CTRL_XFER_STAGE_STATUS = 2,  /**< Status stage */
} ctrl_xfer_stage_t;

/**
 * @brief Bulk transfer stage index
 *
 * @note Only relevant for buffer DMA mode, where an OUT transfer that requires a zero length packet is executed
 *       as two separate channel activations (data stage followed by ZLP stage). In descriptor DMA mode the whole
 *       transfer runs to completion in a single channel activation.
 */
typedef enum {
    BULK_XFER_STAGE_DATA = 0,    /**< Main data stage */
    BULK_XFER_STAGE_ZLP = 1,     /**< Zero length packet stage */
} bulk_xfer_stage_t;

#if DWC_DMA_MODE_DESC
/**
 * @brief Object representing a single slot of a pipe's multi slot implementation for descriptor DMA mode
 */
typedef struct {
    void *xfer_desc_list;
    int xfer_desc_list_len_bytes;           // Only for cache msync
    urb_t *urb;
    union {
        struct {
            uint32_t data_stg_in: 1;        // Data stage of the control transfer is IN
            uint32_t data_stg_skip: 1;      // Control transfer has no data stage
            ctrl_xfer_stage_t cur_stg: 2;   // Current control transfer stage
            uint32_t reserved28: 28;
        } ctrl;                             // Control transfer related
        struct {
            uint32_t zero_len_packet: 1;    // Added a zero length packet, so transfer consists of 2 QTDs
            uint32_t reserved31: 31;
        } bulk;                             // Bulk transfer related
        struct {
            uint32_t num_qtds: 8;           // Number of transfer descriptors filled (excluding zero length packet)
            uint32_t zero_len_packet: 1;    // Added a zero length packet, so true number descriptors is num_qtds + 1
            uint32_t reserved23: 23;
        } intr;                             // Interrupt transfer related
        struct {
            uint32_t num_qtds: 8;           // Number of transfer descriptors filled (including NULL descriptors)
            uint32_t interval: 8;           // Interval (in number of SOF i.e., ms)
            uint32_t start_idx: 8;          // Index of the first transfer descriptor in the list
            uint32_t next_start_idx: 8;     // Index for the first descriptor of the next slot
        } isoc;
        uint32_t val;
    } flags;
    union {
        struct {
            uint32_t executing: 1;          // The slot is currently executing
            uint32_t was_canceled: 1;       // Slot was done due to a cancellation (i.e., a halt request)
            uint32_t reserved6: 6;
            uint32_t stop_idx: 8;           // The descriptor index when the channel was halted
            hcd_pipe_event_t pipe_event: 8; // The pipe event when the slot was done
            uint32_t reserved8: 8;
        };
        uint32_t val;
    } status_flags;                         // Status flags for the slot
} urb_slot_t;

#else // DWC_DMA_MODE_DESC

/** Split phase awaiting a software-scheduled channel activation. */
typedef enum {
    SPLIT_PENDING_NONE,       /**< No split phase is waiting. */
    SPLIT_PENDING_START,      /**< Retry or start the next packet. */
    SPLIT_PENDING_COMPLETE,   /**< Retrieve the current packet's result from the TT. */
} split_pending_t;

/**
 * @brief Object representing a single slot of a pipe's multi slot implementation for buffer DMA mode
 */
typedef struct {
    urb_t *urb;
    union {
        struct {
            uint32_t data_stg_in: 1;        // Data stage of the control transfer is IN
            uint32_t data_stg_skip: 1;      // Control transfer has no data stage
            ctrl_xfer_stage_t cur_stg: 2;   // Current control transfer stage
            uint32_t data_stg_actual_bytes: 16; // IN data stage actual length
            uint32_t reserved12: 12;
        } ctrl;                             // Control transfer related
        struct {
            uint32_t zero_len_packet: 1;    // A ZLP must be sent after the main data transfer (OUT, MPS multiple)
            bulk_xfer_stage_t cur_stg: 1;   // Current bulk transfer stage
            uint32_t actual_bytes: 20;      // Actual bytes transferred (IN: from HAL; OUT: = num_bytes)
            uint32_t reserved10: 10;
        } bulk;                             // Bulk transfer related
        struct {
            uint32_t zero_len_packet: 1;    // A ZLP must be sent after the main data transfer (OUT, MPS multiple)
            uint32_t done: 1;               // The whole transfer has completed (short/ZLP packet, or buffer full); no more (micro)frame activations
            uint32_t cur_pkt_len: 11;       // Length of the packet currently being attempted. Used to compute actual bytes transferred once the activation completes, and to resume on a retry (NAK/FrmOvrun/DataTglErr/XactErr)
            uint32_t actual_bytes: 19;      // Bytes successfully transferred so far (excludes the ZLP)
        } intr;                             // Interrupt transfer related (one MPS-sized packet per (micro)frame activation)
        uint32_t val;
    } flags;
    union {
        struct {
            uint32_t executing: 1;          // The slot is currently executing
            uint32_t was_canceled: 1;       // Slot was done due to a cancellation (i.e., a halt request)
            uint32_t reserved6: 6;
            hcd_pipe_event_t pipe_event: 8; // The pipe event when the slot was done
            uint32_t reserved16: 16;
        };
        uint32_t val;
    } status_flags;                         // Status flags for the slot
} urb_slot_t;

#endif // DWC_DMA_MODE_DESC

/**
 * @brief Object representing a pipe in the HCD layer
 */
struct pipe_obj {
    // URB queuing related
    TAILQ_HEAD(tailhead_urb_pending, urb_s) pending_urb_tailq;
    TAILQ_HEAD(tailhead_urb_done, urb_s) done_urb_tailq;
    int num_urb_pending;
    int num_urb_done;
    // Multi-slot control
    urb_slot_t *urb_slots[NUM_XFER_SLOTS];      // Multi-slot pipeline (double-buffered: fill/exec/parse)
    union {
        struct {
            uint32_t num_to_fill: 2;            // Number of slots that can be filled
            uint32_t num_to_exec: 2;            // Number of slots that are filled and need to be executed
            uint32_t num_to_parse: 2;           // Number of slots completed execution and waiting to be parsed
            uint32_t reserved2: 2;
            uint32_t wr_idx: 1;                 // Index of the next slot to fill. Bit width must allow NUM_XFER_SLOTS to wrap automatically
            uint32_t rd_idx: 1;                 // Index of the current slot in-flight. Bit width must allow NUM_XFER_SLOTS to wrap automatically
            uint32_t fr_idx: 1;                 // Index of the next slot to parse. Bit width must allow NUM_XFER_SLOTS to wrap automatically
            uint32_t is_executing: 1;           // One of the slots is in flight
            uint32_t reserved20: 20;
        };
        uint32_t val;
    } urb_slot_ring;
    // HAL related
    usb_dwc_hal_chan_t *chan_obj;
    usb_dwc_hal_ep_char_t ep_char;
    // Port related
    port_t *port;                           // The port to which this pipe is routed through
    TAILQ_ENTRY(pipe_obj) tailq_entry;      // TailQ entry for port's list of pipes
    // Pipe status/state/events related
    hcd_pipe_state_t state;
    hcd_pipe_event_t last_event;
#if DWC_DMA_MODE_BUFFER
    unsigned int xact_err_cnt;              // Number of consecutive XactErr retries of the in-flight transfer (Buffer DMA mode)
    uint32_t next_due_tick;                 // Port SOF tick at which this periodic Buffer DMA INTR pipe must next be (re=)armed.
    uint32_t last_service_tick;             // Port SOF tick of the most recently armed periodic Buffer DMA INTR transaction.
    split_pending_t split_pending;          /**< Split phase waiting for its next microframe. */
    uint32_t split_due_tick;                /**< Earliest SOF tick at which the pending phase can be armed. */
#endif // DWC_DMA_MODE_BUFFER
    volatile TaskHandle_t task_waiting_pipe_notif;  // Task handle used for internal pipe events. Set by waiter, cleared by notifier
    union {
        struct {
            uint32_t waiting_halt: 1;
            uint32_t pipe_cmd_processing: 1;
            uint32_t has_urb: 1;            // Indicates there is at least one URB either pending (deferred), in-flight, or done
            uint32_t reserved29: 29;
        };
        uint32_t val;
    } cs_flags;
    // Pipe callback and context
    hcd_pipe_callback_t callback;
    void *callback_arg;
    void *context;
};

/**
 * @brief Object representing a port in the HCD layer
 */
struct port_obj {
    usb_dwc_hal_context_t *hal;
    void *frame_list;
    // Pipes routed through this port
    TAILQ_HEAD(tailhead_pipes_idle, pipe_obj) pipes_idle_tailq;
    TAILQ_HEAD(tailhead_pipes_queued, pipe_obj) pipes_active_tailq;
    int num_pipes_idle;
    int num_pipes_queued;
    // Port status, state, and events
    hcd_port_state_t state;
    usb_speed_t speed;
    hcd_port_event_t last_event;
    volatile TaskHandle_t task_waiting_port_notif;  // Task handle used for internal port events. Set by waiter, cleared by notifier
    union {
        struct {
            uint32_t event_pending: 1;              // The port has an event that needs to be handled
            uint32_t event_processing: 1;           // The port is current processing (handling) an event
            uint32_t cmd_processing: 1;             // Used to indicate command handling is ongoing
            uint32_t disable_requested: 1;
            uint32_t conn_dev_ena: 1;               // Used to indicate the port is connected to a device that has been reset
            uint32_t periodic_scheduling_enabled: 1;
            uint32_t reserved26: 26;
        };
        uint32_t val;
    } flags;
    int periph_idx;                                 // Peripheral index of this port. Used for initialization check
#if DWC_DMA_MODE_BUFFER
    int num_pipes_intr_active;                      // Number of INTR pipes (Buffer DMA mode) with an in-flight transfer. The SOF interrupt is enabled/disabled based on this.
    uint32_t sof_tick;                              // Software SOF tick for Buffer DMA periodic scheduling. Unlike HFNUM, it does not wrap every 0x4000 frames.
    uint32_t last_sof_frame;                        /**< HFNUM value used to account for missed SOF interrupts. */
#endif // DWC_DMA_MODE_BUFFER
    // FIFO related
    usb_dwc_hal_fifo_config_t fifo_config;          // FIFO config to be applied at HAL level
    // Port callback and context
    hcd_port_callback_t callback;
    void *callback_arg;
    SemaphoreHandle_t port_mux;
    void *context;
    intr_handle_t isr_hdl;       // Interrupt handle for this root port (USB-OTG peripheral)
};

// With s_port_inited[] we can check if a port has been initialized -> to provide singleton handle for each root port
// Each peripheral is a root port
static bool s_port_inited[HCD_NUM_PORTS] = {0};

/**
 * @brief Check whether a pipe uses split transactions
 *
 * A pipe uses split transactions when its endpoint characteristics carry a transaction translator (TT) route.
 * The device is full-/low-speed behind a high-speed hub, so every transaction on the pipe is translated by the TT in that hub.
 * The route is validated at pipe allocation to be either fully zero or fully valid, so hub_addr alone is decisive.
 *
 * @param[in] pipe Pipe object
 * @return true for a split pipe, false for a non-split or descriptor DMA pipe
 */
static inline bool pipe_is_split(const pipe_t *pipe)
{
#if DWC_DMA_MODE_BUFFER
    return pipe->ep_char.split.hub_addr != 0;
#else
    (void)pipe;
    return false;
#endif // DWC_DMA_MODE_BUFFER
}

// ------------------------------------------------- Forward Declare ---------------------------------------------------

// --------------------- Cache sync ------------------------

#if CACHED_MEMORY_SYNC
/**
 * @brief Check if the Frame List resides in cacheable memory and thus requires cache sync
 *
 * The Frame List is always allocated in internal RAM. On SOCs where internal memory is accessed
 * via L1 cache (e.g. esp32p4) it is cacheable. On other SOCs (e.g. esp32s31) internal RAM is not
 * cached, so no sync is needed.
 */
static inline bool frame_list_sync_needed(const void *frame_list)
{
#if SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE
    (void)frame_list;
    return true;
#else
    return esp_ptr_external_ram(frame_list);
#endif // SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE
}

/**
 * @brief Sync Frame List from cache to memory
 */
static inline void cache_sync_frame_list(void *frame_list)
{
    if (!frame_list_sync_needed(frame_list)) {
        return;
    }
    esp_err_t ret = esp_cache_msync(frame_list, FRAME_LIST_LEN * sizeof(uint32_t), 0);
    assert(ret == ESP_OK);
    (void)ret;
}

#if DWC_DMA_MODE_DESC
/**
 * @brief Sync Transfer Descriptor List
 * @note Transfer Descriptor List is only available in the Descriptor DMA
 *
 * @note The descriptor list is always in cacheable memory when this function is compiled in:
 *       either internal RAM is cached (SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE), or it is allocated in PSRAM
 *
 * @param[in] urb_slot   URB slot that holds the Transfer Descriptor List
 * @param[in] mem_to_cache Direction of cache sync
 */
static inline void USB_HOST_ISR_ATTR cache_sync_xfer_descriptor_list(urb_slot_t *urb_slot, bool mem_to_cache)
{
    esp_err_t ret = esp_cache_msync(urb_slot->xfer_desc_list, urb_slot->xfer_desc_list_len_bytes, mem_to_cache ? ESP_CACHE_MSYNC_FLAG_DIR_M2C : 0);
    assert(ret == ESP_OK);
    (void)ret;
}
#endif // DWC_DMA_MODE_DESC

/**
 * @brief Sync Transfer data buffer
 *
 * This function must be called before a URB is enqueued or dequeued.
 * Based on transfer direction (IN/OUT), this function will msync the data buffer associated with this URB.
 *
 * The operation depends on the transfer direction and on whether the buffer is about to be processed
 * (enqueue) or was just processed (dequeue):
 * - Enqueue (all directions): writeback (C2M). For OUT/CTRL this pushes the data the host is about to
 *   send. For IN it cleans any dirty lines left by prior CPU writes (e.g. a memset of the buffer): on a
 *   write-back cache that the DMA does not snoop, a dirty line evicted after the DMA has written its
 *   memory would be written back over the received data, corrupting it. Cleaning at enqueue removes that
 *   hazard. This is only observable for transfers larger than the D-cache, where a full buffer write
 *   cannot stay resident until the dequeue-time invalidate.
 * - Dequeue (IN/CTRL): invalidate (M2C) so the CPU reads the DMA-received data rather than stale cached
 *   copies.
 *
 * @note Here we also accept UNALIGNED data, for cases where the class drivers force overwrite the allocated data slots
 * @note The data buffer is always in cacheable memory when this function is compiled in:
 *       either internal RAM is cached (SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE), or it is allocated in PSRAM
 *
 * @param[in] pipe Pipe belonging to this data buffer
 * @param[in] urb  URB belonging to this data buffer
 * @param[in] done Whether data buffer was just processed or is about to be processed
 */
static inline void cache_sync_data_buffer(pipe_t *pipe, urb_t *urb, bool done)
{
    const bool is_in = pipe->ep_char.bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
    const bool is_ctrl = (pipe->ep_char.type == USB_DWC_XFER_TYPE_CTRL);
    // Writeback at enqueue for every direction (!done); invalidate at dequeue for IN/CTRL (is_in || is_ctrl)
    if (!done || is_in || is_ctrl) {
        // Enqueue: writeback (C2M). Dequeue: invalidate (M2C). UNALIGNED permits non-cache-line-aligned buffers.
        uint32_t flags = (done) ? ESP_CACHE_MSYNC_FLAG_DIR_M2C
                         : (ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        esp_err_t ret = esp_cache_msync(urb->transfer.data_buffer, urb->transfer.data_buffer_size, flags);
        assert(ret == ESP_OK);
        (void)ret;
    }
}
#endif // CACHED_MEMORY_SYNC

// ------------------- Convenience functions ----------------------

#if DWC_DMA_MODE_BUFFER
/**
 * @brief Set transfer size length for a Buffer DMA IN transfer
 *
 * DWC2 Buffer DMA rule for programmed IN transfer sizes (databook §5.4.41 HCTSIZi.XferSize; programming guide
 * §3.4 step 5): the transfer size must be n * MPS, with n > 0. Rounding up is safe: a short packet terminates
 * the transfer early and the HAL reports the true number of received bytes.
 *
 * @note Every Buffer DMA IN length must be derived here, so that the buffer headroom reserved on enqueue
 *       (see check_in_buffer_headroom()) always matches the length the channel is activated with.
 *
 * @param num_bytes Requested transfer length in bytes (may be 0)
 * @param mps Endpoint maximum packet size
 * @return Transfer size to program, always a non-zero multiple of MPS
 */
static inline int buffer_in_xfer_len(int num_bytes, int mps)
{
    const int xfer_len = ((num_bytes + mps - 1) / mps) * mps;
    return (xfer_len > 0) ? xfer_len : mps;     // A zero length IN is still one MPS sized buffer (n > 0)
}
#endif // DWC_DMA_MODE_BUFFER

// ------------------- Slot Control ----------------------

/**
 * @brief Check if an inactive slot can be filled with a pending URB
 *
 * @param pipe Pipe object
 * @return true There are one or more pending URBs, and the inactive slot is yet to be filled
 * @return false Otherwise
 */
static inline bool USB_HOST_ISR_ATTR _slot_can_fill(pipe_t *pipe)
{
    // We can only fill if there are pending URBs and at least one unfilled slot
    if (pipe->num_urb_pending > 0 && pipe->urb_slot_ring.num_to_fill > 0) {
        return true;
    } else {
        return false;
    }
}

/**
 * @brief Fill an empty slot with
 *
 * This function will:
 * - Remove an URB from the pending tailq
 * - Fill that URB into the inactive slot
 *
 * @note _slot_can_fill() must return true before calling this function
 *
 * @param pipe Pipe object
 */
static void _slot_fill(pipe_t *pipe);

/**
 * @brief Check if there are more filled slots than can be executed
 *
 * @param pipe Pipe object
 * @return true There are more filled slots to be executed
 * @return false No more slots to execute
 */
static inline bool USB_HOST_ISR_ATTR _slot_can_exec(pipe_t *pipe)
{
    // We can only execute if there is not already a slot executing and if there are filled slots awaiting execution
    if (!pipe->urb_slot_ring.is_executing && pipe->urb_slot_ring.num_to_exec > 0) {
        return true;
    } else {
        return false;
    }
}

/**
 * @brief Execute the next filled slot
 *
 * - Must have called _slot_can_exec() before calling this function
 * - Will start the execution of the slot
 *
 * @param pipe Pipe object
 */
static void _slot_exec(pipe_t *pipe);

/**
 * @brief Check if a slot as completed execution
 *
 * This should only be called after receiving a USB_DWC_HAL_CHAN_EVENT_CPLT event to check if a slot is actually
 * done.
 *
 * @param pipe Pipe object
 * @return true Slot complete
 * @return false Slot not complete
 */
static inline bool USB_HOST_ISR_ATTR _slot_check_done(pipe_t *pipe);

/**
 * @brief Check if an in-flight slot can be continued (armed for its next activation)
 * @note This function is needed only for Buffer DMA
 *
 * This should only be called after _slot_check_done() has reported the slot as not complete, i.e. before _slot_exec_cont().
 *
 * Interrupt transfers: the next activation re-arms at data_buffer + actual_bytes: _slot_arm_intr(), an address the
 * HAL requires to be DWORD aligned. A re-arm is needed after a full MPS packet, so a misaligned address means
 * a non-DWORD-aligned MPS endpoint did not short-packet-terminate. Such a transfer must not be continued
 * (it would assert in the HAL) and must be failed.
 *
 * All other transfer types run their continuations on aligned addresses and can always be continued.
 *
 * @param pipe Pipe object
 * @return true Slot can be continued
 * @return false Slot cannot be continued
 */
static inline bool _slot_can_cont(pipe_t *pipe);

/**
 * @brief Verify the result of a completed transfer against USB protocol rules
 *
 * Buffer DMA mode: the core reports XferCompl without validating the transfer's result against the USB protocol.
 * Any potential violations are not flagged by the core and a transfer successful completion and must be caught in SW.
 * Scatter/Gather DMA mode: the core validates the transfer against its descriptor list and reports protocol errors
 * via channel interrupts and qTD status, so nothing is verified there.
 *
 * IN data overrun: The programmed IN transfer size is rounded up to a multiple of the endpoint's MPS
 * (databook §5.4.41 HCTSIZi.XferSize), so a device that returns more data than requested fills that
 * rounding headroom instead of overrunning the programmed buffer, and the core completes the transfer
 * without raising BblErr. USB 2.0 §5.8.3 only allows a transfer to end on the requested length, a
 * short packet or a zero length packet, so the surplus data is a data overrun and must not be reported
 * as a success.
 *
 * This should only be called on a slot that _slot_check_done() has reported as complete, while the channel
 * still holds the result of the transfer's last activation (i.e. before _slot_done()).
 *
 * @note This function is used only in Buffer DMA
 * @param pipe Pipe object
 * @return HCD_PIPE_EVENT_NONE if the transfer result is correct (always in Scatter/Gather DMA mode)
           otherwise the error event
 */
static inline hcd_pipe_event_t _slot_verify_result(pipe_t *pipe);

/**
 * @brief Continue execution of an in-flight slot
 *
 * This should only be called after checking if a slot has completed execution using _slot_check_done()
 *
 * @note Only some transfers are executed as multiple separate channel activations per URB:
 *       - CTRL transfers (both DMA modes): setup, data and status stages.
 *       - BULK transfers (buffer DMA mode only): main data stage followed by a zero length packet.
 *       - All other transfer types run to completion in a single channel activation.
 * @param pipe Pipe object
 */
static void _slot_exec_cont(pipe_t *pipe);

#if DWC_DMA_MODE_DESC
/**
 * @brief Capture DMA-mode specific state of a completed URB slot in descriptor DMA mode
 *
 * @param pipe Pipe object
 * @param urb_slot Slot that has completed
 * @param chan_obj HAL channel object, or NULL if no channel context is available
 */
static inline void _slot_capture_chan_state(pipe_t *pipe, urb_slot_t *urb_slot, usb_dwc_hal_chan_t *chan_obj)
{
    // Get descriptor index when the slot stopped execution, only for Descriptor DMA
    // If no channel object available, stop index is 0
    urb_slot->status_flags.stop_idx = (chan_obj != NULL) ? usb_dwc_hal_chan_get_qtd_idx(chan_obj) : 0;
}
#else // DWC_DMA_MODE_DESC

/**
 * @brief Account for a buffer DMA pipe gaining or losing an in-flight transfer
 *
 * Buffer DMA periodic channels have no hardware frame-list scheduler, so the HCD arms each (micro)frame's transaction
 * itself, driven by the SOF interrupt: _sw_frame_list_scheduler(). Split transactions also use this scheduler.
 * The SOF interrupt is kept enabled while at least one such pipe has an in-flight transfer. Otherwise not needed
 *
 * @param port Port object
 * @param acquire true: the pipe just gained an in-flight transfer, false: it just lost one
 */
static inline void _port_intr_pipe_record(port_t *port, bool acquire)
{
    if (acquire) {
        if (port->num_pipes_intr_active++ == 0) {
            port->last_sof_frame = usb_dwc_hal_port_get_cur_frame_num(port->hal);
            usb_dwc_hal_port_sof_intr_enable(port->hal);
        }
    } else {
        assert(port->num_pipes_intr_active > 0);
        if (--port->num_pipes_intr_active == 0) {
            usb_dwc_hal_port_sof_intr_disable(port->hal);
        }
    }
}
/**
 * @brief Capture DMA-mode specific state of a completed URB slot in buffer DMA mode
 *
 * @param pipe Pipe object
 * @param urb_slot Slot that has completed
 * @param chan_obj HAL channel object, or NULL if no channel context is available
 */
static inline void _slot_capture_chan_state(pipe_t *pipe, urb_slot_t *urb_slot, usb_dwc_hal_chan_t *chan_obj)
{
    const bool canceled = urb_slot->status_flags.was_canceled;
    const hcd_pipe_event_t pipe_event = urb_slot->status_flags.pipe_event;

    if (urb_slot->status_flags.executing && pipe_is_split(pipe) && pipe->ep_char.type != USB_DWC_XFER_TYPE_INTR) {
        _port_intr_pipe_record(pipe->port, false);
    }
    pipe->split_pending = SPLIT_PENDING_NONE;

    switch (pipe->ep_char.type) {
    case USB_DWC_XFER_TYPE_CTRL:
        // Channel state for CTRL transfers was already captured during _slot_exec_cont() step, because of its multi-stage flow
        // Nothing to do here
        break;
    case USB_DWC_XFER_TYPE_BULK:
        // Get channel state for BULK transfers. BULK OUT with ZLP has already been captured by _slot_exec_cont() step, because its multi-stage flow

        // Only a successfully completed transfer has a meaningful result to capture
        if (pipe_event == HCD_PIPE_EVENT_URB_DONE && !canceled && chan_obj != NULL) {
            const bool is_in = pipe->ep_char.bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
            if (is_in) {
                int actual;
                // Saves the actual bytes for successful BULK completions before the channel can be re-activated
                // (re-activation overwrites HCTSIZ, making it unreadable in _buffer_parse_bulk()).
                usb_dwc_hal_chan_get_buffer_result(chan_obj, &actual);
                urb_slot->flags.bulk.actual_bytes = actual;
            } else {
                // OUT: all programmed bytes were sent on XferCompl; actual_bytes may be set already by exec_cont (ZLP path)
                urb_slot->flags.bulk.actual_bytes = urb_slot->urb->transfer.num_bytes;
            }
        }
        break;
    case USB_DWC_XFER_TYPE_INTR:
        if (urb_slot->status_flags.executing) {
            // Only decrement if this slot was the one that actually incremented the count (see _slot_exec_intr())
            _port_intr_pipe_record(pipe->port, false);
        }
        break;
    case USB_DWC_XFER_TYPE_ISOCHRONOUS:
    default:
        break;
    }
}
#endif // DWC_DMA_MODE_DESC

/**
 * @brief Marks the last executed slot as complete
 *
 * This should be called on a pipe that has confirmed that a slot is completed via _slot_check_done()
 *
 * @param pipe Pipe object
 * @param chan_obj HAL channel object, or NULL if no channel context is available
 * @param pipe_event Pipe event that caused the slot to be complete. Use HCD_PIPE_EVENT_NONE for halt request of disconnections
 * @param canceled Whether the slot was done due to a canceled (i.e., halt request). Must set pipe_event to HCD_PIPE_EVENT_NONE
 */
static inline void USB_HOST_ISR_ATTR _slot_done(pipe_t *pipe, usb_dwc_hal_chan_t *chan_obj, hcd_pipe_event_t pipe_event, bool canceled)
{
    // Store the stop_idx and pipe_event for later parsing
    urb_slot_t *urb_slot_done = pipe->urb_slots[pipe->urb_slot_ring.rd_idx];
    urb_slot_done->status_flags.was_canceled = canceled;
    urb_slot_done->status_flags.pipe_event = pipe_event;
    // Capture any DMA-mode specific state before the channel can be re-activated
    _slot_capture_chan_state(pipe, urb_slot_done, chan_obj);
    // Mark as not executing after slot finalize
    urb_slot_done->status_flags.executing = 0;

    pipe->urb_slot_ring.rd_idx++;
    pipe->urb_slot_ring.num_to_exec--;
    pipe->urb_slot_ring.num_to_parse++;
    pipe->urb_slot_ring.is_executing = 0;
}

/**
 * @brief Checks if a pipe has one or more completed slots to parse
 *
 * @param pipe Pipe object
 * @return true There are one or more slots to parse
 * @return false There are no more slots to parse
 */
static inline bool _slot_can_parse(pipe_t *pipe)
{
    if (pipe->urb_slot_ring.num_to_parse > 0) {
        return true;
    } else {
        return false;
    }
}

/**
 * @brief Parse a completed slot
 *
 * This function will:
 * - Parse the results of an URB from a completed slot
 * - Put the URB into the done tailq
 *
 * @note This function should only be called on the completion of a slot
 *
 * @param pipe Pipe object
 */
static void _slot_parse(pipe_t *pipe);

/**
 * @brief Marks all slots pending execution as completed, then parses those slots
 *
 * @note This should only be called on pipes do not have any currently executing slots.
 *
 * @param pipe Pipe object
 * @param canceled Whether this flush is due to cancellation
 * @return true One or more slots were flushed
 * @return false There were no slots that needed to be flushed
 */
static bool _slot_flush_all(pipe_t *pipe, bool canceled);

// ------------------------ Pipe ---------------------------

/**
 * @brief Decode a HAL channel error to the corresponding pipe event
 *
 * @param chan_error The HAL channel error
 * @return hcd_pipe_event_t The corresponding pipe error event
 */
static inline hcd_pipe_event_t pipe_decode_error_event(usb_dwc_hal_chan_error_t chan_error);

/**
 * @brief Halt a pipe
 *
 * - Attempts to halt a pipe. Pipe must be active in order to be halted
 * - If the underlying channel has an ongoing transfer, a halt will be requested, then the function will block until the
 *   channel indicates it is halted
 * - If the channel is no on-going transfer, the pipe will simply be marked has halted (thus preventing any further URBs
 *   from being enqueued)
 *
 * @note This function can block
 * @param pipe Pipe object
 * @return
 *    - ESP_OK: Pipe halted (or was already halted)
 */
static esp_err_t _pipe_cmd_halt(pipe_t *pipe);

/**
 * @brief Flush a pipe
 *
 * - Flushing a pipe causes all of its pending URBs to be become done, thus allowing them to be dequeued
 * - The pipe must be halted in order to be flushed
 * - The pipe callback will be run if one or more URBs become done
 *
 * @param pipe Pipe object
 * @return
 *    - ESP_OK: Pipe flushed, pending URBs became done
 *    - ESP_ERR_INVALID_STATE: Pipe is not halted
 */
static esp_err_t _pipe_cmd_flush(pipe_t *pipe);

/**
 * @brief Clear a pipe from its halt
 *
 * - Pipe must be halted in order to be cleared
 * - Clearing a pipe makes it active again
 * - If there are any enqueued URBs, they will executed
 *
 * @param pipe Pipe object
 * @return
 *    - ESP_OK: Pipe cleared and active again
 *    - ESP_ERR_INVALID_STATE: Pipe is not halted, or no enabled device on its port
 */
static esp_err_t _pipe_cmd_clear(pipe_t *pipe);

/**
 * @brief Resync a pipe's data toggle to DATA0
 *
 * - Pipe must be halted, so the underlying channel is disabled and HCTSIZ.Pid can be reprogrammed
 * - Only bulk and interrupt pipes rely on the core-maintained data toggle; control pipes set their
 *   stage PIDs explicitly and isochronous pipes have no data toggle, so both are unaffected
 * - Must only be used when the device endpoint's data toggle was reinitialized to DATA0, i.e. as part
 *   of endpoint halt recovery via CLEAR_FEATURE(ENDPOINT_HALT) (USB 2.0 section 9.4.5)
 *
 * @param pipe Pipe object
 * @return
 *    - ESP_OK: Pipe's data toggle resynced to DATA0
 *    - ESP_ERR_INVALID_STATE: Pipe is not halted
 */
static esp_err_t _pipe_cmd_reset_data_toggle(pipe_t *pipe);

// ------------------------ Port ---------------------------

/**
 * @brief Checks if all pipes are in the halted state
 *
 * @param port Port object
 * @return true All pipes are halted
 * @return false Not all pipes are halted
 */
static bool _port_check_all_pipes_halted(port_t *port);

/**
 * @brief Debounce port after a connection or disconnection event
 *
 * This function should be called after a port connection or disconnect event. This function will execute a debounce
 * delay then check the actual connection/disconnections state.
 *
 * @note This function can block
 * @param port Port object
 * @return true A device is connected
 * @return false No device connected
 */
static bool _port_debounce(port_t *port);

/**
 * @brief Reset all idle pipes
 *
 * This function reapplying initial endpoint characteristics for the underlying HAL channels and synchronizes the cache
 * for the frame list when available.
 *
 * @param port Port object
 */
static void _port_reset_all_pipes(port_t *port);

/**
 * @brief Convert user-provided FIFO configuration to HAL format
 *
 * This function validates and converts a user-defined FIFO configuration into the format expected by the HAL.
 * It ensures that both RX FIFO and Non-Periodic TX FIFO sizes are non-zero.
 *
 * @param[in]  src Pointer to user-defined FIFO settings (HCD format)
 * @param[out] dst Pointer to HAL-compatible FIFO configuration structure
 *
 * @return
 *      - ESP_OK: Conversion successful and values copied
 *      - ESP_ERR_INVALID_SIZE: Either RX FIFO or Non-Periodic TX FIFO is zero
 */
static esp_err_t convert_fifo_config_to_hal_config(const hcd_fifo_settings_t *src, usb_dwc_hal_fifo_config_t *dst);

/**
 * @brief Power ON the port
 *
 * @param[in] port Pointer to the port object
 * @return
 *    - ESP_ERR_INVALID_STATE: Root port is not in a correct state to be powered on
 *    - ESP_OK: Root port powered on
 */
static esp_err_t _port_cmd_power_on(port_t *port);

/**
 * @brief Power OFF the port
 *
 * - If a device is currently connected, this function will cause a disconnect event
 *
 * @param[in] port Pointer to the port object
 * @return
 *    - ESP_ERR_INVALID_STATE: Root port is not in a correct state to be powered off
 *    - ESP_ERR_NOT_ALLOWED: HCLK could not be un-gated
 *    - ESP_OK: Root port powered off
 */
static esp_err_t _port_cmd_power_off(port_t *port);

/**
 * @brief Reset the port
 *
 * - This function issues a reset signal using the timings specified by the USB2.0 spec
 *
 * @note This function can block
 * @param[in] port Pointer to the port object
 * @return
 *    - ESP_ERR_INVALID_STATE: Root port is not in a correct state to be reset
 *    - ESP_ERR_NOT_ALLOWED: HCLK could not be un-gated
 *    - ESP_ERR_INVALID_RESPONSE: Root port state unexpectedly changed during the reset sequence
 *    - ESP_ERR_INVALID_SIZE: Invalid FIFO config
 *    - ESP_OK: Root port reset successful
 */
static esp_err_t _port_cmd_reset(port_t *port);

/**
 * @brief Suspend the port
 *
 * - Port must be enabled in order to to be suspended
 * - All pipes must be halted for the port to be suspended
 * - Suspending the port would effectively:
 *   - perform a suspend sequence: Driving a J-state
 *   - stop Keep Alive/SOF from being sent to the USB Bus and the connected devices
 *   - gate the peripheral's internal clock
 *
 * - This sequence equals to a sequence from the DesignWare Cores USB 2.0 Programming Guide version 4.00a
 *   14.2.2 Clock Gating
 *
 * @note This function can block
 * @param[in] port Pointer to the port object
 * @return
 *    - ESP_ERR_INVALID_STATE: Port is not in a correct state to be suspended, or pipe(s) routed through this port is not halted
 *    - ESP_ERR_INVALID_RESPONSE: Port state unexpectedly changed (for example: device was disconnected)
 *    - ESP_ERR_NOT_FINISHED: Port did not finish the suspending sequence and is not in the suspended state
 *    - ESP_ERR_NOT_ALLOWED: HCLK could not be gated
 *    - ESP_OK: Root port suspended
 */
static esp_err_t _port_cmd_bus_suspend(port_t *port);

#ifdef AUTO_PM_LIGHT_SLEEP
/**
 * @brief Suspend the port from the enter light sleep callback
 *
 * This suspend function is faster, but less safe than the original suspend function
 * It only check the port state and sets the suspend bit on the DWC and assumes the bus has suspended safely
 * Otherwise the port would enter a recovery state upon resuming from the light sleep
 * The peripheral's clock will be gated externally in a light sleep
 *
 * - Port must be enabled in order to to be suspended
 * - All pipes must be halted for the port to be suspended
 * - Suspending the port from enter light sleep callback would effectively:
 *   - perform a suspend sequence: Driving a J-state
 *   - stop Keep Alive/SOF from being sent to the USB Bus and the connected devices
 *
 * @note This function in non-blocking
 * @param[in] port Pointer to the port object
 * @return
 *    - ESP_ERR_INVALID_STATE: Port is not in a correct state to be suspended, or pipe(s) routed through this port is not halted
 *    - ESP_OK: Root port suspended
 */
static esp_err_t _port_cmd_bus_suspend_light_sleep(port_t *port);
#endif // AUTO_PM_LIGHT_SLEEP

/**
 * @brief Resume the port
 *
 * - Port must be suspended in order to be resumed
 * - Resuming the root port would effectively:
 *   - un-gate the peripheral's internal clock
 *   - perform a resume sequence: Toggling K-state for around 20ms
 *   - start sending Keep Alive/SOF to the connected device
 *
 * - This sequence equals to a sequence from the DesignWare Cores USB 2.0 Programming Guide version 4.00a
 *   14.2.2 Clock Gating
 *   Sequence Exiting Suspend State Through Host Initiated Resume
 *            Exiting Suspend State Through Device Initiated Remote Wakeup
 *
 * @note This function can block
 * @note this sequence is used for both resume scenarios: the host initiated and the device initiated (remote wakeup) resume
 * @param[in] port Pointer to the port object
 * @return
 *    - ESP_ERR_INVALID_STATE: Port is not in a correct state to be resumed
 *    - ESP_ERR_NOT_ALLOWED: HCLK could not be un-gated
 *    - ESP_ERR_INVALID_RESPONSE: Port state unexpectedly changed (for example: device was disconnected)
 *    - ESP_OK: Root port resumed
 */
static esp_err_t _port_cmd_bus_resume(port_t *port);

/**
 * @brief Disable the port
 *
 * - All pipes must be halted for the port to be disabled
 * - The port must be enabled or suspended in order to be disabled
 *
 * @note This function can block
 * @param[in] port Pointer to the port object
 * @return
 *    - ESP_ERR_INVALID_STATE: Port is not in a correct state to be disabled, or pipe(s) routed through this port is not halted
 *    - ESP_ERR_NOT_ALLOWED: HCLK could not be un-gated
 *    - ESP_ERR_INVALID_RESPONSE: Port state unexpectedly changed (for example: device was disconnected)
 *    - ESP_OK: Root port disabled
 */
static esp_err_t _port_cmd_disable(port_t *port);

// ----------------------- Events --------------------------

/**
 * @brief Wait for an internal event from a port
 *
 * @note For each port, there can only be one thread/task waiting for an internal port event
 * @note This function is blocking (will exit and re-enter the critical section to do so)
 *
 * @param port Port object
 */
static void _internal_port_event_wait(port_t *port);

/**
 * @brief Notify (from an ISR context) the thread/task waiting for the internal port event
 *
 * @param port Port object
 * @return true A yield is required
 * @return false Whether a yield is required or not
 */
static bool _internal_port_event_notify_from_isr(port_t *port);

/**
 * @brief Wait for an internal event from a particular pipe
 *
 * @note For each pipe, there can only be one thread/task waiting for an internal port event
 * @note This function is blocking (will exit and re-enter the critical section to do so)
 *
 * @param pipe Pipe object
 */
static void _internal_pipe_event_wait(pipe_t *pipe);

/**
 * @brief Notify (from an ISR context) the thread/task waiting for an internal pipe event
 *
 * @param pipe Pipe object
 * @param from_isr Whether this is called from an ISR or not
 * @return true A yield is required
 * @return false Whether a yield is required or not. Always false when from_isr is also false
 */
static bool _internal_pipe_event_notify(pipe_t *pipe, bool from_isr);

// ----------------------------------------------- Interrupt Handling --------------------------------------------------

// ------------------- Internal Event ----------------------

static void _internal_port_event_wait(port_t *port)
{
    // There must NOT be another thread/task already waiting for an internal event
    assert(port->task_waiting_port_notif == NULL);
    port->task_waiting_port_notif = xTaskGetCurrentTaskHandle();
    /* We need to loop as task notifications can come from anywhere. If we this
    was a port event notification, task_waiting_port_notif will have been cleared
    by the notifier. */
    while (port->task_waiting_port_notif != NULL) {
        HCD_EXIT_CRITICAL();
        // Wait to be notified from ISR
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        HCD_ENTER_CRITICAL();
    }
}

static bool USB_HOST_ISR_ATTR _internal_port_event_notify_from_isr(port_t *port)
{
    // There must be a thread/task waiting for an internal event
    assert(port->task_waiting_port_notif != NULL);
    TaskHandle_t task_to_unblock = port->task_waiting_port_notif;
    // Clear task_waiting_port_notif to indicate to the waiter that the unblock was indeed an port event notification
    port->task_waiting_port_notif = NULL;
    // Unblock the thread/task waiting for the notification
    BaseType_t xTaskWoken = pdFALSE;
    // Note: We don't exit the critical section to be atomic. vTaskNotifyGiveFromISR() doesn't block anyways
    vTaskNotifyGiveFromISR(task_to_unblock, &xTaskWoken);
    return (xTaskWoken == pdTRUE);
}

static void _internal_pipe_event_wait(pipe_t *pipe)
{
    // There must NOT be another thread/task already waiting for an internal event
    assert(pipe->task_waiting_pipe_notif == NULL);
    pipe->task_waiting_pipe_notif = xTaskGetCurrentTaskHandle();
    /* We need to loop as task notifications can come from anywhere. If we this
    was a pipe event notification, task_waiting_pipe_notif will have been cleared
    by the notifier. */
    while (pipe->task_waiting_pipe_notif != NULL) {
        // Wait to be unblocked by notified
        HCD_EXIT_CRITICAL();
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        HCD_ENTER_CRITICAL();
    }
}

static bool USB_HOST_ISR_ATTR _internal_pipe_event_notify(pipe_t *pipe, bool from_isr)
{
    // There must be a thread/task waiting for an internal event
    assert(pipe->task_waiting_pipe_notif != NULL);
    TaskHandle_t task_to_unblock = pipe->task_waiting_pipe_notif;
    // Clear task_waiting_pipe_notif to indicate to the waiter that the unblock was indeed an pipe event notification
    pipe->task_waiting_pipe_notif = NULL;
    bool ret;
    if (from_isr) {
        BaseType_t xTaskWoken = pdFALSE;
        // Note: We don't exit the critical section to be atomic. vTaskNotifyGiveFromISR() doesn't block anyways
        // Unblock the thread/task waiting for the pipe notification
        vTaskNotifyGiveFromISR(task_to_unblock, &xTaskWoken);
        ret = (xTaskWoken == pdTRUE);
    } else {
        HCD_EXIT_CRITICAL();
        xTaskNotifyGive(task_to_unblock);
        HCD_ENTER_CRITICAL();
        ret = false;
    }
    return ret;
}

// ----------------- HAL <-> USB helpers --------------------

static usb_speed_t USB_HOST_ISR_ATTR get_usb_port_speed(usb_dwc_speed_t priv)
{
    switch (priv) {
    case USB_DWC_SPEED_LOW: return USB_SPEED_LOW;
    case USB_DWC_SPEED_FULL: return USB_SPEED_FULL;
    case USB_DWC_SPEED_HIGH: return USB_SPEED_HIGH;
    default: abort();
    }
}

// ------------------------------------------- Buffer DMA SW Scheduler -------------------------------------------

#if DWC_DMA_MODE_BUFFER
/**
 * @brief Arm a periodic (INTR) pipe's channel for its next (micro)frame transaction, in buffer DMA mode
 *
 * The transaction is always armed for the following (micro)frame. This avoids relying on a controller-specific estimates
 * to decide whether the current frame can still be used.
 *
 * Linux DWC2 instead calculates the remaining bus budget and selects the current frame only when that calculation says
 * it is feasible. This Buffer DMA path structurally selects the next frame. The selected service tick is saved so
 * subsequent packets remain spaced by bInterval.
 *
 * @param pipe Pipe object (must be an INTR pipe, Buffer DMA mode, with an in-flight, not-yet-done slot)
 * @param urb_slot The in-flight slot
 */
static inline void _slot_arm_intr(pipe_t *pipe, urb_slot_t *urb_slot)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    const int mps = pipe->ep_char.mps;
    // remaining is never negative: flags.intr.actual_bytes only advances on completed packets, never past num_bytes.
    // remaining == 0 only happens when a trailing OUT ZLP is still due: _slot_check_done_intr()
    const int remaining = transfer->num_bytes - (int)urb_slot->flags.intr.actual_bytes;
    const int pkt_len = (remaining < mps) ? remaining : mps;    // Short packet, ZLP, or full MPS packet
    urb_slot->flags.intr.cur_pkt_len = pkt_len;

    /*
     * Buffer DMA HCDMA address must be DWORD aligned (HAL-asserted), so the re-arm address: data_buffer + actual_bytes
     * below stays aligned. That is guaranteed by the completion path: a transfer whose next re-arm would be misaligned
     * (a non-DWORD-aligned MPS EP that did not short-packet-terminate) is failed when its last packet completes,
     * before it can reach this point: _slot_can_cont().
     * HID and CDC-ACM drivers submit one-MPS interrupt URBs, so they never reach a re-arm here.
     */
    const usb_dwc_hal_buffer_xfer_t xfer = {
        .buf = transfer->data_buffer + urb_slot->flags.intr.actual_bytes,
        .len = pkt_len,
    };

    // Select the following (micro)frame, save it as the actual service tick, then arm the channel for that parity.
    const uint32_t current_frame = usb_dwc_hal_port_get_cur_frame_num(pipe->port->hal);
    const bool is_odd_frame = (current_frame + 1) & 1;
    pipe->last_service_tick = pipe->port->sof_tick + 1;
    usb_dwc_hal_chan_set_odd_frame(pipe->chan_obj, is_odd_frame);
    usb_dwc_hal_chan_activate_buffer(pipe->port->hal, pipe->chan_obj, &xfer);
}

/**
 * @brief Service the periodic Buffer DMA schedule on a Start Of Frame (SOF) interrupt
 * @note This is the software equivalent of the hardware frame-list scheduler used in Scatter/Gather DMA mode,
 * which Buffer DMA does not have (DWC_otg programming guide §5.2 vs §6.5).
 *
 * Scans the port's active pipes for INTR pipes that have an in-flight transfer waiting for its next scheduled
 * (micro)frame, and arms those that are now due, including split phases for the transaction translator.
 *
 * @param port Port object
 */
static void _sw_frame_list_scheduler(port_t *port)
{
    if (port->num_pipes_intr_active == 0) {
        return;  // No pipe needs servicing; SOF should already be disabled in this case
    }
    pipe_t *pipe;
    TAILQ_FOREACH(pipe, &port->pipes_active_tailq, tailq_entry) {
        if (pipe->state != HCD_PIPE_STATE_ACTIVE
                || !pipe->urb_slot_ring.is_executing
                || usb_dwc_hal_chan_is_active(pipe->chan_obj)) {
            continue;  // Not halted/suspended/deferred, nothing in-flight, or already armed
        }
        const uint32_t next_service_tick = port->sof_tick + 1;
        if (pipe_is_split(pipe)) {
            // Split pipes are not armed on a periodic schedule: each halted split phase leaves a pending
            // start-/complete-split behind (set by the split event handlers), re-armed once its due microframe arrives.
            if ((int32_t)(next_service_tick - pipe->split_due_tick) >= 0 && (pipe->split_pending != SPLIT_PENDING_NONE)) {
                // Consume the pending phase before re-enabling the channel; the next phase's event sets a new one
                const bool complete = pipe->split_pending == SPLIT_PENDING_COMPLETE;
                pipe->split_pending = SPLIT_PENDING_NONE;
                usb_dwc_hal_chan_continue_split(port->hal, pipe->chan_obj, complete);
            }
            continue;
        }
        // The largest deadline distance is the 32768-microframe HS bInterval, well within the signed-delta range.
        if ((int32_t)(next_service_tick - pipe->next_due_tick) >= 0 && (pipe->ep_char.type == USB_DWC_XFER_TYPE_INTR)) {
            // The next service frame for interrupt transfer is due
            _slot_arm_intr(pipe, pipe->urb_slots[pipe->urb_slot_ring.rd_idx]);
        }
    }
}

#endif // DWC_DMA_MODE_BUFFER

// ----------------- Interrupt Handlers --------------------

/**
 * @brief Handle a HAL port interrupt and obtain the corresponding port event
 *
 * @param[in] port Port object
 * @param[in] hal_port_event The HAL port event
 * @param[out] yield Set to true if a yield is required as a result of handling the interrupt
 * @return hcd_port_event_t  Returns a port event, or HCD_PORT_EVENT_NONE if no port event occurred
 */
static hcd_port_event_t USB_HOST_ISR_ATTR _intr_hdlr_hprt(port_t *port, usb_dwc_hal_port_event_t hal_port_event, bool *yield)
{
    hcd_port_event_t port_event = HCD_PORT_EVENT_NONE;
    switch (hal_port_event) {
    case USB_DWC_HAL_PORT_EVENT_CONN: {
        // Don't update state immediately, we still need to debounce.
        port_event = HCD_PORT_EVENT_CONNECTION;
        break;
    }
    case USB_DWC_HAL_PORT_EVENT_DISCONN: {
        port->state = HCD_PORT_STATE_RECOVERY;
        port_event = HCD_PORT_EVENT_DISCONNECTION;
        port->flags.conn_dev_ena = 0;
        break;
    }
    case USB_DWC_HAL_PORT_EVENT_ENABLED: {
        usb_dwc_hal_port_enable(port->hal);  // Initialize remaining host port registers
        port->speed = get_usb_port_speed(usb_dwc_hal_port_get_conn_speed(port->hal));
        port->state = HCD_PORT_STATE_ENABLED;
        port->flags.conn_dev_ena = 1;
        // This was triggered by a command, so no event needs to be propagated.
        break;
    }
    case USB_DWC_HAL_PORT_EVENT_DISABLED: {
        port->flags.conn_dev_ena = 0;
        // Disabled could be due to a disable request or reset request, or due to a port error
        if (port->state != HCD_PORT_STATE_RESETTING) {  // Ignore the disable event if it's due to a reset request
            if (port->flags.disable_requested) {
                // Disabled by request (i.e. by port command). Generate an internal event
                port->state = HCD_PORT_STATE_DISABLED;
                port->flags.disable_requested = 0;
                *yield |= _internal_port_event_notify_from_isr(port);
            } else {
                // Disabled due to a port error
                port->state = HCD_PORT_STATE_RECOVERY;
                port_event = HCD_PORT_EVENT_ERROR;
            }
        }
        break;
    }
    case USB_DWC_HAL_PORT_EVENT_OVRCUR:
    case USB_DWC_HAL_PORT_EVENT_OVRCUR_CLR: {  // Could occur if a quick overcurrent then clear happens
        if (port->state != HCD_PORT_STATE_NOT_POWERED) {
            // We need to power OFF the port to protect it
            usb_dwc_hal_port_toggle_power(port->hal, false);
            port->state = HCD_PORT_STATE_RECOVERY;
            port_event = HCD_PORT_EVENT_OVERCURRENT;
        }
        port->flags.conn_dev_ena = 0;
        break;
    }
    case USB_DWC_HAL_PORT_EVENT_REMOTE_WAKEUP: {
        ESP_EARLY_LOGD(HCD_DWC_TAG, "Remote wakeup generated from device");
        // Port must have been previously suspended to start processing remote wakeup signaling
        if (port->state == HCD_PORT_STATE_SUSPENDED) {
            port_event = HCD_PORT_EVENT_REMOTE_WAKEUP;
        }
        break;
    }
    default: {
        abort();
        break;
    }
    }
    if (!port->flags.conn_dev_ena &&
            (hal_port_event == USB_DWC_HAL_PORT_EVENT_DISCONN ||
             hal_port_event == USB_DWC_HAL_PORT_EVENT_DISABLED ||
             hal_port_event == USB_DWC_HAL_PORT_EVENT_OVRCUR ||
             hal_port_event == USB_DWC_HAL_PORT_EVENT_OVRCUR_CLR)) {
        pipe_t *pipe;
        TAILQ_FOREACH(pipe, &port->pipes_active_tailq, tailq_entry) {
            if (pipe_is_split(pipe) && pipe->cs_flags.waiting_halt &&
                    pipe->task_waiting_pipe_notif != NULL) {
                usb_dwc_hal_chan_mark_halted(pipe->chan_obj);
                pipe->state = HCD_PIPE_STATE_HALTED;
                *yield |= _internal_pipe_event_notify(pipe, true);
            }
        }
    }
    return port_event;
}

/**
 * @brief Resolve a HW channel error event (USB_DWC_HAL_CHAN_EVENT_ERROR) from the DWC core
 *
 * Some errors are recoverable in Buffer DMA mode and are retried by re-initializing the channel (the core
 * does not retry transactions by itself). Unrecoverable errors, or retries that have been exhausted, fail
 * the transfer and halt the pipe.
 *
 * @param pipe Pipe object
 * @param chan_obj HAL channel object that reported the error
 * @return hcd_pipe_event_t The resulting pipe event (HCD_PIPE_EVENT_NONE if the transfer was retried)
 */
static inline hcd_pipe_event_t _channel_hw_error(pipe_t *pipe, usb_dwc_hal_chan_t *chan_obj)
{
    if (!pipe->urb_slot_ring.is_executing) {
        // The channel reported an error with no buffer executing on it. Seen on an ESP32-P4 when a
        // device is unplugged while its pipes are being halted and flushed: the flush has already
        // retired every buffer, so there is no transfer to fail. Marking a buffer done here would
        // underflow buffer_num_to_exec and parse an empty slot (the urb != NULL assertion in
        // _buffer_parse()), so drop the event instead.
        ESP_DRAM_LOGD(HCD_DWC_TAG, "Channel error with no buffer executing, ignored");
        return HCD_PIPE_EVENT_NONE;
    }
    const usb_dwc_hal_chan_error_t chan_error = usb_dwc_hal_chan_get_error(chan_obj);

#if DWC_DMA_MODE_BUFFER
    // Periodic split is rejected at pipe allocation, so a split pipe is always CTRL/BULK here
    if (pipe_is_split(pipe)) {
        if (chan_error == USB_DWC_HAL_CHAN_ERROR_NAK) {
            // NAK (TT busy, or the device NAKed) is not a failure: retry the transaction from the start-split
            pipe->xact_err_cnt = 0;
            pipe->split_pending = SPLIT_PENDING_START;
            pipe->split_due_tick = pipe->port->sof_tick + 1;
            return HCD_PIPE_EVENT_NONE;
        }
        if (chan_error == USB_DWC_HAL_CHAN_ERROR_XACT_ERR && pipe->xact_err_cnt < XACT_ERR_RETRY_LIMIT) {
            pipe->xact_err_cnt++;
            if (chan_obj->flags.split_complete) {
                // A corrupted complete-split response must be retried before starting another transaction.
                usb_dwc_hal_chan_continue_split(pipe->port->hal, chan_obj, true);
                return HCD_PIPE_EVENT_NONE;
            }
            // The start-split itself failed: retry the whole transaction
            pipe->split_pending = SPLIT_PENDING_START;
            pipe->split_due_tick = pipe->port->sof_tick + 1;
            return HCD_PIPE_EVENT_NONE;
        }
        // STALL/BblErr or exhausted retries: fall through to the generic failure path below
    } else if (pipe->ep_char.type == USB_DWC_XFER_TYPE_INTR) {
        /*
         * Non-split periodic (interrupt) channels in Buffer DMA mode get one transaction attempt per (micro)frame. The core does
         * not retry within the (micro)frame, and self-halts regardless of the outcome (programming guide §5.2, §3.5).
         * Per the guide's ISR model (§5.2.1.2 for IN, §5.2.2.2 for OUT):
         * - NAK and DataTglErr are not failures (the endpoint simply had no data, or a benign toggle hiccup) and reset the XactErr streak.
         * - FrmOvrun is not a failure either (the host could not service the transaction in time), but does NOT reset the XactErr streak.
         * - XactErr uses the same bounded retry count as non-periodic transfers.
         * In all three cases, "retry" means re-arming the SAME packet (nothing was consumed on failure) at the
         * endpoint's next scheduled (micro)frame rather than immediately. The re-arm is performed by
         * _sw_frame_list_scheduler() once due, or pre-armed in the case that next (micro)frame is bInterval 1.
         */
        switch (chan_error) {
        case USB_DWC_HAL_CHAN_ERROR_NAK:
        case USB_DWC_HAL_CHAN_ERROR_DATA_TGL:
            pipe->xact_err_cnt = 0;
            pipe->next_due_tick = pipe->last_service_tick + pipe->ep_char.periodic.interval;    // NO data (yet, if NAK), deadline advances in binterval ahead
            // For bInterval 1 the next service is the following (micro)frame, pre-arm now to preserve the polling:
            // (same as the ACK path: _slot_exec_cont_intr()), the same packet is retried.
            // Waiting for the SOF scheduler would arm one (micro)frame too late, making the host poll every 2nd (micro)frame after a NAK.
            if ((int32_t)((pipe->port->sof_tick + 1) - pipe->next_due_tick) >= 0) {
                _slot_arm_intr(pipe, pipe->urb_slots[pipe->urb_slot_ring.rd_idx]);
            }
            return HCD_PIPE_EVENT_NONE;
        case USB_DWC_HAL_CHAN_ERROR_FRM_OVERRUN:
            pipe->next_due_tick = pipe->last_service_tick + pipe->ep_char.periodic.interval;
            return HCD_PIPE_EVENT_NONE;
        case USB_DWC_HAL_CHAN_ERROR_XACT_ERR:
            if (pipe->xact_err_cnt < XACT_ERR_RETRY_LIMIT) {
                pipe->xact_err_cnt++;
                pipe->next_due_tick = pipe->last_service_tick + pipe->ep_char.periodic.interval;
                return HCD_PIPE_EVENT_NONE;
            }
            break;  // Retry limit exceeded: fall through to the generic failure path below
        default:
            break;  // STALL / BblErr: always terminal, fall through to the generic failure path below
        }
    } else if (chan_error == USB_DWC_HAL_CHAN_ERROR_XACT_ERR && pipe->xact_err_cnt < XACT_ERR_RETRY_LIMIT) {
        /*
         * XactErr (transaction error) handling differs per DMA mode in the DWC_otg programming guide:
         * - Buffer DMA mode: the core does not retry failed transactions by itself. The guide's ISR model
         *   (bulk/control IN and OUT) requires the software to re-initialize the channel with a rewound
         *   buffer pointer, and to only fail the transfer after several consecutive errors.
         * - Scatter/Gather DMA mode: the core performs immediate transaction retries in hardware and only
         *   reports XactErr (qTD PKT_ERR) once they are exhausted ("excessive transaction errors"). Failing
         *   the transfer here is therefore correct; no software retry is needed.
         */
        if (chan_obj->flags.xact_err_rst_seen) {
            /*
             * A guide-defined "reset the streak" status bit was latched alongside this XactErr:
             * - Bulk/control OUT (§5.1.2.3): ACK/NAK/NYET
             * - Bulk/control IN  (§5.1.1.2): ACK/NAK/DataTglErr
             *
             * A successful intermediate handshake (or, for non-periodic IN, DataTglErr) broke the
             * consecutive-error streak. Reset the counter so the full 3-attempt window starts fresh
             * (equivalent to "Error_count = 1" in the guide's 1-based scheme).
             */
            pipe->xact_err_cnt = 0;
        } else {
            pipe->xact_err_cnt++;
        }
        usb_dwc_hal_chan_retry_buffer(pipe->port->hal, chan_obj);
        // The slot stays in the executing state; the retry's outcome is reported by the next channel interrupt
        return HCD_PIPE_EVENT_NONE;
    }
#endif // DWC_DMA_MODE_BUFFER

    // Unrecoverable error (or retries exhausted): fail the transfer and halt the pipe
    pipe->last_event = pipe_decode_error_event(chan_error);
    pipe->state = HCD_PIPE_STATE_HALTED;
    // Mark the slot as done with an error
    _slot_done(pipe, chan_obj, pipe->last_event, false);
    // Parse the slot
    _slot_parse(pipe);
    return pipe->last_event;
}

/**
 * @brief Resolve a SW channel error event validated in SW
 *
 * Fail a transfer that completed successfully in hardware but violated the USB protocol. Acts like _channel_hw_error(),
 * but for protocol errors the core does not flag (e.g. a data overrun). This is reported like a packet babble error:
 * the same condition results in Scatter/Gather DMA mode and when an IN packet exceeds the endpoint's MPS.
 *
 * @note this function is used only for Buffer DMA mode
 * @param pipe Pipe object
 * @param chan_obj HAL channel object of the completed transfer
 * @param error_event Pipe event to fail the transfer with
 * @return hcd_pipe_event_t The resulting pipe event
 */
static inline hcd_pipe_event_t _channel_sw_error(pipe_t *pipe, usb_dwc_hal_chan_t *chan_obj, hcd_pipe_event_t error_event)
{
    pipe->last_event = error_event;
    pipe->state = HCD_PIPE_STATE_HALTED;
    // Mark the slot as done with an error
    _slot_done(pipe, chan_obj, pipe->last_event, false);
    // Parse the slot
    _slot_parse(pipe);
    return pipe->last_event;
}

/**
 * @brief Handles a HAL channel interrupt
 *
 * This function should be called on a HAL channel when it has an interrupt. Most HAL channel events will correspond to
 * to a pipe event, but not always. This function will store the pipe event and return a pipe object pointer if a pipe
 * event occurred, or return NULL otherwise.
 *
 * @param[in] chan_obj Pointer to HAL channel object with interrupt
 * @param[out] yield Set to true if a yield is required as a result of handling the interrupt
 * @return hcd_pipe_event_t The pipe event
 */
static hcd_pipe_event_t USB_HOST_ISR_ATTR _intr_hdlr_chan(pipe_t *pipe, usb_dwc_hal_chan_t *chan_obj, bool *yield)
{
#if DWC_DMA_MODE_DESC
    usb_dwc_hal_chan_event_t chan_event = usb_dwc_hal_chan_decode_intr(chan_obj);
#else
    usb_dwc_hal_chan_event_t chan_event = usb_dwc_hal_chan_decode_intr_buffer_dma(chan_obj);
#endif // DWC_DMA_MODE_DESC
    hcd_pipe_event_t event = HCD_PIPE_EVENT_NONE;

    switch (chan_event) {
    case USB_DWC_HAL_CHAN_EVENT_CPLT: {
        if (!_slot_check_done(pipe)) {
            if (!_slot_can_cont(pipe)) {
                // The slot's next activation cannot be armed (see _slot_can_cont()): fail the transfer
                event = _channel_sw_error(pipe, chan_obj, HCD_PIPE_EVENT_ERROR_XFER);
                break;
            }
            _slot_exec_cont(pipe);
            break;
        }
        // The transfer's result is verified before the slot is marked done, while the channel still holds the transfer's result
        // Only Buffer DMA
        const hcd_pipe_event_t result_err = _slot_verify_result(pipe);
        if (result_err != HCD_PIPE_EVENT_NONE) {
            event = _channel_sw_error(pipe, chan_obj, result_err);
            break;
        }
        pipe->last_event = HCD_PIPE_EVENT_URB_DONE;
        event = pipe->last_event;
        // Mark the slot as done
        _slot_done(pipe, chan_obj, pipe->last_event, false);
        // First check if there is another slot we can execute. But we only want to execute if there's still a valid device
        if (_slot_can_exec(pipe) && pipe->port->flags.conn_dev_ena) {
            // If the next slot is filled and ready to execute, execute it
            _slot_exec(pipe);
        }
        // Handle the previously done slot
        _slot_parse(pipe);
        // Check to see if we can fill another slot. But we only want to fill if there is still a valid device
        if (_slot_can_fill(pipe) && pipe->port->flags.conn_dev_ena) {
            // Now that we've parsed a slot, see if another URB can be filled in its place
            _slot_fill(pipe);
        }
        break;
    }
    case USB_DWC_HAL_CHAN_EVENT_ERROR: {
        event = _channel_hw_error(pipe, chan_obj);
        break;
    }
    case USB_DWC_HAL_CHAN_EVENT_HALT_REQ: {
        assert(pipe->cs_flags.waiting_halt);
        // We've halted a transfer, so we need to trigger the pipe callback
        pipe->last_event = HCD_PIPE_EVENT_URB_DONE;
        event = pipe->last_event;
        // Halt request event is triggered when packet is successful completed. But just treat all halted transfers as errors
        pipe->state = HCD_PIPE_STATE_HALTED;
        // Mark the slot as done
        _slot_done(pipe, chan_obj, HCD_PIPE_EVENT_NONE, true);
        // Parse the slot
        _slot_parse(pipe);
        // Notify the task waiting for the pipe halt
        *yield |= _internal_pipe_event_notify(pipe, true);
        break;
    }
#if DWC_DMA_MODE_BUFFER
    case USB_DWC_HAL_CHAN_EVENT_SPLIT_ACK:
        // Start-split accepted by the TT: schedule the complete-split
        pipe->xact_err_cnt = 0;
        pipe->split_pending = SPLIT_PENDING_COMPLETE;
        pipe->split_due_tick = pipe->port->sof_tick + 1;
        break;
    case USB_DWC_HAL_CHAN_EVENT_SPLIT_NYET:
        // The full-/low-speed transaction is still in progress: poll the complete-split again
        pipe->split_pending = SPLIT_PENDING_COMPLETE;
        pipe->split_due_tick = pipe->port->sof_tick + 1;
        break;
    case USB_DWC_HAL_CHAN_EVENT_SPLIT_NEXT:
        // Packet completed, more remain: schedule the next start-split
        pipe->xact_err_cnt = 0;
        pipe->split_pending = SPLIT_PENDING_START;
        pipe->split_due_tick = pipe->port->sof_tick + 1;
        break;
#endif // DWC_DMA_MODE_BUFFER
    case USB_DWC_HAL_CHAN_EVENT_NONE: {
        break;  // Nothing to do
    }
    default:
        abort();
        break;
    }
    return event;
}

/**
 * @brief Main interrupt handler
 *
 * - Handle all HPRT (Host Port) related interrupts first as they may change the
 *   state of the driver (e.g., a disconnect event)
 * - If any channels (pipes) have pending interrupts, handle them one by one
 * - The HCD has not blocking functions, so the user's ISR callback is run to
 *   allow the users to send whatever OS primitives they need.
 *
 * @note When CONFIG_USB_HOST_ISR_HANDLER_IN_IRAM is enabled, this handler and every function
 *       that it calls, including HAL, are placed in IRAM (USB_HOST_ISR_ATTR). A periodic
 *       transfer completion has to re-enable the channel before the next (micro)frame. With that path in flash,
 *       a High-Speed bInterval 1 transfer can lose its first packet (USB_TRANSFER_STATUS_SKIPPED).
 *
 * @param arg Interrupt handler argument
 */
static void USB_HOST_ISR_ATTR intr_hdlr_main(void *arg)
{
    port_t *port = (port_t *) arg;
    bool yield = false;

    HCD_ENTER_CRITICAL_ISR();
#if DWC_DMA_MODE_BUFFER

    //Check and service the periodic (INTR) schedule first. usb_dwc_hal_decode_intr() reads-and-clears the GINTSTS
    //register, so SOF must be checked (and cleared) independently here. A SOF discarded by decode_intr() in this
    //window is still counted: last_sof_frame is unchanged, so the HFNUM delta at the next SOF includes it.
    if (usb_dwc_hal_port_check_sof(port->hal) && port->num_pipes_intr_active > 0) {
        const uint32_t frame = usb_dwc_hal_port_get_cur_frame_num(port->hal);
        port->sof_tick += (frame - port->last_sof_frame) & (USB_DWC_LL_HFNUM_FRAME_COUNT - 1);
        port->last_sof_frame = frame;
        _sw_frame_list_scheduler(port);
    }
#endif // DWC_DMA_MODE_BUFFER
    usb_dwc_hal_port_event_t hal_port_evt = usb_dwc_hal_decode_intr(port->hal);
    if (hal_port_evt == USB_DWC_HAL_PORT_EVENT_CHAN) {
        // Channel event. Cycle through each pending channel
        usb_dwc_hal_chan_t *chan_obj = usb_dwc_hal_get_chan_pending_intr(port->hal);
        while (chan_obj != NULL) {
            pipe_t *pipe = (pipe_t *)usb_dwc_hal_chan_get_context(chan_obj);
            hcd_pipe_event_t event = _intr_hdlr_chan(pipe, chan_obj, &yield);
            // Run callback if a pipe event has occurred and the pipe also has a callback
            if (event != HCD_PIPE_EVENT_NONE && pipe->callback != NULL) {
                HCD_EXIT_CRITICAL_ISR();
                yield |= pipe->callback((hcd_pipe_handle_t)pipe, event, pipe->callback_arg, true);
                HCD_ENTER_CRITICAL_ISR();
            }
            // Check for more channels with pending interrupts. Returns NULL if there are no more
            chan_obj = usb_dwc_hal_get_chan_pending_intr(port->hal);
        }
    } else if (hal_port_evt != USB_DWC_HAL_PORT_EVENT_NONE) {  // Port event
        hcd_port_event_t port_event = _intr_hdlr_hprt(port, hal_port_evt, &yield);
        if (port_event != HCD_PORT_EVENT_NONE) {
            port->last_event = port_event;
            port->flags.event_pending = 1;
            if (port->callback != NULL) {
                HCD_EXIT_CRITICAL_ISR();
                yield |= port->callback((hcd_port_handle_t)port, port_event, port->callback_arg, true);
                HCD_ENTER_CRITICAL_ISR();
            }
        }
    }
    HCD_EXIT_CRITICAL_ISR();

    if (yield) {
        portYIELD_FROM_ISR();
    }
}

// ----------------------- FIFO Config -------------------------

/**
 * @brief Calculate default FIFO configuration based on bias preference
 *
 * This function calculates the FIFO configuration (RX, non-periodic TX, and periodic TX)
 * according to the selected bias mode from Kconfig:
 *
 * - CONFIG_USB_HOST_HW_BUFFER_BIAS_IN: Prioritize RX FIFO space, useful for IN-heavy traffic.
 * - CONFIG_USB_HOST_HW_BUFFER_BIAS_PERIODIC_OUT: Prioritize periodic TX FIFO, suitable for periodic OUT transfers.
 * - USB_HOST_HW_BUFFER_BIAS_BALANCED: Balanced configuration between RX and both TX FIFOs.
 *
 * @param[inout] port Pointer to the port object whose fifo_config will be filled
 * @param[in] hal Pointer to an initialized HAL context providing hardware FIFO limits
 */
static void  _calculate_fifo_from_bias(port_t *port, const usb_dwc_hal_context_t *hal)
{
    const int otg_dfifo_depth = hal->constant_config.hsphy_type ? 1024 : 256;
    const uint16_t fifo_size_lines = hal->constant_config.fifo_size;

#if CONFIG_USB_HOST_HW_BUFFER_BIAS_IN
    // Prioritize RX FIFO (best for IN-heavy workloads)
    port->fifo_config.nptx_fifo_lines = otg_dfifo_depth / 16;
    port->fifo_config.ptx_fifo_lines = otg_dfifo_depth / 8;
    port->fifo_config.rx_fifo_lines = fifo_size_lines - port->fifo_config.ptx_fifo_lines - port->fifo_config.nptx_fifo_lines;

#elif CONFIG_USB_HOST_HW_BUFFER_BIAS_PERIODIC_OUT
    // Prioritize periodic TX FIFO (useful for high throughput periodic endpoints)

    // RX FIFO must fit (MPS/4) + 3 status quadlets (packet status + transfer complete + channel halted, GRXSTSP).
    // Even though the DWC2 Programming Guide ch. 2.1.2.1 specifies only +2, testing showed that 2 lines are not enough.
    // With D/8 + 2 (130 lines), a device with a 512-byte interrupt-IN EP was accepted but its IN transfers never completed.
    // No per-channel lines needed in Scatter-Gather DMA mode.
#ifndef USB_DWC_HAL_RX_FIFO_STATUS_LINES
    const int rx_fifo_status_lines = 3;
#else
    const int rx_fifo_status_lines = USB_DWC_HAL_RX_FIFO_STATUS_LINES;
#endif
    port->fifo_config.rx_fifo_lines = otg_dfifo_depth / 8 + rx_fifo_status_lines;
    port->fifo_config.nptx_fifo_lines = otg_dfifo_depth / 16;
    port->fifo_config.ptx_fifo_lines = fifo_size_lines - port->fifo_config.nptx_fifo_lines - port->fifo_config.rx_fifo_lines;

#else // USB_HOST_HW_BUFFER_BIAS_BALANCED
    // Balanced configuration (default)
    port->fifo_config.nptx_fifo_lines = otg_dfifo_depth / 4;
    port->fifo_config.ptx_fifo_lines = otg_dfifo_depth / 8;
    port->fifo_config.rx_fifo_lines = fifo_size_lines - port->fifo_config.ptx_fifo_lines - port->fifo_config.nptx_fifo_lines;
#endif
}

// --------------------------------------------- Host Controller Driver ------------------------------------------------

static port_t *port_obj_alloc(void)
{
    port_t *port = calloc(1, sizeof(port_t));
    usb_dwc_hal_context_t *hal = calloc(1, sizeof(*hal));
    void *frame_list = heap_caps_aligned_calloc(USB_DWC_FRAME_LIST_MEM_ALIGN, FRAME_LIST_LEN, sizeof(uint32_t), MALLOC_CAP_DMA | MALLOC_CAP_CACHE_ALIGNED | MALLOC_CAP_INTERNAL);
    SemaphoreHandle_t port_mux = xSemaphoreCreateMutex();
    if (port == NULL || hal == NULL || frame_list == NULL || port_mux == NULL) {
        free(port);
        free(hal);
        free(frame_list);
        if (port_mux != NULL) {
            vSemaphoreDelete(port_mux);
        }
        return NULL;
    }
    port->hal = hal;
    port->frame_list = frame_list;
    port->port_mux = port_mux;
    return port;
}

static void port_obj_free(port_t *port)
{
    if (port == NULL) {
        return;
    }
    vSemaphoreDelete(port->port_mux);
    free(port->frame_list);
    free(port->hal);
    free(port);
}

// ------------------------------------------------------ Port ---------------------------------------------------------

// ----------------------- Helpers -------------------------

static bool _port_check_all_pipes_halted(port_t *port)
{
    bool all_halted = true;
    pipe_t *pipe;
    TAILQ_FOREACH(pipe, &port->pipes_active_tailq, tailq_entry) {
        if (pipe->state != HCD_PIPE_STATE_HALTED) {
            all_halted = false;
            break;
        }
    }
    TAILQ_FOREACH(pipe, &port->pipes_idle_tailq, tailq_entry) {
        if (pipe->state != HCD_PIPE_STATE_HALTED) {
            all_halted = false;
            break;
        }
    }
    return all_halted;
}

static bool _port_debounce(port_t *port)
{
    if (port->state == HCD_PORT_STATE_NOT_POWERED) {
        // Disconnect event due to power off, no need to debounce or update port state.
        return false;
    }
    HCD_EXIT_CRITICAL();
    vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_DELAY_MS));
    HCD_ENTER_CRITICAL();
    // Check the post-debounce state of the bus (i.e., whether it's actually connected/disconnected)
    bool is_connected = usb_dwc_hal_port_check_if_connected(port->hal);
    if (is_connected) {
        port->state = HCD_PORT_STATE_DISABLED;
    } else {
        port->state = HCD_PORT_STATE_DISCONNECTED;
    }
    // Disable debounce lock
    usb_dwc_hal_disable_debounce_lock(port->hal);
    return is_connected;
}

static void _port_reset_all_pipes(port_t *port)
{
    pipe_t *pipe;
    TAILQ_FOREACH(pipe, &port->pipes_idle_tailq, tailq_entry) {
        usb_dwc_hal_chan_set_ep_char(port->hal, pipe->chan_obj, &pipe->ep_char);
    }
    CACHE_SYNC_FRAME_LIST(port->frame_list);
}

static esp_err_t convert_fifo_config_to_hal_config(const hcd_fifo_settings_t *src, usb_dwc_hal_fifo_config_t *dst)
{
    // Check at least RX and NPTX are non-zero
    if (src->rx_fifo_lines == 0 || src->nptx_fifo_lines == 0) {
        ESP_LOGE(HCD_DWC_TAG, "RX and Non-Periodic TX FIFO must be > 0");
        return ESP_ERR_INVALID_SIZE;
    }
    // Assign valid values
    dst->rx_fifo_lines   = src->rx_fifo_lines;
    dst->nptx_fifo_lines = src->nptx_fifo_lines;
    dst->ptx_fifo_lines  = src->ptx_fifo_lines; // OK even if zero

    return ESP_OK;
}

/**
 * @brief Check if the FIFO config is marked to use bias-based default values.
 *
 * If all FIFO line sizes are zero, the configuration is considered uninitialized,
 * and default values will be calculated based on bias settings.
 */
static inline bool _is_fifo_config_by_bias(const usb_dwc_hal_fifo_config_t *cfg)
{
    return (cfg->rx_fifo_lines == 0 &&
            cfg->nptx_fifo_lines == 0 &&
            cfg->ptx_fifo_lines == 0);
}

/**
 * @brief Gate internal clock
 *
 * @param[in] port Pointer to the port object
 * @param[in] enable enable/disable internal clock gating
 * @return True internal clk successfully gated/un-gated
 * @return False internal clk could not be gated/un-gated
 */
static inline bool _internal_clk_gate(port_t *port, bool enable)
{
    // Stop PHY Clock and gate HCLK
    usb_dwc_hal_pwr_clk_internal_clock_gate(port->hal, enable);

    // Wait 10 PHY clock cycles, PHY Clock is 30MHz when using 16bit interface, 60MHz when 8bit interface
    // which makes 33.3 nS. Busy wait for 1uS just to be sure
    esp_rom_delay_us(1);

    const bool phy_clk_stopped = usb_dwc_hal_pwr_clk_check_phy_clk_stopped(port->hal);
    const bool hclk_gated = usb_dwc_hal_pwr_clk_check_hclk_gated(port->hal);

    // enable == phy_clk_stopped == hclk_gated
    // When gating the clock, all 3 variables must be 1. When un-gating, all 3 must be 0.
    if ((enable == phy_clk_stopped) && (enable == hclk_gated)) {
        return true;
    }
    return false;
}

// ---------------------- Commands -------------------------

static esp_err_t _port_cmd_power_on(port_t *port)
{
    esp_err_t ret;
    // Port can only be powered on if it's currently unpowered
    if (port->state == HCD_PORT_STATE_NOT_POWERED) {
        port->state = HCD_PORT_STATE_DISCONNECTED;
        usb_dwc_hal_port_init(port->hal);
        usb_dwc_hal_port_toggle_power(port->hal, true);
        ret = ESP_OK;
    } else {
        ret = ESP_ERR_INVALID_STATE;
    }
    return ret;
}

static esp_err_t _port_cmd_power_off(port_t *port)
{
    esp_err_t ret;
    // Port can only be unpowered if already powered
    if (port->state == HCD_PORT_STATE_NOT_POWERED) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    // Powering-off from suspended state
    if (port->state == HCD_PORT_STATE_SUSPENDED) {
        // un-gate internal clock, to be able to toggle power on the port
        if (!_internal_clk_gate(port, false)) {
            ret = ESP_ERR_NOT_ALLOWED;
            goto exit;
        }
    }

    port->state = HCD_PORT_STATE_NOT_POWERED;
    usb_dwc_hal_port_deinit(port->hal);
    usb_dwc_hal_port_toggle_power(port->hal, false);
    // If a device is currently connected, this should trigger a disconnect event
    ret = ESP_OK;

exit:
    return ret;
}

static esp_err_t _port_cmd_reset(port_t *port)
{
    esp_err_t ret;

    // Port can only be reset when it is in the enabled or disabled (in the case of a new connection) states, or
    // in suspended state, to exit suspended state through host initiated reset
    if (port->state != HCD_PORT_STATE_ENABLED &&
            port->state != HCD_PORT_STATE_DISABLED &&
            port->state != HCD_PORT_STATE_SUSPENDED) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    // Port can only be reset if all pipes are idle
    if (port->num_pipes_queued > 0) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    // If resetting from suspended state, we must un-gate the internal clock
    if (port->state == HCD_PORT_STATE_SUSPENDED) {
        // un-gate internal clock, to be able to toggle reset the port
        if (!_internal_clk_gate(port, false)) {
            ret = ESP_ERR_NOT_ALLOWED;
            goto exit;
        }
    }
    /*
    Proceed to resetting the bus
    - Update the port's state variable
    - Hold the bus in the reset state for RESET_HOLD_MS.
    - Return the bus to the idle state for RESET_RECOVERY_MS
    */
    port->state = HCD_PORT_STATE_RESETTING;

    // Place the bus into the reset state. If the port was previously enabled, a disabled event will occur after this
    usb_dwc_hal_port_toggle_reset(port->hal, true);
    HCD_EXIT_CRITICAL();
    vTaskDelay(pdMS_TO_TICKS(RESET_HOLD_MS));
    HCD_ENTER_CRITICAL();
    if (port->state != HCD_PORT_STATE_RESETTING) {
        // The port state has unexpectedly changed
        ret = ESP_ERR_INVALID_RESPONSE;
        goto bailout;
    }

    // Return the bus to the idle state. Port enabled event should occur
    usb_dwc_hal_port_toggle_reset(port->hal, false);
    HCD_EXIT_CRITICAL();
    vTaskDelay(pdMS_TO_TICKS(RESET_RECOVERY_MS));
    HCD_ENTER_CRITICAL();
    if (port->state != HCD_PORT_STATE_ENABLED || !port->flags.conn_dev_ena) {
        // The port state has unexpectedly changed
        ret = ESP_ERR_INVALID_RESPONSE;
        goto bailout;
    }

    // Reinitialize port registers
    if (!usb_dwc_hal_fifo_config_is_valid(port->hal, &port->fifo_config)) {
        HCD_EXIT_CRITICAL();
        ret = ESP_ERR_INVALID_SIZE;
        ESP_LOGE(HCD_DWC_TAG, "Invalid FIFO config");
        HCD_ENTER_CRITICAL();
        goto bailout;
    }
    usb_dwc_hal_set_fifo_config(port->hal, &port->fifo_config);// Apply FIFO settings

    usb_dwc_hal_port_set_frame_list(port->hal, port->frame_list, FRAME_LIST_LEN);   // Set periodic frame list
#if DWC_DMA_MODE_DESC
    // Periodic scheduling exists only in Scatter/Gather DMA mode
    usb_dwc_hal_port_periodic_enable(port->hal);    // Enable periodic scheduling
#endif // DWC_DMA_MODE_DESC

    ret = ESP_OK;
bailout:
    _port_reset_all_pipes(port);
exit:
    return ret;
}

static esp_err_t _port_cmd_bus_suspend(port_t *port)
{
    esp_err_t ret;
    // Port must have been previously enabled, and all pipes must already be halted
    if (!(port->state == HCD_PORT_STATE_ENABLED && _port_check_all_pipes_halted(port))) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    usb_dwc_hal_port_suspend(port->hal);
    port->state = HCD_PORT_STATE_SUSPENDING;

    HCD_EXIT_CRITICAL();
    vTaskDelay(pdMS_TO_TICKS(SUSPEND_ENTRY_MS));
    HCD_ENTER_CRITICAL();

    if (port->state != HCD_PORT_STATE_SUSPENDING) {
        // Port state unexpectedly changed
        ret = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }

    // Here we are calling ll directly instead of hal, to allow the suspend/resume feature to be used as a managed usb
    // component in all active IDF releases (Currently IDF 5.4.x, IDF 5.5.x and IDF 6.0) and all it's minor releases
    // because the hal function usb_dwc_hal_port_check_if_suspended(port->hal) starts to be supported in IDF 5.5.2, (and IDF 5.4.2)
    // TODO: use usb_dwc_hal_hprt_get_port_suspend() instead of usb_dwc_ll_hprt_get_port_suspend() when IDF 5.5 is EOL

    // Sanity check, the root port should have entered the suspended state after the SUSPEND_ENTRY_MS delay
    if (!usb_dwc_ll_hprt_get_port_suspend(port->hal->dev)) {
        ret = ESP_ERR_NOT_FINISHED;
        goto exit;
    }

    // Gate the internal clock
    if (! _internal_clk_gate(port, true)) {
        ret = ESP_ERR_NOT_ALLOWED;
        goto exit;
    }

    port->state = HCD_PORT_STATE_SUSPENDED;
    ret = ESP_OK;

exit:
    return ret;
}

#ifdef AUTO_PM_LIGHT_SLEEP
static esp_err_t _port_cmd_bus_suspend_light_sleep(port_t *port)
{
    if (!(port->state == HCD_PORT_STATE_ENABLED && _port_check_all_pipes_halted(port))) {
        return ESP_ERR_INVALID_STATE;
    }
    usb_dwc_hal_port_suspend(port->hal);
    port->state = HCD_PORT_STATE_SUSPENDED;
    return ESP_OK;
}
#endif // AUTO_PM_LIGHT_SLEEP

static esp_err_t _port_cmd_bus_resume(port_t *port)
{
    esp_err_t ret;
    // Port can only be resumed if it was previously suspended
    if (port->state != HCD_PORT_STATE_SUSPENDED) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    // Un-gate the internal clock first, to be able to resume the root port
    if (!_internal_clk_gate(port, false)) {
        ret = ESP_ERR_NOT_ALLOWED;
        goto exit;
    }

    // Put and hold the bus in the K state.
    usb_dwc_hal_port_toggle_resume(port->hal, true);
    port->state = HCD_PORT_STATE_RESUMING;
    HCD_EXIT_CRITICAL();
    vTaskDelay(pdMS_TO_TICKS(RESUME_HOLD_MS));
    HCD_ENTER_CRITICAL();
    // Return and hold the bus to the J state (as port of the LS EOP)
    usb_dwc_hal_port_toggle_resume(port->hal, false);
    if (port->state != HCD_PORT_STATE_RESUMING || !port->flags.conn_dev_ena) {
        // Port state unexpectedly changed
        ret = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    HCD_EXIT_CRITICAL();
    vTaskDelay(pdMS_TO_TICKS(RESUME_RECOVERY_MS));
    HCD_ENTER_CRITICAL();
    if (port->state != HCD_PORT_STATE_RESUMING || !port->flags.conn_dev_ena) {
        // Port state unexpectedly changed
        ret = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    port->state = HCD_PORT_STATE_ENABLED;

    ret = ESP_OK;
exit:
    return ret;
}

static esp_err_t _port_cmd_disable(port_t *port)
{
    esp_err_t ret;
    if (port->state != HCD_PORT_STATE_ENABLED && port->state != HCD_PORT_STATE_SUSPENDED) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    // All pipes must be halted before disabling the port
    if (!_port_check_all_pipes_halted(port)) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    // If disabling from suspended state, un-gate the internal clock to be able the disable the root port
    if (port->state == HCD_PORT_STATE_SUSPENDED) {
        if (!_internal_clk_gate(port, false)) {
            ret = ESP_ERR_NOT_ALLOWED;
            goto exit;
        }
    }

    // All pipes are guaranteed to be halted or freed at this point. Proceed to disable the port
    port->flags.disable_requested = 1;
    usb_dwc_hal_port_disable(port->hal);
    _internal_port_event_wait(port);
    if (port->state != HCD_PORT_STATE_DISABLED) {
        // Port state unexpectedly changed
        ret = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    ret = ESP_OK;
exit:
    return ret;
}

/**
 * @brief Initialize the USB DWC HAL of this port
 *
 * Maps the requested features (FS/LS-only flag from the port config, DMA mode from Kconfig)
 * to the USB DWC HAL configuration and initializes the HAL.
 *
 * The implementation adapts to the ESP-IDF version via the HAL feature macros,
 * in three tiers:
 * - USB_DWC_HAL_HAS_BUFFER_DMA: Full configuration support, usb_dwc_hal_config_t
 *   has the dma_mode field (its presence implies USB_DWC_HAL_INIT_HAS_CONFIG)
 * - USB_DWC_HAL_INIT_HAS_CONFIG only: Configuration support without DMA mode selection.
 *   Buffer DMA mode is not supported
 * - Neither: Legacy HAL, only usb_dwc_hal_init() exists. FS/LS-only host and Buffer
 *   DMA mode are not supported
 *
 * Buffer DMA mode can only be enabled together with USB_DWC_HAL_HAS_BUFFER_DMA
 * Other unsupported requested features are rejected with ESP_ERR_NOT_SUPPORTED before initializing the HAL.
 *
 * @param[in] port_obj Port object
 * @param[in] port_number USB port number
 * @param[in] port_config HCD port configuration
 * @return
 *     - ESP_OK: HAL initialized successfully
 *     - ESP_ERR_NOT_SUPPORTED: Requested configuration is not supported by this ESP-IDF version
 */
static esp_err_t hal_init(port_t *port_obj, int port_number, const hcd_port_config_t *port_config)
{
    // Requested features, resolved from the HCD port config and Kconfig
    const bool fsls_only = port_config->fsls_only;

#if defined(USB_DWC_HAL_HAS_BUFFER_DMA)
    // Full HAL configuration support: flags and DMA mode selection
    const usb_dwc_hal_config_t hal_config = {
        .flags = fsls_only ? USB_DWC_HAL_CONFIG_FLAG_FSLS_ONLY : 0,
#if DWC_DMA_MODE_BUFFER
        .dma_mode = USB_DWC_HAL_DMA_MODE_BUFFER,
#else
        .dma_mode = USB_DWC_HAL_DMA_MODE_DESC,
#endif // DWC_DMA_MODE_BUFFER
    };
    usb_dwc_hal_init_with_config(port_obj->hal, port_number, &hal_config);

#elif defined(USB_DWC_HAL_INIT_HAS_CONFIG)
    // HAL configuration support, but without DMA mode selection
    const usb_dwc_hal_config_t hal_config = {
        .flags = fsls_only ? USB_DWC_HAL_CONFIG_FLAG_FSLS_ONLY : 0,
    };
    usb_dwc_hal_init_with_config(port_obj->hal, port_number, &hal_config);

#else
    // Legacy HAL: no configuration support at all
    if (fsls_only) {
        ESP_LOGE(HCD_DWC_TAG, "FS/LS-only host requires ESP-IDF with USB DWC HAL configuration support");
        return ESP_ERR_NOT_SUPPORTED;
    }
    usb_dwc_hal_init(port_obj->hal, port_number);
#endif // USB_DWC_HAL_HAS_BUFFER_DMA

    return ESP_OK;
}

// ----------------------- Public --------------------------

esp_err_t hcd_port_init(int port_number, const hcd_port_config_t *port_config, hcd_port_handle_t *port_hdl)
{
    HCD_CHECK(port_number >= 0 && port_config != NULL && port_hdl != NULL, ESP_ERR_INVALID_ARG);
    HCD_CHECK(port_number < HCD_NUM_PORTS, ESP_ERR_NOT_FOUND);

    HCD_ENTER_CRITICAL();
    HCD_CHECK_FROM_CRIT(!s_port_inited[port_number], ESP_ERR_INVALID_STATE);
    s_port_inited[port_number] = true; // Reserve the port slot to avoid concurrent init
    HCD_EXIT_CRITICAL();

    esp_err_t err_ret = ESP_OK;
    bool hal_inited = false;
    bool isr_allocated = false;
    port_t *port_obj = port_obj_alloc();
    if (port_obj == NULL) {
        err_ret = ESP_ERR_NO_MEM;
        goto clean_up;
    }

    port_obj->periph_idx = port_number;
    TAILQ_INIT(&port_obj->pipes_idle_tailq);
    TAILQ_INIT(&port_obj->pipes_active_tailq);
    port_obj->state = HCD_PORT_STATE_NOT_POWERED;
    port_obj->last_event = HCD_PORT_EVENT_NONE;
    port_obj->callback = port_config->callback;
    port_obj->callback_arg = port_config->callback_arg;
    port_obj->context = port_config->context;

    // Apply custom FIFO config if provided
    if (port_config->fifo_config != NULL) {
        err_ret = convert_fifo_config_to_hal_config(port_config->fifo_config, &port_obj->fifo_config);
        if (err_ret != ESP_OK) {
            goto clean_up;
        }
    }

    // Allocate interrupt (disabled by default; enabled after init completes)
    const int irq_index = usb_dwc_info.controllers[port_number].irq;
    err_ret = esp_intr_alloc(irq_index,
                             port_config->intr_flags | ESP_INTR_FLAG_INTRDISABLED,
                             intr_hdlr_main,
                             (void *)port_obj,
                             &port_obj->isr_hdl);
    if (err_ret != ESP_OK) {
        ESP_LOGE(HCD_DWC_TAG, "Interrupt alloc error: %s", esp_err_to_name(err_ret));
        goto clean_up;
    }
    isr_allocated = true;

    // USB-HAL's size is dependent on its configuration, namely on number of channels in the configuration
    // We must first initialize the HAL, to get the number of channels and then allocate memory for the channels
    err_ret = hal_init(port_obj, port_number, port_config);
    if (err_ret != ESP_OK) {
        goto clean_up;
    }
    hal_inited = true;
    port_obj->hal->channels.hdls = calloc(port_obj->hal->constant_config.chan_num_total, sizeof(usb_dwc_hal_chan_t *));
    if (port_obj->hal->channels.hdls == NULL) {
        err_ret = ESP_ERR_NO_MEM;
        goto clean_up;
    }

    // Clear the frame list. We will set the frame list register and enable periodic scheduling after a successful reset
    memset(port_obj->frame_list, 0, FRAME_LIST_LEN * sizeof(uint32_t));
    // If FIFO config is zeroed -> calculate from bias
    if (_is_fifo_config_by_bias(&port_obj->fifo_config)) {
        // Calculate default FIFO sizes based on Kconfig bias settings
        _calculate_fifo_from_bias(port_obj, port_obj->hal);
    }

    esp_intr_enable(port_obj->isr_hdl);
    *port_hdl = (hcd_port_handle_t)port_obj;
    ESP_LOGD(HCD_DWC_TAG, "FIFO config lines: RX=%" PRIu32 ", PTX=%" PRIu32 ", NPTX=%" PRIu32,
             port_obj->fifo_config.rx_fifo_lines,
             port_obj->fifo_config.ptx_fifo_lines,
             port_obj->fifo_config.nptx_fifo_lines);
    vTaskDelay(pdMS_TO_TICKS(INIT_DELAY_MS));    // Need a short delay before host mode takes effect
    return ESP_OK;

clean_up:
    if (port_obj != NULL) {
        if (hal_inited && port_obj->hal != NULL && port_obj->hal->channels.hdls != NULL) {
            free(port_obj->hal->channels.hdls);
            port_obj->hal->channels.hdls = NULL;
        }
        if (hal_inited) {
            usb_dwc_hal_deinit(port_obj->hal);
        }
        if (isr_allocated) {
            esp_intr_free(port_obj->isr_hdl);
        }
        port_obj_free(port_obj);
    }
    HCD_ENTER_CRITICAL();
    s_port_inited[port_number] = false;
    HCD_EXIT_CRITICAL();
    return err_ret;
}

esp_err_t hcd_port_deinit(hcd_port_handle_t port_hdl)
{
    port_t *port = (port_t *)port_hdl;
    HCD_CHECK(port != NULL, ESP_ERR_INVALID_ARG);

    HCD_ENTER_CRITICAL();
    HCD_CHECK_FROM_CRIT(s_port_inited[port->periph_idx]
                        && port->num_pipes_idle == 0 && port->num_pipes_queued == 0
                        && (port->state == HCD_PORT_STATE_NOT_POWERED || port->state == HCD_PORT_STATE_RECOVERY)
                        && port->task_waiting_port_notif == NULL,
                        ESP_ERR_INVALID_STATE);
    s_port_inited[port->periph_idx] = false;
    esp_intr_disable(port->isr_hdl);
    HCD_EXIT_CRITICAL();

    esp_intr_free(port->isr_hdl);
    free(port->hal->channels.hdls);
    usb_dwc_hal_deinit(port->hal);
    port_obj_free(port);
    return ESP_OK;
}

esp_err_t hcd_port_command(hcd_port_handle_t port_hdl, hcd_port_cmd_t command)
{
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    port_t *port = (port_t *)port_hdl;
    xSemaphoreTake(port->port_mux, portMAX_DELAY);
    HCD_ENTER_CRITICAL();
    if (s_port_inited[port->periph_idx] && !port->flags.event_pending) { // Port events need to be handled first before issuing a command
        port->flags.cmd_processing = 1;
        switch (command) {
        case HCD_PORT_CMD_POWER_ON: {
            ret = _port_cmd_power_on(port);
            break;
        }
        case HCD_PORT_CMD_POWER_OFF: {
            ret = _port_cmd_power_off(port);
            break;
        }
        case HCD_PORT_CMD_RESET: {
            ret = _port_cmd_reset(port);
            break;
        }
        case HCD_PORT_CMD_SUSPEND: {
            ret = _port_cmd_bus_suspend(port);
            break;
        }
        case HCD_PORT_CMD_RESUME: {
            ret = _port_cmd_bus_resume(port);
            break;
        }
        case HCD_PORT_CMD_DISABLE: {
            ret = _port_cmd_disable(port);
            break;
        }
#ifdef AUTO_PM_LIGHT_SLEEP
        case HCD_PORT_CMD_SUSPEND_LIGHT_SLEEP: {
            ret = _port_cmd_bus_suspend_light_sleep(port);
            break;
        }
#endif // AUTO_PM_LIGHT_SLEEP
        }
        port->flags.cmd_processing = 0;
    }
    HCD_EXIT_CRITICAL();
    xSemaphoreGive(port->port_mux);
    return ret;
}

hcd_port_state_t hcd_port_get_state(hcd_port_handle_t port_hdl)
{
    port_t *port = (port_t *)port_hdl;
    hcd_port_state_t ret;
    HCD_ENTER_CRITICAL();
    ret = port->state;
    HCD_EXIT_CRITICAL();
    return ret;
}

esp_err_t hcd_port_get_speed(hcd_port_handle_t port_hdl, usb_speed_t *speed)
{
    port_t *port = (port_t *)port_hdl;
    HCD_CHECK(speed != NULL, ESP_ERR_INVALID_ARG);
    HCD_ENTER_CRITICAL();
    // Device speed is only valid if there is device connected to the port that has been reset
    HCD_CHECK_FROM_CRIT(port->flags.conn_dev_ena, ESP_ERR_INVALID_STATE);
    *speed = get_usb_port_speed(usb_dwc_hal_port_get_conn_speed(port->hal));
    HCD_EXIT_CRITICAL();
    return ESP_OK;
}

hcd_port_event_t hcd_port_handle_event(hcd_port_handle_t port_hdl)
{
    port_t *port = (port_t *)port_hdl;
    hcd_port_event_t ret = HCD_PORT_EVENT_NONE;
    xSemaphoreTake(port->port_mux, portMAX_DELAY);
    HCD_ENTER_CRITICAL();
    if (s_port_inited[port->periph_idx] && port->flags.event_pending) {
        port->flags.event_pending = 0;
        port->flags.event_processing = 1;
        ret = port->last_event;
        switch (ret) {
        case HCD_PORT_EVENT_CONNECTION: {
            if (_port_debounce(port)) {
                ret = HCD_PORT_EVENT_CONNECTION;
            }
            break;
        }
        case HCD_PORT_EVENT_DISCONNECTION:
        case HCD_PORT_EVENT_ERROR:
        case HCD_PORT_EVENT_OVERCURRENT: {
            break;
        }
        default: {
            break;
        }
        }
        port->flags.event_processing = 0;
    } else {
        ret = HCD_PORT_EVENT_NONE;
    }
    HCD_EXIT_CRITICAL();
    xSemaphoreGive(port->port_mux);
    return ret;
}

esp_err_t hcd_port_recover(hcd_port_handle_t port_hdl)
{
    port_t *port = (port_t *)port_hdl;
    HCD_ENTER_CRITICAL();
    HCD_CHECK_FROM_CRIT(s_port_inited[port->periph_idx] && port->state == HCD_PORT_STATE_RECOVERY
                        && port->num_pipes_idle == 0 && port->num_pipes_queued == 0
                        && port->flags.val == 0 && port->task_waiting_port_notif == NULL,
                        ESP_ERR_INVALID_STATE);

    // In case, we are recovering from a state which has gated internal clock, ungate it to be able to reconnect a device
    // Soft reset does not clear the GateHclk bit
    _internal_clk_gate(port, false);
    // We are about to do a soft reset on the peripheral. Disable the peripheral throughout
    esp_intr_disable(port->isr_hdl);
    usb_dwc_hal_core_soft_reset(port->hal);
    port->state = HCD_PORT_STATE_NOT_POWERED;
    port->last_event = HCD_PORT_EVENT_NONE;
    port->flags.val = 0;

    // Clear the frame list. We set the frame list register and enable periodic scheduling after a successful reset
    memset(port->frame_list, 0, FRAME_LIST_LEN * sizeof(uint32_t));
    esp_intr_enable(port->isr_hdl);
    HCD_EXIT_CRITICAL();
    return ESP_OK;
}

void *hcd_port_get_context(hcd_port_handle_t port_hdl)
{
    port_t *port = (port_t *)port_hdl;
    void *ret;
    HCD_ENTER_CRITICAL();
    ret = port->context;
    HCD_EXIT_CRITICAL();
    return ret;
}

esp_err_t hcd_port_check_all_pipes_idle(hcd_port_handle_t port_hdl)
{
    port_t *port = (port_t *)port_hdl;

    HCD_ENTER_CRITICAL();
    HCD_CHECK_FROM_CRIT(s_port_inited[port->periph_idx], ESP_ERR_INVALID_STATE);
    HCD_CHECK_FROM_CRIT(port->num_pipes_queued == 0, ESP_ERR_NOT_FINISHED);
    HCD_EXIT_CRITICAL();

    return ESP_OK;
}
// --------------------------------------------------- HCD Pipes -------------------------------------------------------

// ----------------------- Private -------------------------

static inline hcd_pipe_event_t USB_HOST_ISR_ATTR pipe_decode_error_event(usb_dwc_hal_chan_error_t chan_error)
{
    hcd_pipe_event_t event = HCD_PIPE_EVENT_NONE;
    switch (chan_error) {
#if DWC_DMA_MODE_DESC
    // Channel error present only in Scatter-Gather DMA
    case USB_DWC_HAL_CHAN_ERROR_XCS_XACT:
        event = HCD_PIPE_EVENT_ERROR_XFER;
        break;
    case USB_DWC_HAL_CHAN_ERROR_BNA:
        event = HCD_PIPE_EVENT_ERROR_URB_NOT_AVAIL;
        break;
#else
    // Channel error present only in Buffer DMA
    case USB_DWC_HAL_CHAN_ERROR_XACT_ERR:
    case USB_DWC_HAL_CHAN_ERROR_DATA_TGL:
        event = HCD_PIPE_EVENT_ERROR_XFER;
        break;
#endif // DWC_DMA_MODE_DESC
    // Channel errors present in both DMA modes
    case USB_DWC_HAL_CHAN_ERROR_PKT_BBL:
        event = HCD_PIPE_EVENT_ERROR_OVERFLOW;
        break;
    case USB_DWC_HAL_CHAN_ERROR_STALL:
        event = HCD_PIPE_EVENT_ERROR_STALL;
        break;
    default:
        break;
    }
    return event;
}

#if DWC_DMA_MODE_DESC
/**
 * @brief Allocate a transfer slot (Descriptor DMA mode)
 *
 * Allocates the software structure used to manage a single transfer slot, together with the transfer
 * descriptor (QTD) list. The descriptor list length is derived from the transfer type, and the list is
 * allocated with the alignment and memory capabilities required by the USB-DWC hardware.
 *
 * @param[in] type Transfer type the slot is allocated for
 *
 * @return
 *    - Pointer to the allocated transfer slot on success
 *    - NULL if allocation failed
 */
static urb_slot_t *urb_slot_alloc(usb_transfer_type_t type)
{
    int desc_list_len;
    switch (type) {
    case USB_TRANSFER_TYPE_CTRL:
        desc_list_len = XFER_LIST_LEN_CTRL;
        break;
    case USB_TRANSFER_TYPE_ISOCHRONOUS:
        desc_list_len = XFER_LIST_LEN_ISOC;
        break;
    case USB_TRANSFER_TYPE_BULK:
        desc_list_len = XFER_LIST_LEN_BULK;
        break;
    default:    // USB_TRANSFER_TYPE_INTR:
        desc_list_len = XFER_LIST_LEN_INTR;
        break;
    }

    // Transfer slot: Software structure for managing a single in-flight transfer
    urb_slot_t *urb_slot = calloc(1, sizeof(urb_slot_t));
    if (urb_slot == NULL) {
        return NULL;
    }

    // Transfer descriptor list: Must be 512 aligned and DMA capable (USB-DWC requirement) and its size must be cache aligned
    void *xfer_desc_list = heap_caps_aligned_calloc(USB_DWC_QTD_LIST_MEM_ALIGN, desc_list_len * sizeof(usb_dwc_ll_dma_qtd_t), 1, XFER_DESC_LIST_CAPS);

    if ((xfer_desc_list == NULL) || ((uintptr_t)xfer_desc_list & (USB_DWC_QTD_LIST_MEM_ALIGN - 1))) {
        free(urb_slot);
        heap_caps_free(xfer_desc_list);
        return NULL;
    }
    urb_slot->xfer_desc_list = xfer_desc_list;

    // Note for developers: We do not use heap_caps_get_allocated_size() because it is broken with HEAP_POISONING=COMPREHENSIVE
    size_t cache_align = 0;
    esp_cache_get_alignment(XFER_DESC_LIST_CAPS, &cache_align);
    urb_slot->xfer_desc_list_len_bytes = ALIGN_UP(desc_list_len * sizeof(usb_dwc_ll_dma_qtd_t), cache_align);
    return urb_slot;
}
#else // DWC_DMA_MODE_DESC
/**
 * @brief Allocate a transfer slot (Buffer DMA mode)
 *
 * Allocates only the software structure used to manage a single transfer slot. Buffer DMA mode does not
 * use a transfer descriptor list, so no descriptor list is allocated.
 *
 * @param[in] type Transfer type the slot is allocated for (unused in Buffer DMA mode)
 * @note Only available for CTRL, BULK, and INTR transfers. Isochronous is not yet supported.
 * @return
 *    - Pointer to the allocated transfer slot on success
 *    - NULL if allocation failed
 */
static urb_slot_t *urb_slot_alloc(usb_transfer_type_t type)
{
    if (type == USB_TRANSFER_TYPE_CTRL || type == USB_TRANSFER_TYPE_BULK || type == USB_TRANSFER_TYPE_INTR) {
        return calloc(1, sizeof(urb_slot_t));
    } else {
        ESP_LOGE(HCD_DWC_TAG, "Not supported transfer type selected");
        abort();    // Not yet supported (isochronous)
        return NULL;
    }
}
#endif // DWC_DMA_MODE_DESC

static void urb_slot_free(urb_slot_t *urb_slot)
{
    if (urb_slot == NULL) {
        return;
    }
#if DWC_DMA_MODE_DESC
    heap_caps_free(urb_slot->xfer_desc_list);
#endif // DWC_DMA_MODE_DESC
    free(urb_slot);
}

/**
 * @brief Validate USB transfer-type and speed constraints for a pipe
 *
 * The following USB 2.0 constraints are enforced:
 * - A Low-Speed root port cannot communicate with a Full-Speed device.
 * - Low-Speed devices do not support Bulk or Isochronous endpoints.
 * - Interrupt endpoint bInterval ranges (USB 2.0 Specification, Table 9-13):
 *   - Full-/Low-Speed: 1..255 frames. Note: §5.7.4 recommends a 10 ms minimum
 *     polling period for Low-Speed, but Table 9-13 permits 1..255 (as accepted
 *     by Linux host), so the Table 9-13 range is enforced.
 *   - High-Speed: 1..16, encoding 2^(bInterval - 1) microframes.
 * - Full-/low-speed devices on a high-speed root port require a valid TT route and buffer DMA.
 * - Periodic split transactions are not supported.
 *
 * @param pipe_config Pipe configuration, including device speed and endpoint descriptor
 * @param port_speed Speed of the root port's connected device
 * @param type USB transfer type requested for the pipe
 * @return true if the pipe configuration satisfies the enforced USB constraints
 * @return false otherwise
 */
static bool pipe_args_usb_compliance_verification(const hcd_pipe_config_t *pipe_config, usb_speed_t port_speed, usb_transfer_type_t type)
{
    if (port_speed == USB_SPEED_LOW && pipe_config->dev_speed == USB_SPEED_FULL) {
        ESP_LOGE(HCD_DWC_TAG, "Low speed port does not support full speed pipe");
        return false;
    }

    // Needs split, if port is HIGH and device is FULL or LOW
    const bool needs_split = port_speed == USB_SPEED_HIGH && pipe_config->dev_speed < USB_SPEED_HIGH;
    const bool split_route_set = pipe_config->split_hub_addr != 0;
    // Split route must be provided exactly when the pipe needs split transactions
    if (needs_split != split_route_set) {
        ESP_LOGE(HCD_DWC_TAG, "Invalid split transaction route");
        return false;
    }
    const bool hub_addr_valid = pipe_config->split_hub_addr <= 127;
    const bool hub_port_valid = pipe_config->split_hub_port >= 1 && pipe_config->split_hub_port <= 127;
    // For split pipes, the TT route must be valid: hub address and port both in range 1..127
    if (needs_split && !(hub_addr_valid && hub_port_valid)) {
        ESP_LOGE(HCD_DWC_TAG, "Invalid split transaction route");
        return false;
    }
    if (needs_split && DWC_DMA_MODE_DESC) {
        ESP_LOGE(HCD_DWC_TAG, "Split transactions require buffer DMA");
        return false;
    }
    if (needs_split && (type == USB_TRANSFER_TYPE_INTR || type == USB_TRANSFER_TYPE_ISOCHRONOUS)) {
        ESP_LOGE(HCD_DWC_TAG, "Periodic split transactions are not supported");
        return false;
    }

    if (pipe_config->dev_speed == USB_SPEED_LOW && (type == USB_TRANSFER_TYPE_BULK || type == USB_TRANSFER_TYPE_ISOCHRONOUS)) {
        ESP_LOGE(HCD_DWC_TAG, "Low speed does not support Bulk or Isochronous pipes");
        return false;
    }

    if (type == USB_TRANSFER_TYPE_INTR) {
        const uint8_t b_interval = pipe_config->ep_desc->bInterval;
        if (pipe_config->dev_speed == USB_SPEED_HIGH && (b_interval < 1 || b_interval > 16)) {
            ESP_LOGE(HCD_DWC_TAG, "High-speed interrupt bInterval (%d) must be in range 1..16", b_interval);
            return false;
        }
    }

    return true;
}

static bool pipe_alloc_hcd_support_verification(usb_dwc_hal_context_t *hal, const usb_ep_desc_t *ep_desc)
{
    assert(hal != NULL);
    assert(ep_desc != NULL);

    usb_hal_fifo_mps_limits_t mps_limits = {0};
    usb_dwc_hal_get_mps_limits(hal, &mps_limits);
    const usb_transfer_type_t type = USB_EP_DESC_GET_XFERTYPE(ep_desc);

    // Check the pipe's interval is not zero
    if ((type == USB_TRANSFER_TYPE_INTR || type == USB_TRANSFER_TYPE_ISOCHRONOUS) &&
            (ep_desc->bInterval == 0)) {
        ESP_LOGE(HCD_DWC_TAG, "bInterval value (%d) invalid for pipe type INTR/ISOC",
                 ep_desc->bInterval);
        return false;
    }

    // Check if pipe MPS exceeds HCD MPS limits (due to DWC FIFO sizing)
    int limit;
    if (USB_EP_DESC_GET_EP_DIR(ep_desc)) { // IN
        limit = mps_limits.in_mps;
    } else {    // OUT
        if (type == USB_TRANSFER_TYPE_CTRL || type == USB_TRANSFER_TYPE_BULK) {
            limit = mps_limits.non_periodic_out_mps;
        } else {
            limit = mps_limits.periodic_out_mps;
        }
    }

    if (USB_EP_DESC_GET_MPS(ep_desc) > limit) {
        ESP_LOGE(HCD_DWC_TAG, "EP MPS (%d) exceeds supported limit (%d)",
                 USB_EP_DESC_GET_MPS(ep_desc),
                 limit);
        return false;
    }

    return true;
}

/**
 * @brief Derive channel characteristics and scheduling interval from the pipe configuration
 *
 * @param[in] pipe_config Device and endpoint configuration
 * @param[in] type Endpoint transfer type
 * @param[in] is_default_pipe Whether this is the default control pipe
 * @param[in] pipe_idx Allocation index used as the periodic schedule offset
 * @param[in] port_speed Root port speed
 * @param[out] ep_char Channel characteristics
 */
static void pipe_set_ep_char(const hcd_pipe_config_t *pipe_config, usb_transfer_type_t type, bool is_default_pipe, int pipe_idx, usb_speed_t port_speed, usb_dwc_hal_ep_char_t *ep_char)
{
    // Initialize EP characteristics
    usb_dwc_xfer_type_t hal_xfer_type;
    switch (type) {
    case USB_TRANSFER_TYPE_CTRL:
        hal_xfer_type = USB_DWC_XFER_TYPE_CTRL;
        break;
    case USB_TRANSFER_TYPE_ISOCHRONOUS:
        hal_xfer_type = USB_DWC_XFER_TYPE_ISOCHRONOUS;
        break;
    case USB_TRANSFER_TYPE_BULK:
        hal_xfer_type = USB_DWC_XFER_TYPE_BULK;
        break;
    default:    // USB_TRANSFER_TYPE_INTR
        hal_xfer_type = USB_DWC_XFER_TYPE_INTR;
        break;
    }
    ep_char->type = hal_xfer_type;
    if (is_default_pipe) {
        ep_char->bEndpointAddress = 0;
        // Set the default pipe's MPS to the worst case MPS for the device's speed
        ep_char->mps = (pipe_config->dev_speed == USB_SPEED_LOW) ? CTRL_EP_MAX_MPS_LS : CTRL_EP_MAX_MPS_HSFS;
    } else {
        ep_char->bEndpointAddress = pipe_config->ep_desc->bEndpointAddress;
        ep_char->mps = USB_EP_DESC_GET_MPS(pipe_config->ep_desc);
    }
    ep_char->dev_addr = pipe_config->dev_addr;
    ep_char->ls_via_fs_hub = 0;
#if DWC_DMA_MODE_BUFFER
    ep_char->split.hub_addr = pipe_config->split_hub_addr;
    ep_char->split.hub_port = pipe_config->split_hub_port;
    if (ep_char->split.hub_addr && pipe_config->dev_speed == USB_SPEED_LOW) {
        ep_char->ls_via_fs_hub = 1;
    }
#endif
    if (pipe_idx > 0) {
        // TODO: remove warning after IDF-12986
        if (port_speed == USB_SPEED_FULL && pipe_config->dev_speed == USB_SPEED_LOW) {
            ESP_LOGW(HCD_DWC_TAG, "Low-speed, extra delay will be applied in ISR");
            ep_char->ls_via_fs_hub = 1;
        }
    }
    // Calculate the pipe's interval in terms of USB frames
    // @see USB-OTG programming guide chapter 6.5 for more information
    if (type == USB_TRANSFER_TYPE_INTR || type == USB_TRANSFER_TYPE_ISOCHRONOUS) {
        // Convert bInterval field to real value
        // @see USB 2.0 specs, Table 9-13
        unsigned int interval_value;
        if (type == USB_TRANSFER_TYPE_INTR && pipe_config->dev_speed != USB_SPEED_HIGH) {
            interval_value = pipe_config->ep_desc->bInterval;
        } else {
            interval_value = (1U << (pipe_config->ep_desc->bInterval - 1));
        }
        ep_char->periodic.interval = interval_value;
        // We are the Nth pipe to be allocated. Use N as a phase offset
        unsigned int xfer_list_len = (type == USB_TRANSFER_TYPE_INTR) ? XFER_LIST_LEN_INTR : XFER_LIST_LEN_ISOC;
        ep_char->periodic.offset = (pipe_idx % xfer_list_len) % interval_value;
        ep_char->periodic.is_hs = (pipe_config->dev_speed == USB_SPEED_HIGH);
    } else {
        ep_char->periodic.interval = 0;
        ep_char->periodic.offset = 0;
    }
}

// ---------------------- Commands -------------------------

static esp_err_t _pipe_cmd_halt(pipe_t *pipe)
{
    esp_err_t ret;

    // If pipe is already halted, just return.
    if (pipe->state == HCD_PIPE_STATE_HALTED) {
        ret = ESP_OK;
        goto exit;
    }
    // If the pipe's port is invalid, we just mark the pipe as halted without needing to halt the underlying channel
    if (pipe->port->flags.conn_dev_ena // Skip halting the underlying channel if the port is invalid
            && !usb_dwc_hal_chan_request_halt(pipe->chan_obj)) {   // Check if the channel is already halted
        // Channel is not halted, we need to request and wait for a haltWe need to wait for channel to be halted.
        pipe->cs_flags.waiting_halt = 1;
        _internal_pipe_event_wait(pipe);
        pipe->cs_flags.waiting_halt = 0;
        // State should have been updated in the ISR
        assert(pipe->state == HCD_PIPE_STATE_HALTED);
    } else {
        // We are already halted, just need to update the state
        usb_dwc_hal_chan_mark_halted(pipe->chan_obj);
        pipe->state = HCD_PIPE_STATE_HALTED;
    }
    if (pipe_is_split(pipe) && pipe->urb_slot_ring.is_executing) {
        // A split URB may be waiting between phases, or the root port may have gone away during halt.
        _slot_done(pipe, pipe->chan_obj, HCD_PIPE_EVENT_NONE, pipe->port->flags.conn_dev_ena);
        _slot_parse(pipe);
        pipe->last_event = HCD_PIPE_EVENT_URB_DONE;
        if (pipe->callback != NULL) {
            HCD_EXIT_CRITICAL();
            pipe->callback((hcd_pipe_handle_t)pipe, pipe->last_event, pipe->callback_arg, false);
            HCD_ENTER_CRITICAL();
        }
    }
    ret = ESP_OK;
exit:
    return ret;
}

static esp_err_t _pipe_cmd_flush(pipe_t *pipe)
{
    esp_err_t ret;
    // The pipe must be halted in order to be flushed
    if (pipe->state != HCD_PIPE_STATE_HALTED) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    // If the port is still valid, we are canceling transfers. Otherwise, we are flushing due to a port error
    bool canceled = pipe->port->flags.conn_dev_ena;
    bool call_pipe_cb;
    // Flush any filled slots
    call_pipe_cb = _slot_flush_all(pipe, canceled);
    // Move all URBs from the pending tailq to the done tailq
    if (pipe->num_urb_pending > 0) {
        // Process all remaining pending URBs
        urb_t *urb;
        TAILQ_FOREACH(urb, &pipe->pending_urb_tailq, tailq_entry) {
            // Update the URB's current state
            urb->hcd_var = URB_HCD_STATE_DONE;
            // URBs were never executed, Update the actual_num_bytes and status
            urb->transfer.actual_num_bytes = 0;
            urb->transfer.status = (canceled) ? USB_TRANSFER_STATUS_CANCELED : USB_TRANSFER_STATUS_NO_DEVICE;
            if (pipe->ep_char.type == USB_DWC_XFER_TYPE_ISOCHRONOUS) {
                // Update the URB's isoc packet descriptors as well
                for (int pkt_idx = 0; pkt_idx < urb->transfer.num_isoc_packets; pkt_idx++) {
                    urb->transfer.isoc_packet_desc[pkt_idx].actual_num_bytes = 0;
                    urb->transfer.isoc_packet_desc[pkt_idx].status = (canceled) ? USB_TRANSFER_STATUS_CANCELED : USB_TRANSFER_STATUS_NO_DEVICE;
                }
            }
        }
        // Concatenated pending tailq to the done tailq
        TAILQ_CONCAT(&pipe->done_urb_tailq, &pipe->pending_urb_tailq, tailq_entry);
        pipe->num_urb_done += pipe->num_urb_pending;
        pipe->num_urb_pending = 0;
        call_pipe_cb = true;
    }
    if (call_pipe_cb) {
        // One or more URBs can be dequeued as a result of the flush. We need to call the callback
        HCD_EXIT_CRITICAL();
        pipe->callback((hcd_pipe_handle_t)pipe, HCD_PIPE_EVENT_URB_DONE, pipe->callback_arg, false);
        HCD_ENTER_CRITICAL();
    }
    ret = ESP_OK;
exit:
    return ret;
}

static esp_err_t _pipe_cmd_clear(pipe_t *pipe)
{
    esp_err_t ret;
    // Pipe must be in the halted state in order to be made active, and there must be an enabled device on the port
    if (pipe->state != HCD_PIPE_STATE_HALTED || !pipe->port->flags.conn_dev_ena) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    // Update the pipe's state
    pipe->state = HCD_PIPE_STATE_ACTIVE;
    if (pipe->num_urb_pending > 0) {
        // Fill as many slots as possible
        while (_slot_can_fill(pipe)) {
            _slot_fill(pipe);
        }
    }
    // Execute any filled slots
    if (_slot_can_exec(pipe)) {
        _slot_exec(pipe);
    }

    ret = ESP_OK;
exit:
    return ret;
}

static esp_err_t _pipe_cmd_reset_data_toggle(pipe_t *pipe)
{
    esp_err_t ret;
    // Pipe must be in the halted state, so the underlying channel is disabled and HCTSIZ.Pid can be reprogrammed
    if (pipe->state != HCD_PIPE_STATE_HALTED) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    // Bulk/interrupt pipes rely on the core-maintained HCTSIZ.Pid. Resync it to DATA0 only when the device
    // endpoint's data toggle was reinitialized to DATA0 as well, i.e. via CLEAR_FEATURE(ENDPOINT_HALT) (USB 2.0 section 9.4.5).
    // Control pipes set their stage PIDs explicitly and isochronous pipes have no data toggle
    if (pipe->ep_char.type == USB_DWC_XFER_TYPE_BULK || pipe->ep_char.type == USB_DWC_XFER_TYPE_INTR) {
        usb_dwc_hal_chan_set_pid(pipe->chan_obj, 0);    // 0 = DATA0
    }
    ret = ESP_OK;
exit:
    return ret;
}

// ----------------------- Public --------------------------

esp_err_t hcd_pipe_alloc(hcd_port_handle_t port_hdl, const hcd_pipe_config_t *pipe_config, hcd_pipe_handle_t *pipe_hdl)
{
    HCD_CHECK(port_hdl != NULL && pipe_config != NULL && pipe_hdl != NULL, ESP_ERR_INVALID_ARG);
    port_t *port = (port_t *)port_hdl;
    HCD_ENTER_CRITICAL();
    // Can only allocate a pipe if the target port is initialized and connected to an enabled device
    HCD_CHECK_FROM_CRIT(s_port_inited[port->periph_idx] && port->flags.conn_dev_ena, ESP_ERR_INVALID_STATE);
    usb_speed_t port_speed = port->speed;
    int pipe_idx = port->num_pipes_idle + port->num_pipes_queued;
    HCD_EXIT_CRITICAL();

    usb_transfer_type_t type;
    bool is_default;
    if (pipe_config->ep_desc == NULL) {
        // Default CTRL pipe allocation
        type = USB_TRANSFER_TYPE_CTRL;
        is_default = true;
    } else {
        type = USB_EP_DESC_GET_XFERTYPE(pipe_config->ep_desc);
        is_default = false;
    }

    esp_err_t ret;
    // Check if pipe configuration can be supported
    if (!pipe_args_usb_compliance_verification(pipe_config, port_speed, type)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    // Default pipes have a NULL ep_desc thus should skip the HCD support verification
    if (!is_default && !pipe_alloc_hcd_support_verification(port->hal, pipe_config->ep_desc)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    // Allocate the pipe resources
    pipe_t *pipe = calloc(1, sizeof(pipe_t));
    usb_dwc_hal_chan_t *chan_obj = calloc(1, sizeof(usb_dwc_hal_chan_t));
    urb_slot_t *urb_slots[NUM_XFER_SLOTS] = {0};
    if (pipe == NULL || chan_obj == NULL) {
        ret = ESP_ERR_NO_MEM;
        goto err;
    }
    for (int i = 0; i < NUM_XFER_SLOTS; i++) {
        urb_slots[i] = urb_slot_alloc(type);
        if (urb_slots[i] == NULL) {
            ret = ESP_ERR_NO_MEM;
            goto err;
        }
    }

    // Initialize pipe object
    TAILQ_INIT(&pipe->pending_urb_tailq);
    TAILQ_INIT(&pipe->done_urb_tailq);
    for (int i = 0; i < NUM_XFER_SLOTS; i++) {
        pipe->urb_slots[i] = urb_slots[i];
    }
    pipe->urb_slot_ring.num_to_fill = NUM_XFER_SLOTS;
    pipe->port = port;
    pipe->chan_obj = chan_obj;
    usb_dwc_hal_ep_char_t ep_char = {0};
    pipe_set_ep_char(pipe_config, type, is_default, pipe_idx, port_speed, &ep_char);
    memcpy(&pipe->ep_char, &ep_char, sizeof(usb_dwc_hal_ep_char_t));
    pipe->state = HCD_PIPE_STATE_ACTIVE;
    pipe->callback = pipe_config->callback;
    pipe->callback_arg = pipe_config->callback_arg;
    pipe->context = pipe_config->context;

    // Allocate channel
    HCD_ENTER_CRITICAL();
    if (!s_port_inited[port->periph_idx] || !port->flags.conn_dev_ena) {
        HCD_EXIT_CRITICAL();
        ret = ESP_ERR_INVALID_STATE;
        goto err;
    }
    bool chan_allocated = usb_dwc_hal_chan_alloc(port->hal, pipe->chan_obj, (void *) pipe);
    if (!chan_allocated) {
        HCD_EXIT_CRITICAL();
        // The only reason why alloc channel could return false is no more free channels
        ESP_LOGE(HCD_DWC_TAG, "No more HCD channels available");
        ret = ESP_ERR_NOT_SUPPORTED;
        goto err;
    }
    usb_dwc_hal_chan_set_ep_char(port->hal, pipe->chan_obj, &pipe->ep_char);
    CACHE_SYNC_FRAME_LIST(port->frame_list);
    // Add the pipe to the list of idle pipes in the port object
    TAILQ_INSERT_TAIL(&port->pipes_idle_tailq, pipe, tailq_entry);
    port->num_pipes_idle++;
    HCD_EXIT_CRITICAL();

    *pipe_hdl = (hcd_pipe_handle_t)pipe;
    return ESP_OK;

err:
    for (int i = 0; i < NUM_XFER_SLOTS; i++) {
        urb_slot_free(urb_slots[i]);
    }
    free(chan_obj);
    free(pipe);
    return ret;
}

int hcd_pipe_get_mps(hcd_pipe_handle_t pipe_hdl)
{
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    int mps;
    HCD_ENTER_CRITICAL();
    mps = pipe->ep_char.mps;
    HCD_EXIT_CRITICAL();
    return mps;
}

int hcd_pipe_get_xfer_size_limit(hcd_pipe_handle_t pipe_hdl)
{
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    int limit;
    // The below guard is used to differentiate the usb_dwc_hal_get_xfer_size_limit() API availability in HAL.
    // In Buffer DMA mode the API is always available; the fallback is only needed for Scatter/Gather DMA.
#if !defined(USB_DWC_LL_QTD_NON_ISO_MAX_XFER_SIZE) && DWC_DMA_MODE_DESC
    // Scatter/Gather DMA: the limit is the constant 17-bit non-isochronous qTD "Total bytes to transfer"
    // field, floored to a whole number of maximum-sized packets
    const int usb_dwc_qtd_non_iso_max_xfer_size = ((1U << 17) - 1);
    limit = usb_dwc_qtd_non_iso_max_xfer_size;
    limit -= (limit % pipe->ep_char.mps);
#else
    // The HAL returns the per-transfer byte limit floored to a whole number of maximum-sized packets.
    // It is DMA mode aware and replicates the above rules, but in HAL layer
    HCD_ENTER_CRITICAL();
    limit = (int)usb_dwc_hal_get_xfer_size_limit(pipe->port->hal, pipe->ep_char.mps);
    HCD_EXIT_CRITICAL();
#endif // !defined(USB_DWC_LL_QTD_NON_ISO_MAX_XFER_SIZE) && DWC_DMA_MODE_DESC
    return limit;
}

esp_err_t hcd_pipe_free(hcd_pipe_handle_t pipe_hdl)
{
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    HCD_ENTER_CRITICAL();
    // Check that all URBs have been removed and pipe has no pending events
    HCD_CHECK_FROM_CRIT(!pipe->urb_slot_ring.is_executing
                        && !pipe->cs_flags.has_urb,
                        ESP_ERR_INVALID_STATE);
    // Remove pipe from the list of idle pipes (it must be in the idle list because it should have no queued URBs)
    TAILQ_REMOVE(&pipe->port->pipes_idle_tailq, pipe, tailq_entry);
    pipe->port->num_pipes_idle--;
    usb_dwc_hal_chan_free(pipe->port->hal, pipe->chan_obj);
    HCD_EXIT_CRITICAL();

    // Free pipe resources
    for (int i = 0; i < NUM_XFER_SLOTS; i++) {
        urb_slot_free(pipe->urb_slots[i]);
    }
    free(pipe->chan_obj);
    free(pipe);
    return ESP_OK;
}

esp_err_t hcd_pipe_update_mps(hcd_pipe_handle_t pipe_hdl, int mps)
{
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    HCD_ENTER_CRITICAL();
    // Check if pipe is in the correct state to be updated
    HCD_CHECK_FROM_CRIT(!pipe->cs_flags.pipe_cmd_processing &&
                        !pipe->cs_flags.has_urb,
                        ESP_ERR_INVALID_STATE);
    pipe->ep_char.mps = mps;
    // Update the underlying channel's registers
    usb_dwc_hal_chan_set_ep_char(pipe->port->hal, pipe->chan_obj, &pipe->ep_char);
    HCD_EXIT_CRITICAL();
    return ESP_OK;
}

esp_err_t hcd_pipe_update_dev_addr(hcd_pipe_handle_t pipe_hdl, uint8_t dev_addr)
{
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    HCD_ENTER_CRITICAL();
    // Check if pipe is in the correct state to be updated
    HCD_CHECK_FROM_CRIT(!pipe->cs_flags.pipe_cmd_processing &&
                        !pipe->cs_flags.has_urb,
                        ESP_ERR_INVALID_STATE);
    pipe->ep_char.dev_addr = dev_addr;
    // Update the underlying channel's registers
    usb_dwc_hal_chan_set_ep_char(pipe->port->hal, pipe->chan_obj, &pipe->ep_char);
    HCD_EXIT_CRITICAL();
    return ESP_OK;
}

void *hcd_pipe_get_context(hcd_pipe_handle_t pipe_hdl)
{
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    void *ret;
    HCD_ENTER_CRITICAL();
    ret = pipe->context;
    HCD_EXIT_CRITICAL();
    return ret;
}

hcd_pipe_state_t hcd_pipe_get_state(hcd_pipe_handle_t pipe_hdl)
{
    hcd_pipe_state_t ret;
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    HCD_ENTER_CRITICAL();
    ret = pipe->state;
    HCD_EXIT_CRITICAL();
    return ret;
}

unsigned int hcd_pipe_get_num_urbs(hcd_pipe_handle_t pipe_hdl)
{
    unsigned int ret;
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    HCD_ENTER_CRITICAL();
    ret = pipe->num_urb_pending + pipe->num_urb_done;
    HCD_EXIT_CRITICAL();
    return ret;
}

esp_err_t hcd_pipe_command(hcd_pipe_handle_t pipe_hdl, hcd_pipe_cmd_t command)
{
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    esp_err_t ret = ESP_OK;

    HCD_ENTER_CRITICAL();
    pipe->cs_flags.pipe_cmd_processing = 1;
    switch (command) {
    case HCD_PIPE_CMD_HALT: {
        ret = _pipe_cmd_halt(pipe);
        break;
    }
    case HCD_PIPE_CMD_FLUSH: {
        ret = _pipe_cmd_flush(pipe);
        break;
    }
    case HCD_PIPE_CMD_CLEAR: {
        ret = _pipe_cmd_clear(pipe);
        break;
    }
    case HCD_PIPE_CMD_RESET_DATA_TOGGLE: {
        ret = _pipe_cmd_reset_data_toggle(pipe);
        break;
    }
    }
    pipe->cs_flags.pipe_cmd_processing = 0;
    HCD_EXIT_CRITICAL();
    return ret;
}

hcd_pipe_event_t hcd_pipe_get_event(hcd_pipe_handle_t pipe_hdl)
{
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    hcd_pipe_event_t ret;
    HCD_ENTER_CRITICAL();
    ret = pipe->last_event;
    pipe->last_event = HCD_PIPE_EVENT_NONE;
    HCD_EXIT_CRITICAL();
    return ret;
}

// ------------------------------------------------- Slot Control ----------------------------------------------------

// ------------------------------------------------- Slot fill -------------------------------------------------------

#if DWC_DMA_MODE_DESC
/**
 * @brief Fill a control transfer slot with setup, data, and status descriptors
 *
 * @param urb_slot Slot to fill
 * @param transfer Transfer to fill into the slot
 */
static inline void USB_HOST_ISR_ATTR _slot_fill_ctrl(urb_slot_t *urb_slot, usb_transfer_t *transfer)
{
    // Get information about the control transfer by analyzing the setup packet (the first 8 bytes of the URB's data)
    usb_setup_packet_t *setup_pkt = (usb_setup_packet_t *)transfer->data_buffer;
    const bool data_stg_in = (setup_pkt->bmRequestType & USB_BM_REQUEST_TYPE_DIR_IN);
    const bool data_stg_skip = (setup_pkt->wLength == 0);
    // Fill setup stage
    usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, 0, transfer->data_buffer, sizeof(usb_setup_packet_t),
                               USB_DWC_HAL_XFER_DESC_FLAG_SETUP | USB_DWC_HAL_XFER_DESC_FLAG_HOC);
    // Fill data stage
    if (data_stg_skip) {
        // Not data stage. Fill with an empty descriptor
        usb_dwc_hal_xfer_desc_clear(urb_slot->xfer_desc_list, 1);
    } else {
        // Fill data stage. Note that we still fill with transfer->num_bytes instead of setup_pkt->wLength as it's possible to require more bytes than wLength
        usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, 1, transfer->data_buffer + sizeof(usb_setup_packet_t), transfer->num_bytes - sizeof(usb_setup_packet_t),
                                   ((data_stg_in) ? USB_DWC_HAL_XFER_DESC_FLAG_IN : 0) | USB_DWC_HAL_XFER_DESC_FLAG_HOC);
    }
    // Fill status stage (i.e., a zero length packet). If data stage is skipped, the status stage is always IN.
    usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, 2, NULL, 0,
                               ((data_stg_in && !data_stg_skip) ? 0 : USB_DWC_HAL_XFER_DESC_FLAG_IN) | USB_DWC_HAL_XFER_DESC_FLAG_HOC);
    // Update slot flags
    urb_slot->flags.ctrl.data_stg_in = data_stg_in;
    urb_slot->flags.ctrl.data_stg_skip = data_stg_skip;
    urb_slot->flags.ctrl.cur_stg = CTRL_XFER_STAGE_SETUP;
}

/**
 * @brief Fill a bulk transfer slot with transfer descriptors
 *
 * @param urb_slot Slot to fill
 * @param transfer Transfer to fill into the slot
 * @param is_in Whether the endpoint direction is IN
 * @param mps Endpoint maximum packet size
 */
static inline void USB_HOST_ISR_ATTR _slot_fill_bulk(urb_slot_t *urb_slot, usb_transfer_t *transfer, bool is_in, int mps)
{
    // Only add a zero length packet if OUT, flag is set, and transfer length is multiple of EP's MPS
    // Minor optimization: Do the mod operation last
    bool zero_len_packet = !is_in && (transfer->flags & USB_TRANSFER_FLAG_ZERO_PACK) && (transfer->num_bytes % mps == 0);
    if (is_in) {
        usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, 0, transfer->data_buffer, transfer->num_bytes,
                                   USB_DWC_HAL_XFER_DESC_FLAG_IN | USB_DWC_HAL_XFER_DESC_FLAG_HOC);
    } else { // OUT
        if (zero_len_packet) {
            // Adding a zero length packet, so two descriptors are used.
            usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, 0, transfer->data_buffer, transfer->num_bytes, 0);
            usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, 1, NULL, 0, USB_DWC_HAL_XFER_DESC_FLAG_HOC);
        } else {
            // Zero length packet not required. One descriptor is enough
            usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, 0, transfer->data_buffer, transfer->num_bytes, USB_DWC_HAL_XFER_DESC_FLAG_HOC);
        }
    }
    // Update slot flags
    urb_slot->flags.bulk.zero_len_packet = zero_len_packet;
}

/**
 * @brief Fill an interrupt transfer slot with transfer descriptors
 *
 * @param urb_slot Slot to fill
 * @param transfer Transfer to fill into the slot
 * @param is_in Whether the endpoint direction is IN
 * @param mps Endpoint maximum packet size
 */
static inline void USB_HOST_ISR_ATTR _slot_fill_intr(urb_slot_t *urb_slot, usb_transfer_t *transfer, bool is_in, int mps)
{
    int num_qtds;
    int mod_mps = transfer->num_bytes % mps;
    // Only add a zero length packet if OUT, flag is set, and transfer length is multiple of EP's MPS
    bool zero_len_packet = !is_in && (transfer->flags & USB_TRANSFER_FLAG_ZERO_PACK) && (mod_mps == 0);
    if (is_in) {
        assert(mod_mps == 0);  // IN transfers MUST be integer multiple of MPS
        num_qtds = transfer->num_bytes / mps;   // Can just floor divide as it's already multiple of MPS
    } else {
        num_qtds = transfer->num_bytes / mps;   // Floor division to get the number of MPS sized packets
        if (mod_mps > 0) {
            num_qtds++; // Add a short packet for the remainder
        }
    }
    assert(((zero_len_packet) ? num_qtds + 1 : num_qtds) <= XFER_LIST_LEN_INTR); // Check that the number of QTDs doesn't exceed the QTD list's length

    uint32_t xfer_desc_flags = (is_in) ? USB_DWC_HAL_XFER_DESC_FLAG_IN : 0;
    int bytes_filled = 0;
    // Fill all but last QTD
    for (int i = 0; i < num_qtds - 1; i++) {
        usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, i, &transfer->data_buffer[bytes_filled], mps, xfer_desc_flags);
        bytes_filled += mps;
    }
    // Fill last QTD and zero length packet
    if (zero_len_packet) {
        // Fill in last data packet without HOC flag
        usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, num_qtds - 1, &transfer->data_buffer[bytes_filled], transfer->num_bytes - bytes_filled,
                                   xfer_desc_flags);
        // HOC flag goes to zero length packet instead
        usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, num_qtds, NULL, 0, USB_DWC_HAL_XFER_DESC_FLAG_HOC);
    } else {
        // Zero length packet not required. Fill in last QTD with HOC flag
        usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, num_qtds - 1, &transfer->data_buffer[bytes_filled], transfer->num_bytes - bytes_filled,
                                   xfer_desc_flags | USB_DWC_HAL_XFER_DESC_FLAG_HOC);
    }

    // Update slot members and flags
    urb_slot->flags.intr.num_qtds = num_qtds;
    urb_slot->flags.intr.zero_len_packet = zero_len_packet;
}

/**
 * @brief Fill an isochronous transfer slot with transfer descriptors
 *
 * @param urb_slot Slot to fill
 * @param transfer Transfer to fill into the slot
 * @param is_in Whether the endpoint direction is IN
 * @param mps Endpoint maximum packet size
 * @param interval Endpoint polling interval
 * @param start_idx Index of the first descriptor in the list
 */
static inline void IRAM_ATTR _slot_fill_isoc(urb_slot_t *urb_slot, usb_transfer_t *transfer, bool is_in, int mps, int interval, int start_idx)
{
    assert(interval > 0);
    assert(__builtin_popcount(interval) == 1); // Isochronous interval must be power of 2 according to USB2.0 specification
    int total_num_desc = transfer->num_isoc_packets * interval;
    assert(total_num_desc <= XFER_LIST_LEN_ISOC - XFER_LIST_ISOC_MARGIN); // Some space in the qTD list is reserved for timing margin
    int desc_idx = start_idx;
    int bytes_filled = 0;
    // Zeroize the whole QTD, so we can focus only on the active descriptors
    memset(urb_slot->xfer_desc_list, 0, XFER_LIST_LEN_ISOC * sizeof(usb_dwc_ll_dma_qtd_t));
    for (int pkt_idx = 0; pkt_idx < transfer->num_isoc_packets; pkt_idx++) {
        int xfer_len = transfer->isoc_packet_desc[pkt_idx].num_bytes;
        uint32_t flags = (is_in) ? USB_DWC_HAL_XFER_DESC_FLAG_IN : 0;
        if (pkt_idx == transfer->num_isoc_packets - 1) {
            // Last packet, set the the HOC flag
            flags |= USB_DWC_HAL_XFER_DESC_FLAG_HOC;
        }
        usb_dwc_hal_xfer_desc_fill(urb_slot->xfer_desc_list, desc_idx, &transfer->data_buffer[bytes_filled], xfer_len, flags);
        bytes_filled += xfer_len;
        desc_idx += interval;
        desc_idx %= XFER_LIST_LEN_ISOC;
    }
    // Update slot members and flags
    urb_slot->flags.isoc.num_qtds = total_num_desc;
    urb_slot->flags.isoc.interval = interval;
    urb_slot->flags.isoc.start_idx = start_idx;
    urb_slot->flags.isoc.next_start_idx = desc_idx;
}
#else // DWC_DMA_MODE_DESC

/**
 * @brief Fill a control transfer slot with stage flags for buffer DMA mode
 *
 * @param urb_slot Slot to fill
 * @param transfer Transfer to fill into the slot
 */
static inline void _slot_fill_ctrl(urb_slot_t *urb_slot, usb_transfer_t *transfer)
{
    // Get information about the control transfer by analyzing the setup packet (the first 8 bytes of the URB's data)
    usb_setup_packet_t *setup_pkt = (usb_setup_packet_t *)transfer->data_buffer;
    const bool data_stg_in = (setup_pkt->bmRequestType & USB_BM_REQUEST_TYPE_DIR_IN);
    const bool data_stg_skip = (setup_pkt->wLength == 0);
    // Update slot flags
    urb_slot->flags.ctrl.data_stg_in = data_stg_in;
    urb_slot->flags.ctrl.data_stg_skip = data_stg_skip;
    urb_slot->flags.ctrl.cur_stg = CTRL_XFER_STAGE_SETUP;
    urb_slot->flags.ctrl.data_stg_actual_bytes = 0;
}

/**
 * @brief Fill a bulk transfer slot with flags for buffer DMA mode
 *
 * @param urb_slot Slot to fill
 * @param transfer Transfer to fill into the slot
 * @param is_in Whether the endpoint direction is IN
 * @param mps Endpoint maximum packet size
 */
static inline void _slot_fill_bulk(urb_slot_t *urb_slot, usb_transfer_t *transfer, bool is_in, int mps)
{
    // A ZLP is only appended for OUT transfers where the flag is set and the transfer size is a non-zero MPS multiple
    const bool zero_len_packet = !is_in
                                 && (transfer->flags & USB_TRANSFER_FLAG_ZERO_PACK)
                                 && transfer->num_bytes > 0
                                 && (transfer->num_bytes % mps == 0);
    urb_slot->flags.bulk.zero_len_packet = zero_len_packet;
    urb_slot->flags.bulk.cur_stg = BULK_XFER_STAGE_DATA;
    urb_slot->flags.bulk.actual_bytes = 0;
}

/**
 * @brief Fill an interrupt transfer slot with transfer descriptors for buffer DMA mode
 *
 * Unlike Scatter/Gather DMA (where the whole multi-packet transfer is described by a qTD list and executed by hardware),
 * Buffer DMA periodic channels get one transaction attempt per (micro)frame (DWC_otg programming guide §5.2, §3.5).
 * A multi-packet interrupt transfer is driven one MPS-sized packet at a time, across multiple (micro)frame activations,
 * each scheduled by the SOF interrupt: _sw_frame_list_scheduler().

 * Set the slot's static flags, the packet-by-packet state (cur_pkt_len/actual_bytes/done) is driven at execution time.
 *
 * @param urb_slot Slot to fill
 * @param transfer Transfer to fill into the slot
 * @param is_in Whether the endpoint direction is IN
 * @param mps Endpoint maximum packet size
 */
static inline void _slot_fill_intr(urb_slot_t *urb_slot, usb_transfer_t *transfer, bool is_in, int mps)
{
    // A ZLP is only appended for OUT transfers where the flag is set and the transfer size is a non-zero MPS multiple
    const bool zero_len_packet = !is_in
                                 && (transfer->flags & USB_TRANSFER_FLAG_ZERO_PACK)
                                 && transfer->num_bytes > 0
                                 && (transfer->num_bytes % mps == 0);
    urb_slot->flags.intr.zero_len_packet = zero_len_packet;
    urb_slot->flags.intr.done = 0;
    urb_slot->flags.intr.cur_pkt_len = 0;
    urb_slot->flags.intr.actual_bytes = 0;
}

/**
 * @brief Fill an isochronous transfer slot with transfer descriptors for buffer DMA mode
 *
 * @param urb_slot Slot to fill
 * @param transfer Transfer to fill into the slot
 * @param is_in Whether the endpoint direction is IN
 * @param mps Endpoint maximum packet size
 * @param interval Endpoint polling interval
 * @param start_idx Index of the first descriptor in the list
 */
static inline void IRAM_ATTR _slot_fill_isoc(urb_slot_t *urb_slot, usb_transfer_t *transfer, bool is_in, int mps, int interval, int start_idx) {}
#endif // DWC_DMA_MODE_DESC

static void IRAM_ATTR _slot_fill(pipe_t *pipe)
{
    // Get an URB from the pending tailq
    urb_t *urb = TAILQ_FIRST(&pipe->pending_urb_tailq);
    assert(pipe->num_urb_pending > 0 && urb != NULL);
    TAILQ_REMOVE(&pipe->pending_urb_tailq, urb, tailq_entry);
    pipe->num_urb_pending--;

    // Select the inactive slot
    assert(pipe->urb_slot_ring.num_to_exec <= NUM_XFER_SLOTS);
    urb_slot_t *urb_slot_to_fill = pipe->urb_slots[pipe->urb_slot_ring.wr_idx];
    urb_slot_to_fill->status_flags.val = 0;   // Clear the slot's status flags
    assert(urb_slot_to_fill->urb == NULL);
    // Get EP direction an EP MPS
    const bool is_in = pipe->ep_char.bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
    const int mps = pipe->ep_char.mps;
    usb_transfer_t *transfer = &urb->transfer;
    switch (pipe->ep_char.type) {
    case USB_DWC_XFER_TYPE_CTRL: {
        _slot_fill_ctrl(urb_slot_to_fill, transfer);
        break;
    }
    case USB_DWC_XFER_TYPE_ISOCHRONOUS: {
        uint16_t start_idx;
        // Interval in frames (FS) or microframes (HS). But it does not matter here, as each QTD represents one transaction in a frame or microframe
        unsigned int interval = pipe->ep_char.periodic.interval;
        if (interval > XFER_LIST_LEN_ISOC) {
            // Each QTD in the list corresponds to one frame/microframe. Interval > Descriptor_list does not make sense here.
            interval = XFER_LIST_LEN_ISOC;
        }
        if (pipe->urb_slot_ring.num_to_exec == 0) {
            // There are no more previously filled slots to execute. We need to calculate a new start index based on HFNUM and the pipe's schedule
            uint16_t cur_frame_num = usb_dwc_hal_port_get_cur_frame_num(pipe->port->hal);
            start_idx = cur_frame_num + 1;      // This is the next frame that the periodic scheduler will fetch
            start_idx += XFER_LIST_ISOC_MARGIN; // Start scheduling with a little delay. This will get us enough timing margin so no transfer is skipped

            // Only every (interval + offset) transfer belongs to this channel
            // Following calculation effectively rounds up to nearest (interval + offset)
            if (interval > 1) {
                uint32_t interval_offset = (start_idx - pipe->ep_char.periodic.offset) % interval; // Can be <0, interval)
                if (interval_offset > 0) {
                    start_idx += interval - interval_offset;
                }
            }
            start_idx %= XFER_LIST_LEN_ISOC;
        } else {
            // Start index is based on previously filled slot
#if DWC_DMA_MODE_DESC
            // Only to pass the build, will be refactored
            uint32_t prev_urb_slot_idx = (pipe->urb_slot_ring.wr_idx - 1) & (NUM_XFER_SLOTS - 1);
            urb_slot_t *prev_filled_urb_slot = pipe->urb_slots[prev_urb_slot_idx];
            start_idx = prev_filled_urb_slot->flags.isoc.next_start_idx;
#else // DWC_DMA_MODE_DESC
            start_idx = 0;
#endif // DWC_DMA_MODE_DESC
        }
        _slot_fill_isoc(urb_slot_to_fill, transfer, is_in, mps, (int)interval, start_idx);
        break;
    }
    case USB_DWC_XFER_TYPE_BULK: {
        _slot_fill_bulk(urb_slot_to_fill, transfer, is_in, mps);
        break;
    }
    case USB_DWC_XFER_TYPE_INTR: {
        _slot_fill_intr(urb_slot_to_fill, transfer, is_in, mps);
        break;
    }
    default: {
        abort();
        break;
    }
    }
    // Sync transfer descriptor list to memory
    CACHE_SYNC_XFER_DESCRIPTOR_LIST_C2M(urb_slot_to_fill);
    urb_slot_to_fill->urb = urb;
    urb->hcd_var = URB_HCD_STATE_INFLIGHT;
    // Update multi slot flags
    pipe->urb_slot_ring.wr_idx++;
    pipe->urb_slot_ring.num_to_fill--;
    pipe->urb_slot_ring.num_to_exec++;
}

// ------------------------------------------------- Slot exec -------------------------------------------------------

#if DWC_DMA_MODE_DESC
/**
 * @brief Start execution of a control transfer in descriptor DMA mode
 *
 * @param pipe Pipe object
 * @param urb_slot Slot to execute
 */
static inline void _slot_exec_ctrl(pipe_t *pipe, urb_slot_t *urb_slot)
{
    // Set the channel's direction to OUT and PID to 0 respectively for the setup stage
    usb_dwc_hal_chan_set_dir(pipe->chan_obj, false);   // Setup stage is always OUT
    usb_dwc_hal_chan_set_pid(pipe->chan_obj, 0);   // Setup stage always has a PID of DATA0
    urb_slot->status_flags.executing = 1;
    pipe->urb_slot_ring.is_executing = 1;
    usb_dwc_hal_chan_activate(pipe->chan_obj, urb_slot->xfer_desc_list, XFER_LIST_LEN_CTRL, CTRL_XFER_STAGE_SETUP);
}

/**
 * @brief Start execution of an isochronous transfer in descriptor DMA mode
 *
 * @param pipe Pipe object
 * @param urb_slot Slot to execute
 */
static inline void _slot_exec_isoc(pipe_t *pipe, urb_slot_t *urb_slot)
{
    urb_slot->status_flags.executing = 1;
    pipe->urb_slot_ring.is_executing = 1;
    usb_dwc_hal_chan_activate(pipe->chan_obj, urb_slot->xfer_desc_list, XFER_LIST_LEN_ISOC,
                              urb_slot->flags.isoc.start_idx);
}

/**
 * @brief Start execution of a bulk transfer in descriptor DMA mode
 *
 * @param pipe Pipe object
 * @param urb_slot Slot to execute
 */
static inline void _slot_exec_bulk(pipe_t *pipe, urb_slot_t *urb_slot)
{
    int desc_list_len = (urb_slot->flags.bulk.zero_len_packet) ? XFER_LIST_LEN_BULK : 1;
    urb_slot->status_flags.executing = 1;
    pipe->urb_slot_ring.is_executing = 1;
    usb_dwc_hal_chan_activate(pipe->chan_obj, urb_slot->xfer_desc_list, desc_list_len, 0);
}

/**
 * @brief Start execution of an interrupt transfer in descriptor DMA mode
 *
 * @param pipe Pipe object
 * @param urb_slot Slot to execute
 */
static inline void _slot_exec_intr(pipe_t *pipe, urb_slot_t *urb_slot)
{
    int desc_list_len = (urb_slot->flags.intr.zero_len_packet) ? urb_slot->flags.intr.num_qtds + 1 : urb_slot->flags.intr.num_qtds;
    urb_slot->status_flags.executing = 1;
    pipe->urb_slot_ring.is_executing = 1;
    usb_dwc_hal_chan_activate(pipe->chan_obj, urb_slot->xfer_desc_list, desc_list_len, 0);
}

#else // DWC_DMA_MODE_DESC

/**
 * @brief Activate a control transfer stage in buffer DMA mode
 *
 * @note (databook §5.4.41 HCTSIZi.XferSize; programming guide §3.4 step 5):
 * @note For data stage IN: DWC2 Buffer DMA requirement The programmed transfer size must be a multiple of the endpoint's MPS.
 *
 * @param pipe Pipe object
 * @param urb_slot URB Slot being executed
 * @param stage Control transfer stage
 */
static inline void _slot_exec_ctrl_stage(pipe_t *pipe, urb_slot_t *urb_slot, ctrl_xfer_stage_t stage)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    usb_dwc_hal_buffer_xfer_t xfer;
    int pid;
    bool is_in;

    switch (stage) {
    case CTRL_XFER_STAGE_SETUP:
        xfer.buf = transfer->data_buffer;
        xfer.len = sizeof(usb_setup_packet_t);
        pid = USB_DWC_HAL_PID_SETUP;
        is_in = false;
        break;
    case CTRL_XFER_STAGE_DATA:
        xfer.buf = transfer->data_buffer + sizeof(usb_setup_packet_t);
        xfer.len = transfer->num_bytes - (int)sizeof(usb_setup_packet_t);
        pid = USB_DWC_HAL_PID_DATA1;
        is_in = urb_slot->flags.ctrl.data_stg_in;
        if (is_in) {
            xfer.len = buffer_in_xfer_len(xfer.len, pipe->ep_char.mps);
        }
        break;
    case CTRL_XFER_STAGE_STATUS:
        xfer.buf = transfer->data_buffer;   // dummy data buffer address (A valid DMA address is always required to be programmed); even if no data is transferred in this stage
        pid = USB_DWC_HAL_PID_DATA1;
        is_in = urb_slot->flags.ctrl.data_stg_skip ? true : !urb_slot->flags.ctrl.data_stg_in;
        // A zero-length IN transfer is programmed as XferSize = MPS, PktCnt = 1 (DWC_otg programming
        // guide section 3.4, step 5 requires n > 0). Safe with the dummy buffer: the core only writes
        // received data, and a compliant device terminates the status stage with a zero-length packet.
        xfer.len = is_in ? pipe->ep_char.mps : 0;
        break;
    default:
        assert(false);
        break;
    }

    pipe->xact_err_cnt = 0;     // A new transfer stage starts with a reset error count
    usb_dwc_hal_chan_set_pid(pipe->chan_obj, pid);  // Each control transfer stage has a fixed starting PID
    usb_dwc_hal_chan_set_dir(pipe->chan_obj, is_in);
    usb_dwc_hal_chan_activate_buffer(pipe->port->hal, pipe->chan_obj, &xfer);
}

/**
 * @brief Start execution of a control transfer in buffer DMA mode
 *
 * @param pipe Pipe object
 * @param urb_slot Slot to execute
 */
static inline void _slot_exec_ctrl(pipe_t *pipe, urb_slot_t *urb_slot)
{
    urb_slot->status_flags.executing = 1;
    pipe->urb_slot_ring.is_executing = 1;
    // Split transaction phases are re-armed by the SOF-driven scheduler, so a split pipe must keep the SOF
    // interrupt enabled while it has an in-flight slot, same as an INTR pipe
    if (pipe_is_split(pipe)) {
        _port_intr_pipe_record(pipe->port, true);
    }
    _slot_exec_ctrl_stage(pipe, urb_slot, CTRL_XFER_STAGE_SETUP);
}

/**
 * @brief Start execution of an isochronous transfer in buffer DMA mode
 *
 * @param pipe Pipe object
 * @param urb_slot Slot to execute
 */
static inline void _slot_exec_isoc(pipe_t *pipe, urb_slot_t *urb_slot) {}

/**
 * @brief Start execution of a bulk transfer in buffer DMA mode
 *
 * Programs the channel with the full data buffer. The hardware handles all MPS-sized packets
 * in a single activation, including PID toggling and NAK/NYET retries.
 *
 * @note (databook §5.4.41 HCTSIZi.XferSize; programming guide §3.4 step 5):
 * @note For data stage IN: DWC2 Buffer DMA requirement The programmed transfer size must be a multiple of the endpoint's MPS.
 *
 * @param pipe Pipe object
 * @param urb_slot Slot to execute
 */
static inline void _slot_exec_bulk(pipe_t *pipe, urb_slot_t *urb_slot)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    const bool is_in = pipe->ep_char.bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
    int len = transfer->num_bytes;
    if (is_in) {
        len = buffer_in_xfer_len(len, pipe->ep_char.mps);
    }

    // The data toggle PID is maintained by the DWC core (DATA0 from channel allocation, advanced after each
    // successfully transferred packet); channel activation preserves it.
    const usb_dwc_hal_buffer_xfer_t xfer = {
        .buf = transfer->data_buffer,
        .len = len,
    };
    urb_slot->status_flags.executing = 1;
    pipe->urb_slot_ring.is_executing = 1;
    pipe->xact_err_cnt = 0;
    // Split transaction phases are re-armed by the SOF-driven scheduler, so a split pipe must keep the SOF
    // interrupt enabled while it has an in-flight slot, same as an INTR pipe
    if (pipe_is_split(pipe)) {
        _port_intr_pipe_record(pipe->port, true);
    }
    usb_dwc_hal_chan_set_dir(pipe->chan_obj, is_in);
    usb_dwc_hal_chan_activate_buffer(pipe->port->hal, pipe->chan_obj, &xfer);
}

/**
 * @brief Start execution of an interrupt transfer in buffer DMA mode
 *
 * Unlike bulk/control, this does not touch the hardware channel directly. Every (micro)frame activation is performed
 * by the SOF-driven scheduler: _sw_frame_list_scheduler() once due. This function only establishes the schedule:
 * the URB's first packet is due at last_service_tick + interval, keeping bInterval across URB boundaries (the
 * Scatter/Gather frame list schedules the channel, not the URB), with the wait capped at one interval: a fresh
 * or long-idle pipe (never serviced, or the SOF tick stopped while no INTR transfer was in flight) still gets
 * its first packet within one bInterval. Marks the slot as executing, enabling the SOF interrupt if this is
 * the pipe's first in-flight transfer.
 *
 * @param pipe Pipe object
 * @param urb_slot Slot to execute
 */
static inline void _slot_exec_intr(pipe_t *pipe, urb_slot_t *urb_slot)
{
    urb_slot->status_flags.executing = 1;
    pipe->urb_slot_ring.is_executing = 1;
    pipe->xact_err_cnt = 0;
    // Keep the bInterval deadline across URB boundaries. A genuine deadline is never more than one interval
    // ahead (last_service_tick is at most one frame in the future when set at arm time), so a larger wait means
    // it is stale: a never-serviced pipe's zero after sof_tick passed 2^31, or a leftover from a stopped SOF tick.
    const uint32_t soonest = pipe->port->sof_tick + 1;          // Earliest service: the next (micro)frame
    const uint32_t interval = pipe->ep_char.periodic.interval;  // bInterval in (micro)frames
    // Signed distance of the ideal deadline from the earliest slot (wraparound-safe delta)
    int32_t wait = (int32_t)(pipe->last_service_tick + interval - soonest);
    if (wait > (int32_t)interval) {                     // Stale deadline...
        wait = (int32_t)interval;                       // ...cap at one bInterval
    } else if (wait < 0) {                              // Deadline already passed...
        wait = 0;                                       // ...serve at the next frame
    }
    // Never before the next frame, never more than one bInterval out
    pipe->next_due_tick = soonest + (uint32_t)wait;
    _port_intr_pipe_record(pipe->port, true);
    ESP_EARLY_LOGD(HCD_DWC_TAG, "buf exec (intr): ep=0x%02x urb=%p next_due_tick=%" PRIu32,
                   pipe->ep_char.bEndpointAddress, urb_slot->urb, pipe->next_due_tick);
}

#endif // DWC_DMA_MODE_DESC

static void IRAM_ATTR _slot_exec(pipe_t *pipe)
{
    assert(pipe->urb_slot_ring.rd_idx != pipe->urb_slot_ring.wr_idx || pipe->urb_slot_ring.num_to_exec > 0);
    urb_slot_t *urb_slot_to_exec = pipe->urb_slots[pipe->urb_slot_ring.rd_idx];
    assert(urb_slot_to_exec->urb != NULL);

    switch (pipe->ep_char.type) {
    case USB_DWC_XFER_TYPE_CTRL: {
        _slot_exec_ctrl(pipe, urb_slot_to_exec);
        break;
    }
    case USB_DWC_XFER_TYPE_ISOCHRONOUS: {
        _slot_exec_isoc(pipe, urb_slot_to_exec);
        break;
    }
    case USB_DWC_XFER_TYPE_BULK: {
        _slot_exec_bulk(pipe, urb_slot_to_exec);
        break;
    }
    case USB_DWC_XFER_TYPE_INTR: {
        _slot_exec_intr(pipe, urb_slot_to_exec);
        break;
    }
    default: {
        abort();
        break;
    }
    }
}

// ------------------------------------------------- Slot exec continue ----------------------------------------------

/**
 * @brief Determine the next stage of an in-flight control transfer
 *
 * @note The staging logic is identical for both DMA modes.
 *
 * @param urb_slot Slot being executed
 * @return Next control transfer stage
 */
static inline ctrl_xfer_stage_t _slot_exec_cont_ctrl_next_stage(urb_slot_t *urb_slot)
{
    assert(urb_slot->flags.ctrl.cur_stg != CTRL_XFER_STAGE_STATUS);
    if (urb_slot->flags.ctrl.cur_stg == CTRL_XFER_STAGE_SETUP) {
        // Just finished setup stage. Skip straight to status stage if there is no data stage, otherwise go to data stage
        return urb_slot->flags.ctrl.data_stg_skip ? CTRL_XFER_STAGE_STATUS : CTRL_XFER_STAGE_DATA;
    }
    // cur_stg == CTRL_XFER_STAGE_DATA. Just finished data stage. Go to status stage
    return CTRL_XFER_STAGE_STATUS;
}

#if DWC_DMA_MODE_DESC
/**
 * @brief Continue a control transfer in descriptor DMA mode
 *
 * @param pipe Pipe object
 * @param usb_slot Slot being executed
 */
static inline void _slot_exec_cont_ctrl(pipe_t *pipe, urb_slot_t *urb_slot)
{
    const ctrl_xfer_stage_t next_stage = _slot_exec_cont_ctrl_next_stage(urb_slot);
    bool next_dir_is_in;
    switch (next_stage) {
    case CTRL_XFER_STAGE_DATA:
        next_dir_is_in = urb_slot->flags.ctrl.data_stg_in;
        break;
    case CTRL_XFER_STAGE_STATUS:
        if (urb_slot->flags.ctrl.data_stg_skip) {
            // With no data stage, status stage must be IN
            next_dir_is_in = true;
        } else {
            // Status stage is always the opposite direction of data stage
            next_dir_is_in = !urb_slot->flags.ctrl.data_stg_in;
        }
        break;
    default:
        assert(false);
        return;
    }
    // Continue the control transfer
    usb_dwc_hal_chan_set_dir(pipe->chan_obj, next_dir_is_in);
    usb_dwc_hal_chan_set_pid(pipe->chan_obj, 1); // Data and status stages always use DATA1
    usb_dwc_hal_chan_activate(pipe->chan_obj, urb_slot->xfer_desc_list, XFER_LIST_LEN_CTRL, next_stage);
    ESP_EARLY_LOGD(HCD_DWC_TAG, "buf cont: ep=0x%02x buf=%p urb=%p cur_stg=%u next_stg=%u",
                   pipe->ep_char.bEndpointAddress, urb_slot, urb_slot->urb,
                   (unsigned)urb_slot->flags.ctrl.cur_stg, (unsigned)next_stage);
    urb_slot->flags.ctrl.cur_stg = next_stage;
}
#else // DWC_DMA_MODE_DESC
/**
 * @brief Continue a control transfer in buffer DMA mode
 *
 * @param pipe Pipe object
 * @param urb_slot Slot being executed
 */
static inline void _slot_exec_cont_ctrl(pipe_t *pipe, urb_slot_t *urb_slot)
{
    const ctrl_xfer_stage_t next_stage = _slot_exec_cont_ctrl_next_stage(urb_slot);
    if (urb_slot->flags.ctrl.cur_stg == CTRL_XFER_STAGE_DATA) {  // Just finished data stage
        if (!urb_slot->flags.ctrl.data_stg_skip && urb_slot->flags.ctrl.data_stg_in) {
            // IN data stage: read the number of bytes received from the channel
            int actual;
            usb_dwc_hal_chan_get_buffer_result(pipe->chan_obj, &actual);
            urb_slot->flags.ctrl.data_stg_actual_bytes = actual;
        } else if (!urb_slot->flags.ctrl.data_stg_skip) {
            // OUT data stage: all requested bytes were transmitted
            urb_slot->flags.ctrl.data_stg_actual_bytes = urb_slot->urb->transfer.num_bytes - (int)sizeof(usb_setup_packet_t);
        }
    }
    // Activate the next control stage
    _slot_exec_ctrl_stage(pipe, urb_slot, next_stage);
    ESP_EARLY_LOGD(HCD_DWC_TAG, "buf cont: ep=0x%02x buf=%p urb=%p cur_stg=%u next_stg=%u",
                   pipe->ep_char.bEndpointAddress, urb_slot, urb_slot->urb,
                   (unsigned)urb_slot->flags.ctrl.cur_stg, (unsigned)next_stage);
    urb_slot->flags.ctrl.cur_stg = next_stage;
}

/**
 * @brief Continue a bulk transfer in buffer DMA mode
 *
 * The main data stage has completed; activate the trailing zero length packet.
 * @note This function performs ZLP for BULK OUT
 *
 * @param pipe Pipe object
 * @param urb_slot Slot being executed
 */
static inline void _slot_exec_cont_bulk(pipe_t *pipe, urb_slot_t *urb_slot)
{
    assert(urb_slot->flags.bulk.zero_len_packet);
    assert(urb_slot->flags.bulk.cur_stg == BULK_XFER_STAGE_DATA);
    // Save the actual bytes from the main data transfer before the next activation overwrites HCTSIZ
    urb_slot->flags.bulk.actual_bytes = urb_slot->urb->transfer.num_bytes;
    // Advance to the ZLP stage so _slot_check_done() returns true once the ZLP completes
    urb_slot->flags.bulk.cur_stg = BULK_XFER_STAGE_ZLP;
    // Activate the ZLP; the core-maintained PID (advanced past the completed main transfer) is preserved
    usb_dwc_hal_buffer_xfer_t xfer = {
        .buf = urb_slot->urb->transfer.data_buffer,     // HW requires a valid DMA address even for len=0
        .len = 0,                                       // OUT transfers are allowed to be 0, HAL will transfer this to one packet
    };
    pipe->xact_err_cnt = 0;
    // We don't need to set the channel direction now, as we are continuing with the bulk transfer's
    // which has already set the direction to OUT
    usb_dwc_hal_chan_activate_buffer(pipe->port->hal, pipe->chan_obj, &xfer);
    ESP_EARLY_LOGD(HCD_DWC_TAG, "buf cont (bulk ZLP): ep=0x%02x buf=%p urb=%p",
                   pipe->ep_char.bEndpointAddress, urb_slot, urb_slot->urb);
}

/**
 * @brief Continue an interrupt transfer in buffer DMA mode
 *
 * The packet that was just attempted succeeded (XferCompl) but the transfer is not yet fully done: _slot_check_done_intr(),
 * Unlike bulk/control, the next (micro)frame activation is not started here, the next packet must wait for the EP's
 * next scheduled (micro)frame. This just advances the schedule; _sw_frame_list_scheduler() performs the actual activation once due.
 *
 * @param pipe Pipe object
 * @param urb_slot Slot being executed
 */
static inline void _slot_exec_cont_intr(pipe_t *pipe, urb_slot_t *urb_slot)
{
    assert(!urb_slot->flags.intr.done);
    pipe->xact_err_cnt = 0;    // A successful packet resets the error streak
    pipe->next_due_tick = pipe->last_service_tick + pipe->ep_char.periodic.interval;

    // For bInterval 1, the next service is the following (micro)frame, so pre-arm it now to preserve cadence.
    if ((int32_t)((pipe->port->sof_tick + 1) - pipe->next_due_tick) >= 0) {
        _slot_arm_intr(pipe, urb_slot);
    }
    ESP_EARLY_LOGD(HCD_DWC_TAG, "buf cont (intr): ep=0x%02x urb=%p actual=%u next_due_tick=%" PRIu32,
                   pipe->ep_char.bEndpointAddress, urb_slot->urb, (unsigned)urb_slot->flags.intr.actual_bytes, pipe->next_due_tick);
}

#endif // DWC_DMA_MODE_DESC

static void USB_HOST_ISR_ATTR _slot_exec_cont(pipe_t *pipe)
{
    urb_slot_t *slot_inflight = pipe->urb_slots[pipe->urb_slot_ring.rd_idx];
    assert(slot_inflight->urb != NULL);

    switch (pipe->ep_char.type) {
    case USB_DWC_XFER_TYPE_CTRL: {
        _slot_exec_cont_ctrl(pipe, slot_inflight);
        break;
    }
#if DWC_DMA_MODE_BUFFER
    case USB_DWC_XFER_TYPE_BULK: {
        _slot_exec_cont_bulk(pipe, slot_inflight);
        break;
    }
    case USB_DWC_XFER_TYPE_INTR: {
        _slot_exec_cont_intr(pipe, slot_inflight);
        break;
    }
#endif // DWC_DMA_MODE_BUFFER
    default: {
        // Only control (both DMA modes), bulk (buffer DMA mode), and interrupt (buffer DMA mode)
        // transfers are executed as multiple activations
        abort();
        break;
    }
    }
}

// -------------------------------------------------- Slot check done --------------------------------------------------

/**
 * @brief Check if a control transfer slot has completed execution
 * @note The logic is identical for both DMA modes.
 *
 * @param pipe Pipe object
 * @return true Slot complete
 * @return false Slot not complete
 */
static inline bool _slot_check_done_ctrl(pipe_t *pipe)
{
    // The HW can't handle two transactions with preamble in one frame.
    // TODO: IDF-12986
    if (pipe->ep_char.ls_via_fs_hub && !pipe_is_split(pipe)) {
        esp_rom_delay_us(1000);
    }
    urb_slot_t *slot_inflight = pipe->urb_slots[pipe->urb_slot_ring.rd_idx];
    // cur_stg is set to status when the status stage is started
    return (slot_inflight->flags.ctrl.cur_stg == CTRL_XFER_STAGE_STATUS);
}

#if DWC_DMA_MODE_BUFFER

/**
 * @brief Check if a bulk transfer slot has completed execution in buffer DMA mode
 *
 * @param pipe Pipe object
 * @return true Slot complete
 * @return false Slot not complete
 */
static inline bool _slot_check_done_bulk(pipe_t *pipe)
{
    urb_slot_t *slot_inflight = pipe->urb_slots[pipe->urb_slot_ring.rd_idx];
    // A bulk OUT slot that requires a ZLP has an extra stage after the data stage.
    // The slot is complete once its last required stage has been executed.
    const bulk_xfer_stage_t last_stg = slot_inflight->flags.bulk.zero_len_packet ? BULK_XFER_STAGE_ZLP : BULK_XFER_STAGE_DATA;
    return (slot_inflight->flags.bulk.cur_stg == last_stg);
}

/**
 * @brief Check if an interrupt transfer slot has completed execution in buffer DMA mode
 *
 * A periodic channel attempts one packet per activation (programming guide §5.2), so this is called after every successful
 * (micro)frame activation (CPLT). It merges the just-completed packet's result into flags.intr.actual_bytes and determines
 * whether the overall transfer is now done:
 * - IN: done once a short packet is received (the endpoint has no more data) or the buffer is full.
 * - OUT: done once all requested bytes have been sent and, if USB_TRANSFER_FLAG_ZERO_PACK requires a ZLP, once that
          packet has also been sent (flags.intr.cur_pkt_len == 0).
 *
 * @param pipe Pipe object
 * @return true Slot complete
 * @return false Slot not complete; the next packet to attempt is now in flags.intr.cur_pkt_len/actual_bytes
 */
static inline bool _slot_check_done_intr(pipe_t *pipe)
{
    urb_slot_t *slot = pipe->urb_slots[pipe->urb_slot_ring.rd_idx];
    usb_transfer_t *transfer = &slot->urb->transfer;
    const bool is_in = pipe->ep_char.bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
    const int pkt_len = (int)slot->flags.intr.cur_pkt_len;

    if (pkt_len == 0) {
        // The packet that just completed was the OUT ZLP (never issued for IN)
        slot->flags.intr.done = 1;
    } else if (is_in) {
        int actual;
        usb_dwc_hal_chan_get_buffer_result(pipe->chan_obj, &actual);
        /*
         * Defensive clamp: when pkt_len < mps (the final, short chunk of the requested buffer), usb_dwc_hal_chan_activate_buffer()
         * still reserves a full DWORD-aligned MPS of DMA destination space (required for IN activation), so a misbehaving
         * EP that sends more than pkt_len bytes could otherwise be recorded as exceeding the URB's requested length.
         * This has no effect when pkt_len == mps, since a single packet can never carry more than MPS bytes.
         */
        if (actual > pkt_len) {
            actual = pkt_len;
        }
        slot->flags.intr.actual_bytes += actual;
        if (actual < pkt_len || (int)slot->flags.intr.actual_bytes >= transfer->num_bytes) {
            slot->flags.intr.done = 1;    // Short packet, or the requested buffer is now full
        }
    } else {
        // OUT: XferCompl means the packet was sent in full
        slot->flags.intr.actual_bytes += pkt_len;
        if ((int)slot->flags.intr.actual_bytes >= transfer->num_bytes && !slot->flags.intr.zero_len_packet) {
            slot->flags.intr.done = 1;
        }
        // else: either more main data remains, or a trailing ZLP is still due (handled on the next activation)
    }
    return slot->flags.intr.done;
}
#endif // DWC_DMA_MODE_BUFFER

static inline bool _slot_check_done(pipe_t *pipe)
{
    switch (pipe->ep_char.type) {
    case USB_DWC_XFER_TYPE_CTRL:
        return _slot_check_done_ctrl(pipe);
#if DWC_DMA_MODE_BUFFER
    // In SG DMA the whole transfer (including any ZLP) runs to completion in a single channel activation
    // We are checking whether the slot has finalized only for Buffer DMA
    case USB_DWC_XFER_TYPE_BULK:
        return _slot_check_done_bulk(pipe);
    case USB_DWC_XFER_TYPE_INTR:
        return _slot_check_done_intr(pipe);
#endif // DWC_DMA_MODE_BUFFER
    default:
        // Scatter/Gather DMA interrupt and isochronous transfers (and, for now, Buffer DMA isochronous)
        // run to completion in a single channel activation
        return true;
    }
}

// ------------------------------------------------- Slot can continue -------------------------------------------------

static inline bool _slot_can_cont(pipe_t *pipe)
{
#if DWC_DMA_MODE_BUFFER
    switch (pipe->ep_char.type) {
    case USB_DWC_XFER_TYPE_INTR:
        // _slot_check_done_intr() has already folded the completed packet's result into actual_bytes so the next activation's
        // address (data_buffer + actual_bytes) is final and can be checked for the HAL's DWORD alignment requirement.
        const urb_slot_t *slot_inflight = pipe->urb_slots[pipe->urb_slot_ring.rd_idx];
        const uint8_t *next_buf = slot_inflight->urb->transfer.data_buffer + slot_inflight->flags.intr.actual_bytes;
        return ((uintptr_t)next_buf & 0x3) == 0;
    default:
        return true;
    }

#endif // DWC_DMA_MODE_BUFFER
    // All other transfer types run their continuations on aligned addresses (or in a single activation)
    return true;
}

// ------------------------------------------------ Slot verify results ------------------------------------------------


#if DWC_DMA_MODE_DESC
static inline hcd_pipe_event_t _slot_verify_result(pipe_t *pipe)
{
    return HCD_PIPE_EVENT_NONE;     // The core reports protocol errors via channel interrupts and qTD status
}
#else // DWC_DMA_MODE_DESC

/**
 * @brief Verify the result of a completed control transfer in buffer DMA mode
 *
 * @param pipe Pipe object
 * @return HCD_PIPE_EVENT_ERROR_OVERFLOW if the IN data stage returned more data than was requested,
           HCD_PIPE_EVENT_NONE otherwise
 */
static inline hcd_pipe_event_t _slot_verify_result_ctrl(pipe_t *pipe)
{
    urb_slot_t *slot_inflight = pipe->urb_slots[pipe->urb_slot_ring.rd_idx];
    // Only an IN data stage can overrun. Its result was captured by _slot_exec_cont_ctrl() when that stage completed
    if (slot_inflight->flags.ctrl.data_stg_skip || !slot_inflight->flags.ctrl.data_stg_in) {
        return HCD_PIPE_EVENT_NONE;
    }
    const int data_stg_len = slot_inflight->urb->transfer.num_bytes - sizeof(usb_setup_packet_t);
    if ((int)slot_inflight->flags.ctrl.data_stg_actual_bytes > data_stg_len) {
        return HCD_PIPE_EVENT_ERROR_OVERFLOW;
    }
    return HCD_PIPE_EVENT_NONE;
}

/**
 * @brief Verify the result of a completed bulk or interrupt transfer in buffer DMA mode
 *
 * @param pipe Pipe object
 * @return HCD_PIPE_EVENT_ERROR_OVERFLOW if an IN transfer/packet returned more data than was requested,
           HCD_PIPE_EVENT_NONE otherwise
 */
static inline hcd_pipe_event_t _slot_verify_result_bulk_intr(pipe_t *pipe)
{
    // Get transfer direction from EP characteristics
    const bool is_in = pipe->ep_char.bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
    if (!is_in) {
        return HCD_PIPE_EVENT_NONE;   // OUT transfers send exactly the programmed length
    }

    // Get channel results to see how many bytes were transferred
    int actual;
    usb_dwc_hal_chan_get_buffer_result(pipe->chan_obj, &actual);
    urb_slot_t *slot_inflight = pipe->urb_slots[pipe->urb_slot_ring.rd_idx];

    // The channel's result is checked against what was requested from the activation:
    // - Bulk: the whole transfer moves in a single activation, so the channel holds the transfer's  total result
    // - Interrupt: one packet per (micro)frame activation, so the channel holds only the last armed packet's result.
    //   - An IN transfer is accepted when its length is a non-zero multiple of MPS, every activation is armed for MPS
    //     and a compliant EP cannot overrun: a packet larger than MPS already fails as a hardware packet babble error instead.
    //     The interrupt check is defensive.
    const int requested = (pipe->ep_char.type == USB_DWC_XFER_TYPE_BULK)
                          ? slot_inflight->urb->transfer.num_bytes
                          : (int)slot_inflight->flags.intr.cur_pkt_len;
    // If actual number of bytes is greater than requested (device returned more than requested),
    // return data overflow error
    if (actual > requested) {
        return HCD_PIPE_EVENT_ERROR_OVERFLOW;
    }
    return HCD_PIPE_EVENT_NONE;
}

static inline hcd_pipe_event_t _slot_verify_result(pipe_t *pipe)
{
    switch (pipe->ep_char.type) {
    case USB_DWC_XFER_TYPE_CTRL:
        return _slot_verify_result_ctrl(pipe);
    case USB_DWC_XFER_TYPE_BULK:
    case USB_DWC_XFER_TYPE_INTR:
        return _slot_verify_result_bulk_intr(pipe);
    default:
        return HCD_PIPE_EVENT_NONE;
    }
}
#endif // DWC_DMA_MODE_DESC

// ------------------------------------------------- Slot parse ------------------------------------------------------

#if DWC_DMA_MODE_DESC

/**
 * @brief Parse a completed control transfer in descriptor DMA mode
 *
 * @param urb_slot Slot to parse
 */
static inline void USB_HOST_ISR_ATTR _slot_parse_ctrl(urb_slot_t *urb_slot)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    // Update URB's actual number of bytes
    if (urb_slot->flags.ctrl.data_stg_skip)     {
        // There was no data stage. Just set the actual length to the size of the setup packet
        transfer->actual_num_bytes = sizeof(usb_setup_packet_t);
    } else {
        // Parse the data stage for the remaining length
        int rem_len;
        int desc_status;
        usb_dwc_hal_xfer_desc_parse(urb_slot->xfer_desc_list, 1, &rem_len, &desc_status);
        assert(desc_status == USB_DWC_HAL_XFER_DESC_STS_SUCCESS);
        assert(rem_len <= (transfer->num_bytes - sizeof(usb_setup_packet_t)));
        transfer->actual_num_bytes = transfer->num_bytes - rem_len;
    }
    // Update URB status
    transfer->status = USB_TRANSFER_STATUS_COMPLETED;
    // Clear the descriptor list
    memset(urb_slot->xfer_desc_list, 0, XFER_LIST_LEN_CTRL * sizeof(usb_dwc_ll_dma_qtd_t));
}

/**
 * @brief Parse a completed bulk transfer in descriptor DMA mode
 *
 * @param urb_slot Slot to parse
 */
static inline void USB_HOST_ISR_ATTR _slot_parse_bulk(urb_slot_t *urb_slot)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    // Update URB's actual number of bytes
    int rem_len;
    int desc_status;
    usb_dwc_hal_xfer_desc_parse(urb_slot->xfer_desc_list, 0, &rem_len, &desc_status);
    assert(desc_status == USB_DWC_HAL_XFER_DESC_STS_SUCCESS);
    assert(rem_len <= transfer->num_bytes);
    transfer->actual_num_bytes = transfer->num_bytes - rem_len;
    // Update URB's status
    transfer->status = USB_TRANSFER_STATUS_COMPLETED;
    // Clear the descriptor list
    memset(urb_slot->xfer_desc_list, 0, XFER_LIST_LEN_BULK * sizeof(usb_dwc_ll_dma_qtd_t));
}

/**
 * @brief Parse a completed interrupt transfer in descriptor DMA mode
 *
 * @param urb_slot Slot to parse
 * @param is_in Whether the endpoint direction is IN
 * @param mps Endpoint maximum packet size
 */
static inline void USB_HOST_ISR_ATTR _slot_parse_intr(urb_slot_t *urb_slot, bool is_in, int mps)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    int intr_stop_idx = urb_slot->status_flags.stop_idx;
    if (is_in) {
        assert(intr_stop_idx <= urb_slot->flags.intr.num_qtds);
        // stop_idx wraps to 0 when the channel went through the whole descriptor list, so the number of
        // executed QTDs is stop_idx, or num_qtds when stop_idx is 0
        const int num_exec = (intr_stop_idx > 0) ? intr_stop_idx : urb_slot->flags.intr.num_qtds;

        // A short packet closes its QTD normally, and the core attempts the next QTD. The
        // software halt is asynchronous, so later QTDs may receive full packets first. The
        // transfer terminator is the first executed QTD that did not receive a full packet.
        int short_idx = -1, rem_len = 0;
        int desc_status = USB_DWC_HAL_XFER_DESC_STS_SUCCESS;
        for (int i = 0; i < num_exec; i++) {
            usb_dwc_hal_xfer_desc_parse(urb_slot->xfer_desc_list, i, &rem_len, &desc_status);
            if (desc_status != USB_DWC_HAL_XFER_DESC_STS_SUCCESS || rem_len != 0) {
                short_idx = i;
                break;
            }
        }
        if (short_idx >= 0) {
            // Early stop on a short packet: QTDs executed after it carry the device's next data
            // and must not be counted
            assert(desc_status == USB_DWC_HAL_XFER_DESC_STS_SUCCESS);
            transfer->actual_num_bytes = (mps * short_idx) + (mps - rem_len);
        } else {
            // No short packet among the executed QTDs: all packets received full MPS
            transfer->actual_num_bytes = num_exec * mps;
        }
    } else {
        // OUT INTR transfers can only complete successfully if all packets have been transmitted. Double check
        for (int i = 0 ; i < urb_slot->flags.intr.num_qtds; i++) {
            int rem_len;
            int desc_status;
            usb_dwc_hal_xfer_desc_parse(urb_slot->xfer_desc_list, i, &rem_len, &desc_status);
            assert(rem_len == 0 && desc_status == USB_DWC_HAL_XFER_DESC_STS_SUCCESS);
        }
        transfer->actual_num_bytes = transfer->num_bytes;
    }
    // Update URB's status
    transfer->status = USB_TRANSFER_STATUS_COMPLETED;
    // Clear the descriptor list
    memset(urb_slot->xfer_desc_list, 0, XFER_LIST_LEN_INTR * sizeof(usb_dwc_ll_dma_qtd_t));
}

/**
 * @brief Parse a completed isochronous transfer in descriptor DMA mode
 *
 * @param urb_slot Slot to parse
 * @param is_in Whether the endpoint direction is IN
 */
static inline void USB_HOST_ISR_ATTR _slot_parse_isoc(urb_slot_t *urb_slot, bool is_in)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    int desc_idx = urb_slot->flags.isoc.start_idx;    // Descriptor index tracks which descriptor in the QTD list
    int total_actual_num_bytes = 0;
    for (int pkt_idx = 0; pkt_idx < transfer->num_isoc_packets; pkt_idx++) {
        // Clear the filled descriptor
        int rem_len;
        int desc_status;
        usb_dwc_hal_xfer_desc_parse(urb_slot->xfer_desc_list, desc_idx, &rem_len, &desc_status);
        usb_dwc_hal_xfer_desc_clear(urb_slot->xfer_desc_list, desc_idx);
        switch (desc_status) {
        case USB_DWC_HAL_XFER_DESC_STS_SUCCESS:
            transfer->isoc_packet_desc[pkt_idx].status = USB_TRANSFER_STATUS_COMPLETED;
            break;
        case USB_DWC_HAL_XFER_DESC_STS_NOT_EXECUTED:
            transfer->isoc_packet_desc[pkt_idx].status = USB_TRANSFER_STATUS_SKIPPED;
            break;
        case USB_DWC_HAL_XFER_DESC_STS_PKTERR:
            transfer->isoc_packet_desc[pkt_idx].status = USB_TRANSFER_STATUS_ERROR;
            break;
        case USB_DWC_HAL_XFER_DESC_STS_BUFFER_ERR:
            transfer->isoc_packet_desc[pkt_idx].status = USB_TRANSFER_STATUS_ERROR;
            break;
        default:
            assert(false);
            break;
        }

        assert(rem_len <= transfer->isoc_packet_desc[pkt_idx].num_bytes);    // Check for DMA errata
        // Update ISO packet actual length and status
        transfer->isoc_packet_desc[pkt_idx].actual_num_bytes = transfer->isoc_packet_desc[pkt_idx].num_bytes - rem_len;
        total_actual_num_bytes += transfer->isoc_packet_desc[pkt_idx].actual_num_bytes;
        // A descriptor is also allocated for unscheduled frames. We need to skip over them
        desc_idx += urb_slot->flags.isoc.interval;
        desc_idx %= XFER_LIST_LEN_ISOC;
    }
    // Write back the actual_num_bytes and statue of entire transfer
    assert(total_actual_num_bytes <= transfer->num_bytes);
    transfer->actual_num_bytes = total_actual_num_bytes;
    transfer->status = USB_TRANSFER_STATUS_COMPLETED;
}
#else // DWC_DMA_MODE_DESC

/**
 * @brief Parse a completed control transfer in buffer DMA mode
 *
 * @param urb_slot Slot to parse
 */
static inline void _slot_parse_ctrl(urb_slot_t *urb_slot)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    // Update URB's actual number of bytes
    if (urb_slot->flags.ctrl.data_stg_skip) {
        // There was no data stage. Just set the actual length to the size of the setup packet
        transfer->actual_num_bytes = sizeof(usb_setup_packet_t);
    } else {
        transfer->actual_num_bytes = sizeof(usb_setup_packet_t) + urb_slot->flags.ctrl.data_stg_actual_bytes;
    }
    // Update URB status
    transfer->status = USB_TRANSFER_STATUS_COMPLETED;
}

/**
 * @brief Parse a completed bulk transfer in buffer DMA mode
 *
 * @param urb_slot Slot to parse
 */
static inline void _slot_parse_bulk(urb_slot_t *urb_slot)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    transfer->actual_num_bytes = (int)urb_slot->flags.bulk.actual_bytes;
    transfer->status = USB_TRANSFER_STATUS_COMPLETED;
}

/**
 * @brief Parse a completed interrupt transfer in buffer DMA mode
 *
 * flags.intr.actual_bytes was already finalized by _slot_check_done_intr() for the packet that completed the transfer,
 * this only needs to copy it out to the URB.
 *
 * @param urb_slot Slot to parse
 * @param is_in Whether the endpoint direction is IN
 * @param mps Endpoint maximum packet size
 */
static inline void _slot_parse_intr(urb_slot_t *urb_slot, bool is_in, int mps)
{
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    transfer->actual_num_bytes = (int)urb_slot->flags.intr.actual_bytes;
    transfer->status = USB_TRANSFER_STATUS_COMPLETED;
}

/**
 * @brief Parse a completed isochronous transfer in buffer DMA mode
 *
 * @param urb_slot Slot to parse
 * @param is_in Whether the endpoint direction is IN
 */
static inline void _slot_parse_isoc(urb_slot_t *urb_slot, bool is_in) {}

#endif // DWC_DMA_MODE_DESC

static inline void USB_HOST_ISR_ATTR _slot_parse_error(urb_slot_t *urb_slot)
{
    // The URB had an error in one of its packet, or a port error), so we the entire URB an error.
    usb_transfer_t *transfer = &urb_slot->urb->transfer;
    transfer->actual_num_bytes = 0;
    // Update the overall status of URB. Status will depend on the pipe_event
    switch (urb_slot->status_flags.pipe_event) {
    case HCD_PIPE_EVENT_NONE:
        transfer->status = (urb_slot->status_flags.was_canceled) ? USB_TRANSFER_STATUS_CANCELED : USB_TRANSFER_STATUS_NO_DEVICE;
        break;
    case HCD_PIPE_EVENT_ERROR_XFER:
        transfer->status = USB_TRANSFER_STATUS_ERROR;
        break;
    case HCD_PIPE_EVENT_ERROR_OVERFLOW:
        transfer->status = USB_TRANSFER_STATUS_OVERFLOW;
        break;
    case HCD_PIPE_EVENT_ERROR_STALL:
        transfer->status = USB_TRANSFER_STATUS_STALL;
        break;
    default:
        // HCD_PIPE_EVENT_URB_DONE and HCD_PIPE_EVENT_ERROR_URB_NOT_AVAIL should not occur here
        abort();
        break;
    }
}

static void USB_HOST_ISR_ATTR _slot_parse(pipe_t *pipe)
{
    assert(pipe->urb_slot_ring.num_to_parse > 0);
    urb_slot_t *urb_slot_to_parse = pipe->urb_slots[pipe->urb_slot_ring.fr_idx];
    assert(urb_slot_to_parse->urb != NULL);
    // Get EP direction an EP MPS
    const bool is_in = pipe->ep_char.bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
    const int mps = pipe->ep_char.mps;

    // Sync transfer descriptor list to cache
    CACHE_SYNC_XFER_DESCRIPTOR_LIST_M2C(urb_slot_to_parse);

    // Parsing the slot will update the slot's corresponding URB
    if (urb_slot_to_parse->status_flags.pipe_event == HCD_PIPE_EVENT_URB_DONE) {
        // URB was successful
        switch (pipe->ep_char.type) {
        case USB_DWC_XFER_TYPE_CTRL: {
            _slot_parse_ctrl(urb_slot_to_parse);
            break;
        }
        case USB_DWC_XFER_TYPE_ISOCHRONOUS: {
            _slot_parse_isoc(urb_slot_to_parse, is_in);
            break;
        }
        case USB_DWC_XFER_TYPE_BULK: {
            _slot_parse_bulk(urb_slot_to_parse);
            break;
        }
        case USB_DWC_XFER_TYPE_INTR: {
            _slot_parse_intr(urb_slot_to_parse, is_in, mps);
            break;
        }
        default: {
            abort();
            break;
        }
        }
    } else {
        // URB failed
        _slot_parse_error(urb_slot_to_parse);
    }
    urb_t *urb = urb_slot_to_parse->urb;
    urb->hcd_var = URB_HCD_STATE_DONE;
    urb_slot_to_parse->urb = NULL;
    urb_slot_to_parse->flags.val = 0; // Clear flags
    // Move the URB to the done tailq
    TAILQ_INSERT_TAIL(&pipe->done_urb_tailq, urb, tailq_entry);
    pipe->num_urb_done++;
    // Update multi slot flags
    pipe->urb_slot_ring.fr_idx++;
    pipe->urb_slot_ring.num_to_parse--;
    pipe->urb_slot_ring.num_to_fill++;
}

static bool _slot_flush_all(pipe_t *pipe, bool canceled)
{
    int cur_num_to_mark_done = pipe->urb_slot_ring.num_to_exec;
    for (int i = 0; i < cur_num_to_mark_done; i++) {
        // Mark any filled slots as done
        _slot_done(pipe, NULL, HCD_PIPE_EVENT_NONE, canceled);
    }
    int cur_num_to_parse = pipe->urb_slot_ring.num_to_parse;
    for (int i = 0; i < cur_num_to_parse; i++) {
        _slot_parse(pipe);
    }
    // At this point, there should be no more filled slots. Only URBs in the pending or done tailq
    return (cur_num_to_parse > 0);
}

// ---------------------------------------------- HCD Transfer Descriptors ---------------------------------------------

// ----------------------- Private -------------------------

/**
 * @brief Check if both, the HCD Port and HCD Pipe are in correct state to either submit the URB or to defer it
 *
 * @note this function must be called from critical section
 * @param pipe pipe_object
 * @param submit_urb indicate whether the URB shall be deferred or submitted
 *
 * @return
 *    - true: Port and pipe are in a valid state (either active or suspended/resuming)
 *    - false: HCD Port and Pipe are not in correct state
 */
static inline bool _check_port_pipe_state(pipe_t *pipe, bool *submit_urb)
{
    // Port and pipe are active: URBs can be submitted right away
    const bool urb_active = (pipe->port->state == HCD_PORT_STATE_ENABLED &&     // The pipe's port must be in enabled state
                             pipe->state == HCD_PIPE_STATE_ACTIVE &&            // The pipe must be in active state
                             !pipe->cs_flags.pipe_cmd_processing);              // The pipe cannot currently be processing a pipe command

    // Port and pipe are suspended or resuming: URBs should be deferred
    const bool urb_deferred = ((pipe->port->state == HCD_PORT_STATE_SUSPENDED ||  // The pipe's port must be in suspended
                                pipe->port->state == HCD_PORT_STATE_RESUMING) &&  // or resuming state
                               pipe->state == HCD_PIPE_STATE_HALTED);             // The pipe must be in halted state

    // Logical XOR: exactly one of urb_active or urb_deferred must be true
    if (urb_active != urb_deferred) {
        // URB shall be either submitted right away, or deferred
        *submit_urb = urb_active;
        return true;
    } else {
        // URB can't be neither submitted, nor deferred
        return false;
    }
}

/**
 * @brief Check that a Buffer DMA IN transfer's MPS-rounded programmed length fits the data buffer
 *
 * @note In Buffer DMA mode, the programmed IN transfer size must be a non-zero multiple of the endpoint's MPS
 * (DWC2 rule: databook §5.4.41 HCTSIZi.XferSize; programming guide §3.4 step 5).

 * The core may write up to that many bytes into the data buffer (e.g. a non-compliant device can return more data
 * than requested), so the rounded length must fit the data buffer. Such a transfer is then failed as a data
 * overrun once it completes (see _slot_verify_result()), but the data has already been written by then, which
 * is why the headroom must be reserved up front.
 *
 * A zero-length IN is programmed as XferSize = MPS (§3.4 step 5 requires n > 0), it needs MPS bytes of buffer room.
 * CTRL transfers: only the data stage must be checked: the setup packet at the start of the data buffer
 * is excluded from both the rounded length and the buffer room.
 *
 * @note Not relevant in Scatter-Gather DMA mode, no IN rounding requirement exists
 *
 * @param pipe Pipe the URB is enqueued to
 * @param urb URB to check
 * @param is_in checked transfer (or control data stage) is IN
 * @return true if the rounded IN length fits the data buffer (or the transfer is not IN), false otherwise
 */
static bool check_in_buffer_headroom(pipe_t *pipe, urb_t *urb, bool is_in)
{
#if DWC_DMA_MODE_BUFFER
    if (!is_in) {
        return true;    // OUT transfers are programmed with their exact length and never write to the buffer
    }
    const int mps = pipe->ep_char.mps;
    int in_len = urb->transfer.num_bytes;
    int buf_room = (int)urb->transfer.data_buffer_size;

    if (pipe->ep_char.type == USB_DWC_XFER_TYPE_CTRL) {
        // The setup packet at the start of the data buffer is not part of the IN data stage
        in_len -= (int)sizeof(usb_setup_packet_t);
        buf_room -= (int)sizeof(usb_setup_packet_t);
    }
    // Must match what the channel is actually activated with
    const int rounded_len = buffer_in_xfer_len(in_len, mps);
    return rounded_len <= buf_room;
#else
    return true;    // Scatter-Gather DMA has no IN rounding requirement
#endif // DWC_DMA_MODE_BUFFER
}

/**
 * @brief Check that a URB's transfer size fits the pipe's maximum transfer size
 *
 * The maximum transfer size depends on the transfer type:
 * - Control/bulk: bounded by the per-transfer byte limit, see hcd_pipe_get_xfer_size_limit(). In Scatter/Gather
 *   DMA the limit is the 17-bit non-isochronous qTD "Total bytes to transfer" field; in Buffer DMA it is derived
 *   from the HCTSIZ XferSize/PktCnt field widths. Otherwise the transfer size would silently truncate upon the
 *   hardware field. For control transfers only the data stage is bounded, the 8-byte setup packet is excluded.
 * - Interrupt: an IN transfer must be a non-zero multiple of MPS in both DMA modes.
 *   - Scatter/Gather DMA: one qTD per packet (plus one extra qTD for the optional zero-length packet),
 *     bounded by the interrupt descriptor list length.
 *   - Buffer DMA: bounded by per-transfer byte limit. Re-activation re-arms HCDMA at data_buffer + actual_bytes:
       multi-packet/ZLP OUT requires DWORD-aligned MPS; IN is guarded at runtime.
 * - Isochronous: one qTD per packet, spaced by the pipe's interval in the isochronous descriptor list
 *   (XFER_LIST_ISOC_MARGIN slots are reserved for scheduling timing margin, see _buffer_fill_isoc()).
 *
 * @note Buffer DMA mode: the programmed IN length is rounded up to a multiple of the endpoint's MPS and
 *       must fit the data buffer, see check_in_buffer_headroom().
 * Periodic transfers must be rejected here (and not only at descriptor list fill time) because the descriptor list
 * is filled synchronously on enqueue, where an overflow could otherwise only assert.
 *
 * @param pipe Pipe the URB is enqueued to
 * @param urb URB to check
 * @return true if the transfer size fits, false otherwise
 */
static bool check_xfer_size(pipe_t *pipe, urb_t *urb)
{
    bool fits = true;
    switch (pipe->ep_char.type) {
    case USB_DWC_XFER_TYPE_CTRL: {
        // For control transfers only the data stage is bounded by the limit, so exclude the setup packet.
        const int data_stg_len = urb->transfer.num_bytes - (int)sizeof(usb_setup_packet_t);
        if (data_stg_len > hcd_pipe_get_xfer_size_limit((hcd_pipe_handle_t)pipe)) {
            fits = false;
        }
        // Get setup packet of the CTRL transfer to get the data stage's direction
        const usb_setup_packet_t *setup_pkt = (usb_setup_packet_t *)urb->transfer.data_buffer;
        // Buffer headroom applies to CTRL transfer's data stage IN with non 0 lengths
        const bool data_stg_in = (setup_pkt->bmRequestType & USB_BM_REQUEST_TYPE_DIR_IN) && (setup_pkt->wLength > 0);
        if (!check_in_buffer_headroom(pipe, urb, data_stg_in)) {
            fits = false;
        }
        break;
    }
    case USB_DWC_XFER_TYPE_BULK: {
        // For bulk transfers, there is no setup packet, thus the whole length of the buffer is bounded by the limit.
        if (urb->transfer.num_bytes > hcd_pipe_get_xfer_size_limit((hcd_pipe_handle_t)pipe)) {
            fits = false;
        }
        // Get transfer direction from its EP characteristics
        const bool is_in = pipe->ep_char.bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
        if (!check_in_buffer_headroom(pipe, urb, is_in)) {
            fits = false;
        }
        break;
    }
    case USB_DWC_XFER_TYPE_INTR: {
        const int mps = pipe->ep_char.mps;
        const bool is_in = pipe->ep_char.bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
        // An IN interrupt transfer must be a non-zero multiple of MPS (both DMA modes): DWC_otg programming guide §3.4 step 5.
        // Scatter/Gather DMA asserts the same at descriptor fill time and would fill descriptor index -1 for a zero-length IN;
        // Buffer DMA asserts it in the HAL on the last packet's activation (calc_pkt_count()).
        if (is_in && (urb->transfer.num_bytes == 0 || (urb->transfer.num_bytes % mps) != 0)) {
            fits = false;
        }
#if DWC_DMA_MODE_DESC
        int num_qtds = (urb->transfer.num_bytes + mps - 1) / mps;   // One qTD per (short) packet
        if (!is_in && (urb->transfer.flags & USB_TRANSFER_FLAG_ZERO_PACK) && (urb->transfer.num_bytes % mps) == 0) {
            num_qtds++;     // Extra qTD for the terminating zero-length packet
        }
        if (num_qtds > XFER_LIST_LEN_INTR) {
            fits = false;
        }
#else // DWC_DMA_MODE_BUFFER

        // Buffer DMA: one packet per (micro)frame activation and accumulated flags.intr.actual_bytes, so bound it by
        // the per-transfer byte limit
        if (urb->transfer.num_bytes > hcd_pipe_get_xfer_size_limit((hcd_pipe_handle_t)pipe)) {
            fits = false;
        }

        // Every HCDMA address must be DWORD aligned (HAL-asserted). The first activation uses the aligned data buffer,
        // but a second activation re-arms at data_buffer + actual_bytes: _slot_arm_intr(), which stays DWORD aligned
        // only for a DWORD-aligned MPS:
        // - OUT: every packet is sent in full, so a second activation (multi-packet, or a single packet + ZLP) must be rejected here
        // - IN: a re-arm is only reached after a full MPS packet. Accept the transfer here and guard the re-arm at
        //   packet-completion time instead: a misaligned re-arm fails the transfer with an error event: _slot_can_cont().
        const bool zero_len_packet = (urb->transfer.flags & USB_TRANSFER_FLAG_ZERO_PACK)
                                     && (urb->transfer.num_bytes > 0)
                                     && (urb->transfer.num_bytes % mps == 0);
        // A second activation happens for a multi-packet transfer, or full packets followed by a ZLP
        const bool second_activation = (urb->transfer.num_bytes > mps) || zero_len_packet;
        // Reject an OUT interrupt transfer that is guaranteed to hit a misaligned HCDMA re-arm.
        // The IN equivalent can't be decided here, so it's deferred to runtime.
        if (!is_in && (mps % sizeof(uint32_t)) != 0 && second_activation) {
            fits = false;
        }
#endif // DWC_DMA_MODE_DESC
        break;
    }
    case USB_DWC_XFER_TYPE_ISOCHRONOUS:
        // In case the pipe's interval is too long and there are too many ISOC packets, they might not fit into the
        // transfer descriptor list
        if (urb->transfer.num_isoc_packets * pipe->ep_char.periodic.interval > XFER_LIST_LEN_ISOC - XFER_LIST_ISOC_MARGIN) {
            fits = false;
        }
        break;
    default:
        fits = false;
        break;
    }
    return fits;
}

// ----------------------- Public --------------------------

esp_err_t hcd_urb_enqueue(hcd_pipe_handle_t pipe_hdl, urb_t *urb)
{
    // Check that URB has not already been enqueued
    HCD_CHECK(urb->hcd_ptr == NULL && urb->hcd_var == URB_HCD_STATE_IDLE, ESP_ERR_INVALID_STATE);
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    // Check that the transfer size fits the pipe's maximum transfer size
    HCD_CHECK(check_xfer_size(pipe, urb), ESP_ERR_INVALID_SIZE);

    // Sync user's data from cache to memory. For OUT and CTRL transfers
    CACHE_SYNC_DATA_BUFFER_C2M(pipe, urb);

    HCD_ENTER_CRITICAL();
    bool submit_urb;
    // Check that pipe and port are in the correct state to receive URBs
    HCD_CHECK_FROM_CRIT(_check_port_pipe_state(pipe, &submit_urb), ESP_ERR_INVALID_STATE);
    // Use the URB's reserved_ptr to store the pipe's
    urb->hcd_ptr = (void *)pipe;
    // Add the URB to the pipe's pending tailq
    urb->hcd_var = URB_HCD_STATE_PENDING;
    TAILQ_INSERT_TAIL(&pipe->pending_urb_tailq, urb, tailq_entry);
    pipe->num_urb_pending++;
    // use the URB's reserved_flags to store the URB's current state

    if (submit_urb) {
        // URB will not be deferred, can be submitted right now
        if (_slot_can_fill(pipe)) {
            _slot_fill(pipe);
        }
        if (_slot_can_exec(pipe)) {
            _slot_exec(pipe);
        }
    }

    if (!pipe->cs_flags.has_urb) {
        // This is the first URB to be enqueued into the pipe. Move the pipe to the list of active pipes
        // We also mark a pipe to be active, if its URB is deferred
        TAILQ_REMOVE(&pipe->port->pipes_idle_tailq, pipe, tailq_entry);
        TAILQ_INSERT_TAIL(&pipe->port->pipes_active_tailq, pipe, tailq_entry);
        pipe->port->num_pipes_idle--;
        pipe->port->num_pipes_queued++;
        pipe->cs_flags.has_urb = 1;
    }
    HCD_EXIT_CRITICAL();
    return ESP_OK;
}

urb_t *hcd_urb_dequeue(hcd_pipe_handle_t pipe_hdl)
{
    pipe_t *pipe = (pipe_t *)pipe_hdl;
    urb_t *urb;

    HCD_ENTER_CRITICAL();
    if (pipe->num_urb_done > 0) {
        urb = TAILQ_FIRST(&pipe->done_urb_tailq);
        TAILQ_REMOVE(&pipe->done_urb_tailq, urb, tailq_entry);
        pipe->num_urb_done--;
        // Check the URB's reserved fields then reset them
        assert(urb->hcd_ptr == (void *)pipe && urb->hcd_var == URB_HCD_STATE_DONE);  // The URB's reserved field should have been set to this pipe
        urb->hcd_ptr = NULL;
        urb->hcd_var = URB_HCD_STATE_IDLE;
        if (pipe->cs_flags.has_urb
                && pipe->num_urb_pending == 0 && pipe->num_urb_done == 0
                && pipe->urb_slot_ring.num_to_exec == 0 && pipe->urb_slot_ring.num_to_parse == 0) {
            // This pipe has no more enqueued URBs. Move the pipe to the list of idle pipes
            TAILQ_REMOVE(&pipe->port->pipes_active_tailq, pipe, tailq_entry);
            TAILQ_INSERT_TAIL(&pipe->port->pipes_idle_tailq, pipe, tailq_entry);
            pipe->port->num_pipes_idle++;
            pipe->port->num_pipes_queued--;
            pipe->cs_flags.has_urb = 0;
        }
        // Sync user's data in memory to cache. For IN and CTRL transfers
        CACHE_SYNC_DATA_BUFFER_M2C(pipe, urb);
    } else {
        // No more URBs to dequeue from this pipe
        urb = NULL;
    }
    HCD_EXIT_CRITICAL();
    return urb;
}

esp_err_t hcd_urb_abort(urb_t *urb)
{
    HCD_ENTER_CRITICAL();
    // Check that the URB was enqueued to begin with
    HCD_CHECK_FROM_CRIT(urb->hcd_ptr != NULL && urb->hcd_var != URB_HCD_STATE_IDLE, ESP_ERR_INVALID_STATE);
    if (urb->hcd_var == URB_HCD_STATE_PENDING) {
        // URB has not been executed so it can be aborted
        pipe_t *pipe = (pipe_t *)urb->hcd_ptr;
        // Remove it form the pending queue
        TAILQ_REMOVE(&pipe->pending_urb_tailq, urb, tailq_entry);
        pipe->num_urb_pending--;
        // Add it to the done queue
        TAILQ_INSERT_TAIL(&pipe->done_urb_tailq, urb, tailq_entry);
        pipe->num_urb_done++;
        // Update the URB's current state, status, and actual length
        urb->hcd_var = URB_HCD_STATE_DONE;
        if (urb->transfer.num_isoc_packets == 0) {
            urb->transfer.actual_num_bytes = 0;
            urb->transfer.status = USB_TRANSFER_STATUS_CANCELED;
        } else {
            // If this is an ISOC URB, update the ISO packet descriptors instead
            for (int i = 0; i < urb->transfer.num_isoc_packets; i++) {
                urb->transfer.isoc_packet_desc[i].actual_num_bytes = 0;
                urb->transfer.isoc_packet_desc[i].status = USB_TRANSFER_STATUS_CANCELED;
            }
        }
    }   // Otherwise, the URB is in-flight or already done thus cannot be aborted
    HCD_EXIT_CRITICAL();
    return ESP_OK;
}
