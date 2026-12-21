/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "soc/soc_caps.h"

#if SOC_USB_OTG_SUPPORTED
//
#include <stdio.h>
#include <stddef.h>
//
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
//
#include "esp_system.h"
#include "esp_log.h"
#include "esp_err.h"
//
#include "unity.h"
// TinyUSB Public
#include "tinyusb.h"
#include "tinyusb_default_config.h"

#include "device_handling.h"

#if (CFG_TUD_CDC > 0)

static const char *TAG = "ep_addr";

/**
 * @brief Highest supported non-control endpoint numbers of the USB device controller
 *
 * The limits are imposed by the DWC2 controller configuration (see dwc2_esp32.h in TinyUSB):
 * - Full-speed targets (ESP32-S2/S3/H4): 7 endpoints EP0..EP6, 5 IN TX FIFOs (EP0..EP4 IN)
 * - High-speed targets (ESP32-P4/S31):  16 endpoints EP0..EP15, 8 IN TX FIFOs (EP0..EP7 IN)
 *
 * The TinyUSB device controller maps the IN endpoint number to the TX FIFO number. An EP without an implemented TX FIFO
 * must be rejected, otherwise the endpoint is opened dead and does not transfer any data.
 */
#if (TUD_OPT_HIGH_SPEED)
#define TEST_EP_OUT_NUM_MAX         15  // EP0..EP15
#define TEST_EP_IN_NUM_MAX          7   // EP0..EP7
#define TEST_EP_DATA_SIZE           512 // CDC data endpoint packet size
#else
#define TEST_EP_OUT_NUM_MAX         6   // EP0..EP6
#define TEST_EP_IN_NUM_MAX          4   // EP0..EP4
#define TEST_EP_DATA_SIZE           64  // CDC data endpoint packet size
#endif // TUD_OPT_HIGH_SPEED

#define TEST_EP_ATTACH_TIMEOUT_MS   2000    // Timeout for the device attachment (SetConfiguration from the host)
#define TEST_EP_REATTACH_DELAY_MS   1000    // Delay between uninstall and the next install

/** @brief Fixed notification endpoint address: covers the IN EP1 address in every iteration. */
#define TEST_EP_NOTIF_FIXED         0x81

// ========================== TinyUSB Device Descriptors ===============================

/** @brief Device descriptor of the CDC test device. */
static const tusb_desc_device_t test_device_descriptor = {
    .bLength = sizeof(test_device_descriptor),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x303A, // This is Espressif VID. This needs to be changed according to Users / Customers
    .idProduct = 0x4002,
    .bcdDevice = 0x100,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01,
};

#if (TUD_OPT_HIGH_SPEED)
/** @brief Device qualifier descriptor of the CDC test device. */
static const tusb_desc_device_qualifier_t test_qualifier_descriptor = {
    .bLength = sizeof(tusb_desc_device_qualifier_t),
    .bDescriptorType = TUSB_DESC_DEVICE_QUALIFIER,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .bNumConfigurations = 0x01,
    .bReserved = 0,
};
#endif // TUD_OPT_HIGH_SPEED

/** @brief Length of the configuration descriptor with a single CDC interface. */
#define TUSB_CFG_DESC_TOTAL_LEN     (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN)

// Start of each endpoint descriptor in the CDC configuration descriptor. Preceding descriptors:
// IAD(8), control interface(9), CDC Header(5), Call Management(5), ACM(4) and Union(5).
#define TEST_EP_NOTIF_DESC          (TUD_CONFIG_DESC_LEN + 8 + sizeof(tusb_desc_interface_t) + 5 + 5 + 4 + 5)
#define TEST_EP_DATA_OUT_DESC       (TEST_EP_NOTIF_DESC + sizeof(tusb_desc_endpoint_t) + sizeof(tusb_desc_interface_t))
#define TEST_EP_DATA_IN_DESC        (TEST_EP_DATA_OUT_DESC + sizeof(tusb_desc_endpoint_t))

/** @brief bEndpointAddress field offsets of the data endpoint descriptors. */
#define TEST_EP_DATA_OUT_ADDR       (TEST_EP_DATA_OUT_DESC + offsetof(tusb_desc_endpoint_t, bEndpointAddress))
#define TEST_EP_DATA_IN_ADDR        (TEST_EP_DATA_IN_DESC + offsetof(tusb_desc_endpoint_t, bEndpointAddress))

/**
 * @brief Configuration descriptor of the CDC test device
 *
 * The data IN and OUT EP addresses are swept in the test cases.
 * The notification EP address is fixed at TEST_EP_NOTIF_FIXED, so the IN sweep starts at 0x82.
 */
static uint8_t test_cfg_desc[TUSB_CFG_DESC_TOTAL_LEN] = {
    // Config number, interface count, string index, total length, attribute, power in mA
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUSB_CFG_DESC_TOTAL_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    // Interface number, string index, EP notification address and size, EP data address (out, in) and size
    TUD_CDC_DESCRIPTOR(0, 0, TEST_EP_NOTIF_FIXED, 8, 0x01, 0x82, TEST_EP_DATA_SIZE),
};

// ========================== Test Helpers ==============================================

