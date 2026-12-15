/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Regression tests for set_next_stage() in enum.c:
 *
 * When an "allowed to fail" string descriptor stage fails, the enumeration
 * driver jumps to the next string (e.g. iManufacturer failed -> go to iProduct).
 * If that next string index is 0, the stage is skipped. A skipped stage must be
 * treated as passed; otherwise the FSM treats it as a failure and cancels the
 * whole enumeration.
 *
 * In both tests the device never sees SET_CONFIGURATION if the bug is present,
 * so tud_mount_cb() is never called and mock_dev_wait_flag() times out.
 */

#include <stdio.h>
#include <string.h>
#include "unity.h"
#include "tusb.h"
#include "mock_dev.h"

//
// Mock Device Descriptors definitions
//

static const uint8_t mock_config_desc[] = {
    // Config number, interface count, string index, total length, attribute, power in mA
    TUD_CONFIG_DESCRIPTOR(1, 0, 0, TUD_CONFIG_DESC_LEN, TUSB_DESC_CONFIG_ATT_SELF_POWERED | TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
};

static const char *mock_langid_str_desc = {
    (char[]){0x09, 0x04},       // 0: LANGID
};

static const char *mock_manu_str_desc = {
    "Espressif",                // 1: Manufacturer
};

//
// Test cases
//

/**
 * @brief iManufacturer STALLed, iProduct and iSerialNumber not present
 *
 * Host FSM path:
 * CHECK_SHORT_MANU_STR_DESC fails (allowed) -> GET_SHORT_PROD_STR_DESC (skipped, iProduct == 0)
 * -> ... all iProduct and iSerialNumber stages skipped -> SET_CONFIG -> COMPLETE
 *
 * Scenario:
 * 1. Install TinyUSB device stack
 * 2. Reply with Device, Configuration and LANGID descriptors
 * 3. Wait Get String Descriptor request (Manufacturer)
 * 4. STALL EP0
 * 5. Wait Set Configuration request (device gets mounted)
 * 6. Uninstall TinyUSB device stack
 */
TEST_CASE("enum::MANU_STR_DESC_STALLed_no_PROD_no_SER", "[mock_enum_device]")
{
    static const tusb_desc_device_t dev_desc = {
        .bLength = sizeof(tusb_desc_device_t),
        .bDescriptorType = TUSB_DESC_DEVICE,
        .bcdUSB = 0x0200,
        .bDeviceClass = TUSB_CLASS_MISC,
        .bDeviceSubClass = MISC_SUBCLASS_COMMON,
        .bDeviceProtocol = MISC_PROTOCOL_IAD,
        .bMaxPacketSize0 = 64,
        .idVendor = 0x0001,
        .idProduct = 0x0002,
        .bcdDevice = 0x0000,
        .iManufacturer = 0x01,
        .iProduct = 0x00,       // Skipped stage right after the failed one
        .iSerialNumber = 0x00,
        .bNumConfigurations = 0x01
    };

    mock_dev_cfg_t mock_dev_cfg = {
        .enumeration = {
            .stage_config[MOCK_DEV_STAGE_REQ_SHORT_DEV_DESC] = {
                .desc = (const uint8_t *) &dev_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_FULL_DEV_DESC] = {
                .desc = (const uint8_t *) &dev_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_SHORT_CONFIG_DESC] = {
                .desc = mock_config_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_FULL_CONFIG_DESC] = {
                .desc = mock_config_desc,
            },
            // String Descriptors
            .stage_config[MOCK_DEV_STAGE_REQ_SHORT_LANGID_TABLE] = {
                .str_desc = mock_langid_str_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_FULL_LANGID_TABLE] = {
                .str_desc = mock_langid_str_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_SHORT_MANU_STR_DESC] = {
                .str_desc = NULL,   // STALL
            },
            .stage_config[MOCK_DEV_STAGE_SET_CONFIG] = {
                .desc = mock_config_desc,
            }
        },
    };

    TEST_ASSERT_EQUAL(true, mock_dev_setup(&mock_dev_cfg));
    // ESP_OK only if the host sent SET_CONFIGURATION (tud_mount_cb)
    TEST_ASSERT_EQUAL(ESP_OK, mock_dev_wait_flag());
    mock_dev_release();
}

/**
 * @brief iProduct STALLed, iSerialNumber not present
 *
 * Host FSM path:
 * CHECK_SHORT_PROD_STR_DESC fails (allowed) -> GET_SHORT_SER_STR_DESC (skipped, iSerialNumber == 0)
 * -> ... all iSerialNumber stages skipped -> SET_CONFIG -> COMPLETE
 *
 * Scenario:
 * 1. Install TinyUSB device stack
 * 2. Reply with Device, Configuration, LANGID and Manufacturer descriptors
 * 3. Wait Get String Descriptor request (Product)
 * 4. STALL EP0
 * 5. Wait Set Configuration request (device gets mounted)
 * 6. Uninstall TinyUSB device stack
 */
TEST_CASE("enum::PROD_STR_DESC_STALLed_no_SER", "[mock_enum_device]")
{
    static const tusb_desc_device_t dev_desc = {
        .bLength = sizeof(tusb_desc_device_t),
        .bDescriptorType = TUSB_DESC_DEVICE,
        .bcdUSB = 0x0200,
        .bDeviceClass = TUSB_CLASS_MISC,
        .bDeviceSubClass = MISC_SUBCLASS_COMMON,
        .bDeviceProtocol = MISC_PROTOCOL_IAD,
        .bMaxPacketSize0 = 64,
        .idVendor = 0x0001,
        .idProduct = 0x0002,
        .bcdDevice = 0x0000,
        .iManufacturer = 0x01,
        .iProduct = 0x02,
        .iSerialNumber = 0x00,  // Skipped stage right after the failed one
        .bNumConfigurations = 0x01
    };

    mock_dev_cfg_t mock_dev_cfg = {
        .enumeration = {
            .stage_config[MOCK_DEV_STAGE_REQ_SHORT_DEV_DESC] = {
                .desc = (const uint8_t *) &dev_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_FULL_DEV_DESC] = {
                .desc = (const uint8_t *) &dev_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_SHORT_CONFIG_DESC] = {
                .desc = mock_config_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_FULL_CONFIG_DESC] = {
                .desc = mock_config_desc,
            },
            // String Descriptors
            .stage_config[MOCK_DEV_STAGE_REQ_SHORT_LANGID_TABLE] = {
                .str_desc = mock_langid_str_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_FULL_LANGID_TABLE] = {
                .str_desc = mock_langid_str_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_SHORT_MANU_STR_DESC] = {
                .str_desc = mock_manu_str_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_FULL_MANU_STR_DESC] = {
                .str_desc = mock_manu_str_desc,
            },
            .stage_config[MOCK_DEV_STAGE_REQ_SHORT_PROD_STR_DESC] = {
                .str_desc = NULL,   // STALL
            },
            .stage_config[MOCK_DEV_STAGE_SET_CONFIG] = {
                .desc = mock_config_desc,
            }
        },
    };

    TEST_ASSERT_EQUAL(true, mock_dev_setup(&mock_dev_cfg));
    // ESP_OK only if the host sent SET_CONFIGURATION (tud_mount_cb)
    TEST_ASSERT_EQUAL(ESP_OK, mock_dev_wait_flag());
    mock_dev_release();
}
