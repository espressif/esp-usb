/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <catch2/catch_test_macros.hpp>

#include "usb/uvc_host.h"
#include "uvc_types_priv.h" // For uvc_host_stream_s internals

#include "mock_add_usb_device.h"
#include "test_fixtures.hpp"

#include "descriptors/logitech_c270.hpp"
#include "descriptors/customer.hpp"
#include "descriptors/customer_dual.hpp"
#include "descriptors/elp_h265.hpp"

extern "C" {
#include "Mockusb_host.h"
}

#define ADD_MOCK_DEV(addr, namespc) REQUIRE(ESP_OK == usb_host_mock_add_device(addr, (const usb_device_desc_t *)namespc::dev_desc, (const usb_config_desc_t *)namespc::cfg_desc))

/**
 * @brief Add mocked devices
 *
 * Mocked devices are defined by a device descriptor, a configuration descriptor and a device address
 */
static void _add_mocked_devices(void)
{
    // Init mocked devices list at the beginning of the test
    usb_host_mock_dev_list_init();

    // Fill mocked devices list
    // @todo add all the cameras
    ADD_MOCK_DEV(1, logitech_c270);
    ADD_MOCK_DEV(2, customer_camera);
    ADD_MOCK_DEV(3, elp_h265);
    ADD_MOCK_DEV(4, customer_camera_dual);
}

SCENARIO("UVC driver install/uninstall", "[installing]")
{
    WHEN("UVC driver is not installed") {
        THEN("Stream cannot be opened") {
            REQUIRE(ESP_ERR_INVALID_STATE == uvc_host_stream_open(nullptr, 1000, nullptr));
        }
        THEN("Uninstallation fails") {
            REQUIRE(ESP_ERR_INVALID_STATE == uvc_host_uninstall());
        }
    }

    WHEN("UVC driver is installed") {
        const uvc_host_driver_config_t uvc_driver_config = {
            .driver_task_stack_size = 4 * 1024,
            .driver_task_priority = 10,
            .xCoreID = tskNO_AFFINITY,
            .create_background_task = true,
            .event_cb = nullptr,
            .user_ctx = nullptr,
        };
        REQUIRE(ESP_OK == test_uvc_host_install(&uvc_driver_config));

        THEN("Installing again fails") {
            REQUIRE(ESP_ERR_INVALID_STATE == uvc_host_install(&uvc_driver_config));
        }

        REQUIRE(ESP_OK == test_uvc_host_uninstall());

        AND_WHEN("UVC driver is installed again") {
            THEN("Installation succeeds") {
                REQUIRE(ESP_OK == test_uvc_host_install(&uvc_driver_config));
                REQUIRE(ESP_OK == test_uvc_host_uninstall());
            }
        }
    }
}