/**
 * @brief Sweep IN and OUT EP addresses through the install/attach/uninstall loop
 *
 * For every EP number up to and including the controller limit, the EP address in the configuration descriptor is updated, the device is installed and must attach to the host.
 * The first EP number beyond the limit is checked as well: the device must not attach with it.
 *
 * @param[in] ep_dir Direction of the endpoint address to sweep (TUSB_DIR_IN or TUSB_DIR_OUT)
 */
static void test_ep_addr_sweep(tusb_dir_t ep_dir)
{
    const bool dir_in = (ep_dir == TUSB_DIR_IN);
    const uint8_t ep_num_max = dir_in ? TEST_EP_IN_NUM_MAX : TEST_EP_OUT_NUM_MAX;
    // The IN sweep starts at 0x82: 0x81 is taken by the fixed notification endpoint
    const uint8_t ep_num_min = dir_in ? 2 : 1;
    int failures = 0;

    // The address ep_num_max + 1 is the first unsupported one and is checked as well
    for (uint8_t ep_num = ep_num_min; ep_num <= ep_num_max + 1; ep_num++) {
        const uint8_t ep_addr = ep_num | (dir_in ? TUSB_DIR_IN_MASK : 0);
        const bool attach_expected = (ep_num <= ep_num_max);
        ESP_LOGI(TAG, "Endpoint address 0x%02X: attachment %sexpected", ep_addr, attach_expected ? "" : "NOT ");

        if ((!attach_expected) && (ep_dir == TUSB_DIR_OUT) && TUD_OPT_HIGH_SPEED) {
            // Tinyusb does not reject EP addresses, where the reserved bits are set.
            // The USB 2.0 specs 9.6.6: bEndpointAddress consist of:
            // Bit 7 as direction,
            // Bit 6..4 Reserved,
            // Bit 3..0 as EP number,
            // When opening an EP address at 0x10 it's number becomes 0x00, 0x11 becomes 0x01 ..
            continue;
        }

        // Update both  endpoint addresses and sweep the one under test, keep the other address at valid fixed value
        if (dir_in) {
            test_cfg_desc[TEST_EP_DATA_IN_ADDR] = ep_addr;
            test_cfg_desc[TEST_EP_DATA_OUT_ADDR] = 0x01;
        } else {
            test_cfg_desc[TEST_EP_DATA_OUT_ADDR] = ep_addr;
            test_cfg_desc[TEST_EP_DATA_IN_ADDR] = 0x82;
        }

        // Install the device with the endpoint address under test
        tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(test_device_event_handler);
        tusb_cfg.descriptor.device = &test_device_descriptor;
        tusb_cfg.descriptor.full_speed_config = test_cfg_desc;
#if (TUD_OPT_HIGH_SPEED)
        tusb_cfg.descriptor.qualifier = &test_qualifier_descriptor;
        tusb_cfg.descriptor.high_speed_config = test_cfg_desc;
#endif // TUD_OPT_HIGH_SPEED
        TEST_ASSERT_EQUAL(ESP_OK, tinyusb_driver_install(&tusb_cfg));

        // Wait for the device attachment and verify the expectation
        const bool attached = test_device_wait_attach(TEST_EP_ATTACH_TIMEOUT_MS);
        if (attached != attach_expected) {
            failures++;
            ESP_LOGE(TAG, "Endpoint address 0x%02X: %s", ep_addr,
                     attach_expected ? "device did not attach" : "device attached with an unsupported address");
        }

        // Uninstall the device before testing the next endpoint address
        TEST_ASSERT_EQUAL(ESP_OK, tinyusb_driver_uninstall());
        vTaskDelay(pdMS_TO_TICKS(TEST_EP_REATTACH_DELAY_MS));
    }

    TEST_ASSERT_EQUAL_INT_MESSAGE(0, failures, "Unexpected endpoint address attachment result");
}

// ========================== Test Cases ================================================

/**
 * @brief Endpoint address sweep testcase, IN direction
 *
 * Scenario: Install a CDC device with the data IN EP address under test, wait for the device attachment,
 * uninstall the device, repeat with the next address.
 * All supported IN addresses must attach, the first unsupported address beyond them must not attach.

 * @note: 0x81 set as fixed notification IN EP: the sweep covers 0x82..0x80+TEST_EP_IN_NUM_MAX)
 */
TEST_CASE("Device: Endpoint addresses IN", "[ep_addr][default]")
{
    test_ep_addr_sweep(TUSB_DIR_IN);
}

/**
 * @brief Endpoint address sweep testcase, OUT direction
 *
 * Scenario: Install a CDC device with the OUT endpoint address under test, wait for the device attachment,
 * uninstall the device, repeat with the next address.
 * All supported OUT addresses must attach, the first unsupported address beyond them must not attach.

 * @note The sweep covers 0x01..TEST_EP_OUT_NUM_MAX
 */
TEST_CASE("Device: Endpoint addresses OUT", "[ep_addr][default]")
{
    test_ep_addr_sweep(TUSB_DIR_OUT);
}

#endif // CFG_TUD_CDC > 0
#endif // SOC_USB_OTG_SUPPORTED