SCENARIO("Test mocked device opening and closing", "[opening]")
{
    // We will put device adding to the SECTION, to run it just once, not repeatedly for all the following SECTIONs
    // (if multiple sections are present)
    SECTION("Add mocked devices") {
        _add_mocked_devices();

        // Optionally, print all the devices
        //usb_host_mock_print_mocked_devices(0xFF);
    }

    SECTION("Install the UVC driver") {
        const uvc_host_driver_config_t uvc_driver_config = {
            .driver_task_stack_size = 4 * 1024,
            .driver_task_priority = 10,
            .xCoreID = tskNO_AFFINITY,
            .create_background_task = true,
            .event_cb = nullptr,
            .user_ctx = nullptr,
        };
        REQUIRE(ESP_OK == test_uvc_host_install(&uvc_driver_config));

        uvc_host_stream_config_t stream_config = {
            .event_cb = nullptr,
            .frame_cb = nullptr,
            .user_ctx = nullptr,
            .usb = {
                .dev_addr = UVC_HOST_ANY_DEV_ADDR,
                .vid = UVC_HOST_ANY_VID,
                .pid = UVC_HOST_ANY_PID,
                .uvc_stream_index = 0,
            },
            .vs_format = {
                .h_res = 1280,
                .v_res = 720,
                .fps = 15,
                .format = UVC_VS_FORMAT_MJPEG,
            },
            .advanced = {
                .number_of_frame_buffers = 3,
                .frame_size = 0,
                .frame_heap_caps = 0,
                .number_of_urbs = 4,
                .urb_size = 10 * 1024,
                .user_frame_buffers = NULL,
            },
        };

        THEN("Stream can be opened") {
            uvc_host_stream_hdl_t stream = nullptr;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        THEN("Stream close cleans up after interface release failure") {
            uvc_host_stream_hdl_t stream = nullptr;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream, ESP_ERR_NOT_FOUND));
        }

        THEN("Stream close waits for transfers in flight") {
            uvc_host_stream_hdl_t stream = nullptr;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
            usb_host_interface_release_ExpectAnyArgsAndReturn(ESP_ERR_INVALID_STATE);
            usb_host_interface_release_ExpectAnyArgsAndReturn(ESP_ERR_INVALID_STATE);
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        THEN("Stream stays open if transfers in flight do not finish") {
            uvc_host_stream_hdl_t stream = nullptr;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));

            // No transfer may be freed while it is in flight
            usb_host_transfer_free_Stub([](usb_transfer_t *transfer, int call_count) -> esp_err_t {
                FAIL("Transfer in flight was freed");
                return ESP_FAIL;
            });
            // usb_host_interface_release() itself blocks while finished transfers wait for the client's event handling
            usb_host_interface_release_Stub([](usb_host_client_handle_t client_hdl, usb_device_handle_t dev_hdl, uint8_t intf, int call_count) -> esp_err_t {
                vTaskDelay(pdMS_TO_TICKS(100));
                return ESP_ERR_INVALID_STATE;
            });
            const TickType_t start = xTaskGetTickCount();
            REQUIRE(ESP_ERR_INVALID_STATE == uvc_host_stream_close(stream));
            const TickType_t elapsed = xTaskGetTickCount() - start;
            CHECK(elapsed >= pdMS_TO_TICKS(500));
            CHECK(elapsed <= pdMS_TO_TICKS(800)); // The limit, one blocking call and some margin

            // The transfers have finished, the stream can be closed now
            usb_host_interface_release_Stub(nullptr);
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        THEN("Multiple streams can be opened") {
            uvc_host_stream_hdl_t stream[10];

            // All these cameras support 1280x720@15 MJPEG format
            stream_config.usb.dev_addr = 1; // Same as = 0
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream[0], true));
            stream_config.usb.dev_addr = 2;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream[1], false));
            stream_config.usb.dev_addr = 3;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream[2], true));

            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream[0]));
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream[1]));
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream[2]));
        }

        THEN("Multiple streams from the same device can be opened") {
            uvc_host_stream_hdl_t stream[2];

            stream_config.usb.dev_addr = 4; // Dual camera
            stream_config.vs_format.h_res = 720;
            stream_config.vs_format.v_res = 1280;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream[0], true));

            stream_config.vs_format.h_res = 640;
            stream_config.vs_format.v_res = 480;
            stream_config.vs_format.format = UVC_VS_FORMAT_H265;
            stream_config.usb.uvc_stream_index = 1;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream[1], true));

            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream[0]));
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream[1]));
        }

        THEN("Non-existent VID/PID cannot be opened") {
            uvc_host_stream_hdl_t stream = nullptr;
            stream_config.usb.vid = 1;
            stream_config.usb.pid = 1;
            REQUIRE(ESP_ERR_NOT_FOUND == uvc_host_stream_open(&stream_config, 0, &stream));
            REQUIRE(stream == nullptr);
        }

        THEN("Non-existent address cannot be opened") {
            uvc_host_stream_hdl_t stream = nullptr;
            stream_config.usb.dev_addr = 30;
            REQUIRE(ESP_ERR_NOT_FOUND == uvc_host_stream_open(&stream_config, 0, &stream));
            REQUIRE(stream == nullptr);
        }

        THEN("One stream cannot be opened twice") {
            uvc_host_stream_hdl_t stream = nullptr;
            uvc_host_stream_hdl_t stream2 = nullptr;
            stream_config.usb.vid = 0x046D;
            stream_config.usb.pid = 0x0825;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));

            // Second call to claim the same interface will fail in usb_host_lib
            usb_host_interface_claim_ExpectAnyArgsAndReturn(ESP_FAIL);
            REQUIRE_FALSE(ESP_OK == uvc_host_stream_open(&stream_config, 0, &stream2));

            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        REQUIRE(ESP_OK == test_uvc_host_uninstall());
    }
}

// State shared with the mocked client event handling, which runs in the UVC driver task
static struct {
    usb_host_client_event_cb_t event_cb;
    usb_host_client_handle_t client_hdl;
    usb_device_handle_t dev_hdl;
    volatile bool disconnect;
    volatile bool transfers_in_flight;
    esp_err_t close_ret;
    SemaphoreHandle_t closed;
} s_gone;

SCENARIO("Stream can be closed from the disconnection callback", "[opening]")
{
    SECTION("Add mocked devices") {
        _add_mocked_devices();
    }

    SECTION("Disconnection is reported before the transfers are returned") {
        s_gone = {};
        s_gone.close_ret = ESP_FAIL;
        s_gone.closed = xSemaphoreCreateBinary();

        // Install the driver, and remember its client and event callback
        usb_host_transfer_alloc_ExpectAnyArgsAndReturn(ESP_OK);
        usb_host_transfer_alloc_AddCallback(usb_host_transfer_alloc_mock_callback);
        usb_host_client_register_Stub([](const usb_host_client_config_t *config, usb_host_client_handle_t *client_hdl_ret, int call_count) -> esp_err_t {
            const esp_err_t ret = usb_host_client_register_mock_callback(config, client_hdl_ret, call_count);
            s_gone.event_cb = config->async.client_event_callback;
            s_gone.client_hdl = *client_hdl_ret;
            return ret;
        });
        // USB Host library flushes the transfers of a disconnected device before it sends USB_HOST_CLIENT_EVENT_DEV_GONE.
        // If both happen during one pass of the event handling, the client gets the event first and the transfers in the next pass
        usb_host_client_handle_events_Stub([](usb_host_client_handle_t client_hdl, TickType_t timeout_ticks, int call_count) -> esp_err_t {
            const esp_err_t ret = usb_host_client_handle_events_mock_callback(client_hdl, timeout_ticks, call_count);
            if (s_gone.disconnect)
            {
                s_gone.disconnect = false;
                usb_host_client_event_msg_t msg = {};
                msg.event = USB_HOST_CLIENT_EVENT_DEV_GONE;
                msg.dev_gone.dev_hdl = s_gone.dev_hdl;
                s_gone.event_cb(&msg, nullptr);
                s_gone.transfers_in_flight = false;
            }
            return ret;
        });
        const uvc_host_driver_config_t uvc_driver_config = {
            .driver_task_stack_size = 4 * 1024,
            .driver_task_priority = 10,
            .xCoreID = tskNO_AFFINITY,
            .create_background_task = true,
            .event_cb = nullptr,
            .user_ctx = nullptr,
        };
        REQUIRE(ESP_OK == uvc_host_install(&uvc_driver_config));

        const uvc_host_stream_config_t stream_config = {
            .event_cb = [](const uvc_host_stream_event_data_t *event, void *user_ctx)
            {
                if (event->type == UVC_HOST_DEVICE_DISCONNECTED) {
                    s_gone.close_ret = uvc_host_stream_close(event->device_disconnected.stream_hdl);
                    xSemaphoreGive(s_gone.closed);
                }
            },
            .frame_cb = nullptr,
            .user_ctx = nullptr,
            .usb = {
                .dev_addr = 1,
                .vid = UVC_HOST_ANY_VID,
                .pid = UVC_HOST_ANY_PID,
                .uvc_stream_index = 0,
            },
            .vs_format = {
                .h_res = 1280,
                .v_res = 720,
                .fps = 15,
                .format = UVC_VS_FORMAT_MJPEG,
            },
            .advanced = {
                .number_of_frame_buffers = 3,
                .frame_size = 0,
                .frame_heap_caps = 0,
                .number_of_urbs = 4,
                .urb_size = 10 * 1024,
                .user_frame_buffers = NULL,
            },
        };
        uvc_host_stream_hdl_t stream = nullptr;
        REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
        s_gone.dev_hdl = stream->constant.dev_hdl;

        usb_host_transfer_free_Stub(usb_host_transfer_free_mock_callback);
        usb_host_interface_release_Stub([](usb_host_client_handle_t client_hdl, usb_device_handle_t dev_hdl, uint8_t intf, int call_count) -> esp_err_t {
            return s_gone.transfers_in_flight ? ESP_ERR_INVALID_STATE : ESP_OK;
        });

        // Disconnect the device
        s_gone.transfers_in_flight = true;
        s_gone.disconnect = true;
        usb_host_client_unblock_mock_callback(s_gone.client_hdl, 0);
        REQUIRE(pdTRUE == xSemaphoreTake(s_gone.closed, pdMS_TO_TICKS(2000)));
        CHECK(ESP_OK == s_gone.close_ret);
        // The callback is called only once
        CHECK(pdFALSE == xSemaphoreTake(s_gone.closed, pdMS_TO_TICKS(100)));

        usb_host_interface_release_Stub(nullptr);
        REQUIRE(ESP_OK == test_uvc_host_uninstall());
        vSemaphoreDelete(s_gone.closed);
    }
}

SCENARIO("Test mocked device format negotiation", "[opening]")
{
    // We will put device adding to the SECTION, to run it just once, not repeatedly for all the following SECTIONs
    // (if multiple sections are present)
    SECTION("Add mocked devices") {
        _add_mocked_devices();

        // Optionally, print all the devices
        //usb_host_mock_print_mocked_devices(0xFF);
    }

    SECTION("Install the UVC driver") {
        const uvc_host_driver_config_t uvc_driver_config = {
            .driver_task_stack_size = 4 * 1024,
            .driver_task_priority = 10,
            .xCoreID = tskNO_AFFINITY,
            .create_background_task = true,
            .event_cb = nullptr,
            .user_ctx = nullptr,
        };
        REQUIRE(ESP_OK == test_uvc_host_install(&uvc_driver_config));

        uvc_host_stream_config_t stream_config = {
            .event_cb = nullptr,
            .frame_cb = nullptr,
            .user_ctx = nullptr,
            .usb = {
                .dev_addr = UVC_HOST_ANY_DEV_ADDR,
                .vid = UVC_HOST_ANY_VID,
                .pid = UVC_HOST_ANY_PID,
                .uvc_stream_index = 0,
            },
            .vs_format = {
                .h_res = 1280,
                .v_res = 720,
                .fps = 15,
                .format = UVC_VS_FORMAT_MJPEG,
            },
            .advanced = {
                .number_of_frame_buffers = 3,
                .frame_size = 0,
                .frame_heap_caps = 0,
                .number_of_urbs = 4,
                .urb_size = 10 * 1024,
                .user_frame_buffers = NULL,
            },
        };

        THEN("Stream can be opened with default FPS value") {
            uvc_host_stream_hdl_t stream = nullptr;
            stream_config.vs_format.fps = 0;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        // @todo this test is not working, because the mock does not support default format negotiation
        // To make it work, we must implement our own usb_host_transfer_submit_control_success_mock_callback()
        // that would return the default format
        // THEN("Stream can be opened with default format") {
        //     uvc_host_stream_hdl_t stream = nullptr;
        //     stream_config.vs_format.format = UVC_VS_FORMAT_DEFAULT;
        //     REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
        //     REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        // }

        REQUIRE(ESP_OK == test_uvc_host_uninstall());
    }
}

#define NUMBER_OF_URBS 4
SCENARIO("Test mocked device URB allocation", "[opening]")
{
    // We will put device adding to the SECTION, to run it just once, not repeatedly for all the following SECTIONs
    // (if multiple sections are present)
    SECTION("Add mocked devices") {
        _add_mocked_devices();

        // Optionally, print all the devices
        //usb_host_mock_print_mocked_devices(0xFF);
    }

    SECTION("Install the UVC driver") {
        const uvc_host_driver_config_t uvc_driver_config = {
            .driver_task_stack_size = 4 * 1024,
            .driver_task_priority = 10,
            .xCoreID = tskNO_AFFINITY,
            .create_background_task = true,
            .event_cb = nullptr,
            .user_ctx = nullptr,
        };
        REQUIRE(ESP_OK == test_uvc_host_install(&uvc_driver_config));

        uvc_host_stream_config_t stream_config = {
            .event_cb = nullptr,
            .frame_cb = nullptr,
            .user_ctx = nullptr,
            .usb = {
                .dev_addr = UVC_HOST_ANY_DEV_ADDR,
                .vid = UVC_HOST_ANY_VID,
                .pid = UVC_HOST_ANY_PID,
                .uvc_stream_index = 0,
            },
            .vs_format = {
                .h_res = 1280,
                .v_res = 720,
                .fps = 15,
                .format = UVC_VS_FORMAT_MJPEG,
            },
            .advanced = {
                .number_of_frame_buffers = 3,
                .frame_size = 0,
                .frame_heap_caps = 0,
                .number_of_urbs = NUMBER_OF_URBS,
                .urb_size = 0,
                .user_frame_buffers = NULL,
            },
        };

        THEN("URB size default") {
            uvc_host_stream_hdl_t stream = nullptr;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
            REQUIRE(stream->constant.num_of_xfers == NUMBER_OF_URBS);
            // This camera offers 1020 MPS with 2 extra transaction in a microframe, so 3 * 1020 = 3060
            // Default URB size is 4 * MPS, so 4 * 3060 = 12240
            REQUIRE(stream->constant.xfers[0]->data_buffer_size == 4 * 3060);
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        THEN("URB size greater than MPS") {
            uvc_host_stream_hdl_t stream = nullptr;
            stream_config.advanced.urb_size = 2 * 3060; // 2 * MPS
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
            REQUIRE(stream->constant.num_of_xfers == NUMBER_OF_URBS);
            REQUIRE(stream->constant.xfers[0]->data_buffer_size == 2 * 3060);
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        THEN("URB size greater than default") {
            uvc_host_stream_hdl_t stream = nullptr;
            stream_config.advanced.urb_size = 6 * 3060; // 6 * MPS
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
            REQUIRE(stream->constant.num_of_xfers == NUMBER_OF_URBS);
            REQUIRE(stream->constant.xfers[0]->data_buffer_size == 6 * 3060);
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        THEN("URB size cannot be smaller than MPS") {
            uvc_host_stream_hdl_t stream = nullptr;
            stream_config.advanced.urb_size = 500;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
            REQUIRE(stream->constant.num_of_xfers == NUMBER_OF_URBS);
            // This camera offers 1020 MPS with 2 extra transaction in a microframe, so 3 * 1020 = 3060
            // This is the minimum URB size, even if user requested smaller
            REQUIRE(stream->constant.xfers[0]->data_buffer_size == 3060);
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        THEN("URB size must be integer multiple of MPS") {
            uvc_host_stream_hdl_t stream = nullptr;
            stream_config.advanced.urb_size = 3500;
            REQUIRE(ESP_OK == test_uvc_host_stream_open(&stream_config, 0, &stream, true));
            REQUIRE(stream->constant.num_of_xfers == NUMBER_OF_URBS);
            // This camera offers 1020 MPS with 2 extra transaction in a microframe, so 3 * 1020 = 3060
            // The driver should round up the requested URB size to the nearest multiple of MPS, which is 6120
            REQUIRE(stream->constant.xfers[0]->data_buffer_size == 2 * 3060);
            REQUIRE(ESP_OK == test_uvc_host_stream_close(stream));
        }

        REQUIRE(ESP_OK == test_uvc_host_uninstall());
    }
}
