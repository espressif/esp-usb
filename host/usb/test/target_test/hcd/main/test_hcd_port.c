/*
 * SPDX-FileCopyrightText: 2015-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "unity.h"
#include "esp_rom_sys.h"
#include "esp_log.h"
#include "hcd_common.h"
#include "hal/usb_dwc_hal.h"

static const char *TAG = "PORT";

#define TEST_DEV_ADDR               0
#define NUM_URBS                    3
#define TRANSFER_MAX_BYTES          256
#define URB_DATA_BUFF_SIZE          (sizeof(usb_setup_packet_t) + TRANSFER_MAX_BYTES)   // 256 is worst case size for configuration descriptors
#define POST_ENQUEUE_DELAY_US       10

/*
Test a port for a disconnect event, when port is in ENABLED state

Purpose: This test is essential on HS HCD ports, when device is detaching during the action.
    When the HS port is ENABLED, the port operates in HS mode and device disconnection is detected by HS logic.
    When the HS port is DISABLED (without issuing a reset), the port operates in FS mode and device disconnection differs for HS mode disconnection logic.

Procedure:
    - Setup the HCD and a port
    - Trigger the port connection event
    - Trigger the port disconnection event
    - Teardown port and HCD
*/
TEST_CASE("Test HCD port disconnect event, port enabled", "[port][low_speed][full_speed][high_speed]")
{
    usb_speed_t port_speed = test_hcd_wait_for_conn(port_hdl); // Trigger a connection
    ESP_LOGI(TAG, "Connected %s speed device", (char *[]) {
        "Low", "Full", "High"
    }[port_speed]);
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS, HS) or EOPs (for LS)
    test_hcd_wait_for_disconn(port_hdl, true);
}

/*
Test a port connection event whose debounce fails (device detaches before the debounce delay elapses)

Purpose: A failed debounce must be reported as HCD_PORT_EVENT_DISCONNECTION (not HCD_PORT_EVENT_CONNECTION),
    and the port must be left in the HCD_PORT_STATE_RECOVERY state: further recoverable by the HCD.
    This mirrors the hub driver's handling of a regular disconnection: on a disconnection with no enumerated device,
    the hub goes straight to port recovery.

Sequence:
    - Connect-detect interrupt: a HCD_PORT_EVENT_CONNECTION becomes pending, but the port state stays
      HCD_PORT_STATE_DISCONNECTED (no debounce has run yet) and the debounce lock masks any further
      connection/disconnection interrupts
    - The mock device disconnects while the event is still unhandled: masked by the debounce lock,
      the HCD records nothing, so the pending connection event remains unverified
    - hcd_port_handle_event() runs the debounce against an empty bus: the pending event is re-interpreted
      as a disconnection and the port is put into HCD_PORT_STATE_RECOVERY

Procedure:
    - Setup the HCD and a port, power the port ON
    - The transient mock device connects, then disconnects before the debounce delay elapses
    - Wait for the port connection event, but handle it only after the mock device has disconnected
    - Check that HCD_PORT_EVENT_DISCONNECTION is returned and the port is in HCD_PORT_STATE_RECOVERY
    - Recover the port
    - Wait for the mock device to reconnect, then check the new connection is handled normally
    - Trigger a disconnection and check it is handled normally
    - Teardown port and HCD
*/
TEST_CASE("Test HCD port connection debounce failure", "[port][tinyusb_mock]")
{
    // Power ON the port. This should allow for connections to occur
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_POWER_ON));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_DISCONNECTED);
    // Wait for the transient mock device to connect
    ESP_LOGI(TAG, "Waiting for transient connection");
    TEST_HCD_EXPECT_PORT_EVENT(port_hdl, HCD_PORT_EVENT_CONNECTION);

    // Wait until the mock device has disconnected, so the debounce fails.
    // The mock device waits 3 s, then disconnects; 4 s here to be sure the disconnection happened
    vTaskDelay(pdMS_TO_TICKS(3000 + 1000));

    // The device is now disconnected, but the connection event is still unhandled (no debounce has run)

    // Handle the port event now. A failed debounce must be reported as a disconnection, with the port in the recovery state
    TEST_ASSERT_EQUAL(HCD_PORT_EVENT_DISCONNECTION, hcd_port_handle_event(port_hdl));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_RECOVERY);
    // The port must be recoverable, same as after a regular disconnection
    ESP_LOGI(TAG, "Recovering");
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_recover(port_hdl));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_NOT_POWERED);

    // Give the transient mock device time to reconnect, then check that the recovered port can connect normally
    vTaskDelay(pdMS_TO_TICKS(1000));
    (void)test_hcd_wait_for_conn(port_hdl);
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS, HS) or EOPs (for LS)

    // Trigger a disconnection and check it is handled normally after the transient case
    test_hcd_wait_for_disconn(port_hdl, true);
}

#ifdef USB_DWC_HAL_INIT_HAS_CONFIG
/*
Test Full/Low-Speed only operation on a High-Speed capable HCD port

Purpose:
    - Verify that a High-Speed USB-OTG peripheral enumerates a High-Speed device at Full Speed
      when the port is initialized with fsls_only

Procedure:
    - Teardown the default HS port from setUp
    - Initialize the same port with fsls_only
    - Trigger a connection and check that the port speed is Full Speed
    - Teardown and restore the default port for subsequent tests
*/
TEST_CASE("Test HCD port FS/LS only on HS peripheral", "[port][high_speed]")
{
#if TEST_P4_OTG11
    TEST_IGNORE_MESSAGE("FS/LS-only applies to High-Speed USB-OTG peripherals");
#endif
    // setUp initialized the port in default (HS) mode. Re-init as FS/LS only.
    test_hcd_teardown(port_hdl);
    port_hdl = NULL;

    port_hdl = test_hcd_setup_fsls_only();
    usb_speed_t port_speed = test_hcd_wait_for_conn(port_hdl);
    TEST_ASSERT_EQUAL_MESSAGE(USB_SPEED_FULL, port_speed, "FS/LS-only host enumerated a High-Speed device");
    vTaskDelay(pdMS_TO_TICKS(100));
    test_hcd_wait_for_disconn(port_hdl, true);

    test_hcd_teardown(port_hdl);
    port_hdl = test_hcd_setup();
}
#endif // USB_DWC_HAL_INIT_HAS_CONFIG

/*
Test a port sudden disconnect and port recovery

Purpose: Test that when sudden disconnection happens on an HCD port, the port will
    - Generate the HCD_PORT_EVENT_SUDDEN_DISCONN and be put into the HCD_PORT_STATE_RECOVERY state
    - Pipes can be halted and flushed after a port error

Procedure:
    - Setup the HCD and a port
    - Trigger a port connection
    - Create a default pipe
    - Start transfers but trigger a disconnect after a short delay
    - Check that HCD_PORT_EVENT_SUDDEN_DISCONN event is generated. Handle that port event.
    - Check that the default pipe remains in the HCD_PIPE_STATE_ACTIVE after the port error.
    - Check that the default pipe can be halted.
    - Check that the default pipe can be flushed, a HCD_PIPE_EVENT_URB_DONE event should be generated
    - Check that all URBs can be dequeued.
    - Free default pipe
    - Recover the port
    - Trigger connection and disconnection again (to make sure the port works post recovery)
    - Teardown port and HCD
*/

TEST_CASE("Test HCD port sudden disconnect", "[port][low_speed][full_speed][high_speed]")
{
    usb_speed_t port_speed = test_hcd_wait_for_conn(port_hdl);  // Trigger a connection
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS, HS) or EOPs (for LS)

    // Allocate some URBs and initialize their data buffers with control transfers
    hcd_pipe_handle_t default_pipe = test_hcd_pipe_alloc(port_hdl, NULL, TEST_DEV_ADDR, port_speed); // Create a default pipe (using a NULL EP descriptor)
    urb_t *urb_list[NUM_URBS];
    for (int i = 0; i < NUM_URBS; i++) {
        urb_list[i] = test_hcd_alloc_urb(0, URB_DATA_BUFF_SIZE);
        // Initialize with a "Get Config Descriptor request"
        urb_list[i]->transfer.num_bytes = sizeof(usb_setup_packet_t) + TRANSFER_MAX_BYTES;
        USB_SETUP_PACKET_INIT_GET_CONFIG_DESC((usb_setup_packet_t *)urb_list[i]->transfer.data_buffer, 0, TRANSFER_MAX_BYTES);
        urb_list[i]->transfer.context = (void *)0xDEADBEEF;
    }

    // Enqueue URBs but immediately trigger a disconnect
    ESP_LOGI(TAG, "Enqueuing URBs");
    for (int i = 0; i < NUM_URBS; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, hcd_urb_enqueue(default_pipe, urb_list[i]));
    }
    // Add a short delay to let the transfers run for a bit
    esp_rom_delay_us(POST_ENQUEUE_DELAY_US);
    // Power-off the port to trigger a disconnection
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_POWER_OFF));
    // Disconnect event should have occurred. Handle the port event
    TEST_HCD_EXPECT_PORT_EVENT(port_hdl, HCD_PORT_EVENT_DISCONNECTION);
    TEST_ASSERT_EQUAL(HCD_PORT_EVENT_DISCONNECTION, hcd_port_handle_event(port_hdl));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_RECOVERY);
    ESP_LOGI(TAG, "Sudden disconnect");

    // We should be able to halt then flush the pipe
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_ACTIVE);
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_HALT));
    ESP_LOGI(TAG, "Pipe halted");
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_HALTED);
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_FLUSH));
    TEST_HCD_EXPECT_PIPE_EVENT(default_pipe, HCD_PIPE_EVENT_URB_DONE);
    ESP_LOGI(TAG, "Pipe flushed");

    // Dequeue URBs
    for (int i = 0; i < NUM_URBS; i++) {
        urb_t *urb = hcd_urb_dequeue(default_pipe);
        TEST_ASSERT_EQUAL(urb_list[i], urb);
        TEST_ASSERT(urb->transfer.status == USB_TRANSFER_STATUS_COMPLETED || urb->transfer.status == USB_TRANSFER_STATUS_NO_DEVICE);
        if (urb->transfer.status == USB_TRANSFER_STATUS_COMPLETED) {
            // We must have transmitted at least the setup packet, but device may return less than bytes requested
            TEST_ASSERT_GREATER_OR_EQUAL(sizeof(usb_setup_packet_t), urb->transfer.actual_num_bytes);
            TEST_ASSERT_LESS_OR_EQUAL(urb->transfer.num_bytes, urb->transfer.actual_num_bytes);
        } else {
            // A failed transfer should 0 actual number of bytes transmitted
            TEST_ASSERT_EQUAL(0, urb->transfer.actual_num_bytes);
        }
        TEST_ASSERT_EQUAL(0xDEADBEEF, urb->transfer.context);
    }
    // Free URB list and pipe
    for (int i = 0; i < NUM_URBS; i++) {
        test_hcd_free_urb(urb_list[i]);
    }
    test_hcd_pipe_free(default_pipe);

    // Recover the port should return to the to NOT POWERED state
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_recover(port_hdl));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_NOT_POWERED);

    // Recovered port should be able to connect and disconnect again
    test_hcd_wait_for_conn(port_hdl);
    test_hcd_wait_for_disconn(port_hdl, false);
}

/*
Test port suspend and resume with active pipes

Purpose:
    - Test port suspend and resume procedure
    - When suspending, the pipes should be halted before suspending the port
    - When resuming, the pipes should remain in the halted state

Procedure:
    - Setup the HCD and a port
    - Trigger a port connection
    - Create a default pipe
    - Test that port can't be suspended with an active pipe
    - Ping a device (send get configuration descriptor transfer)
    - Halt the default pipe after a short delay
    - Suspend the port
    - Resume the port
    - Check that all the pipe is still halted
    - Ping a device
    - Cleanup default pipe
    - Trigger disconnection and teardown
*/
TEST_CASE("Test HCD port suspend and resume", "[port][low_speed][full_speed][high_speed]")
{
    usb_speed_t port_speed = test_hcd_wait_for_conn(port_hdl);  // Trigger a connection
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS, HS) or EOPs (for LS)

    // Allocate some URBs and initialize their data buffers with control transfers
    hcd_pipe_handle_t default_pipe = test_hcd_pipe_alloc(port_hdl, NULL, TEST_DEV_ADDR, port_speed); // Create a default pipe (using a NULL EP descriptor)

    urb_t *urb = test_hcd_alloc_urb(0, URB_DATA_BUFF_SIZE);
    test_hcd_ping_device(default_pipe, urb);

    // Test that suspending the port now fails as there is an active pipe
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, hcd_port_command(port_hdl, HCD_PORT_CMD_SUSPEND));

    // Halt the default pipe before suspending
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_ACTIVE);
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_HALT));
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_HALTED);

    // Suspend the port
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_SUSPEND));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_SUSPENDED);
    ESP_LOGI(TAG, "Suspended");
    vTaskDelay(pdMS_TO_TICKS(100)); // Give some time for bus to remain suspended

    // Resume the port
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_RESUME));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_ENABLED);
    ESP_LOGI(TAG, "Resumed");

    // Clear the default pipe's halt
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_CLEAR));
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_ACTIVE);
    vTaskDelay(pdMS_TO_TICKS(100)); // Give some time for resumed URBs to complete

    test_hcd_ping_device(default_pipe, urb);
    test_hcd_free_urb(urb);
    test_hcd_pipe_free(default_pipe);
    // Cleanup
    test_hcd_wait_for_disconn(port_hdl, false);
}

/*
Test port suspend and resume sudden disconnect

Purpose:
    - Test port suspend and resume procedure with sudden disconnect
    - When suspended, the port must react to power off command by disconnecting a device
    - When no device is connected, the port must NOT allow to enter and exit the suspended state
    - Test exiting suspend state through device disconnect

Procedure:
    - Setup the HCD and a port
    - Trigger a port connection
    - Create a default pipe
    - Ping a device (send get configuration descriptor transfer)
    - Halt the default pipe after a short delay
    - Suspend the port
    - Power off the port and recover the port
    - Try to Suspend and Resume the port with no devices connected
    - Trigger connection and disconnection again (to make sure the port works post recovery)
    - Trigger connection again (to make sure the port works post recovery)
    - Ping a device
    - Trigger disconnection and cleanup
    - Teardown port and HCD
*/
TEST_CASE("Test HCD port suspend and resume sudden disconnect", "[port][low_speed][full_speed][high_speed]")
{
    usb_speed_t port_speed = test_hcd_wait_for_conn(port_hdl);  // Trigger a connection
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS, HS) or EOPs (for LS)

    // Allocate some URBs and initialize their data buffers with control transfers
    hcd_pipe_handle_t default_pipe = test_hcd_pipe_alloc(port_hdl, NULL, TEST_DEV_ADDR, port_speed); // Create a default pipe (using a NULL EP descriptor)

    urb_t *urb = test_hcd_alloc_urb(0, URB_DATA_BUFF_SIZE);
    test_hcd_ping_device(default_pipe, urb);

    // Halt the default pipe before suspending
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_ACTIVE);
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_HALT));
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_HALTED);

    // Suspend the port
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_SUSPEND));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_SUSPENDED);
    ESP_LOGI(TAG, "Suspended");
    vTaskDelay(pdMS_TO_TICKS(100)); // Give some time for bus to remain suspended

    // Power-off the port to trigger a disconnection
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_POWER_OFF));
    // Disconnect event should have occurred. Handle the port event
    TEST_HCD_EXPECT_PORT_EVENT(port_hdl, HCD_PORT_EVENT_DISCONNECTION);
    TEST_ASSERT_EQUAL(HCD_PORT_EVENT_DISCONNECTION, hcd_port_handle_event(port_hdl));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_RECOVERY);
    ESP_LOGI(TAG, "Sudden disconnect");

    // Free the pipe and its urb, to be able to recover the port
    test_hcd_free_urb(urb);
    test_hcd_pipe_free(default_pipe);
    // Recover the port should return to the NOT POWERED state
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_recover(port_hdl));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_NOT_POWERED);

    // Check, that the port can NOT be suspended/resumed with no device connected
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, hcd_port_command(port_hdl, HCD_PORT_CMD_SUSPEND));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, hcd_port_command(port_hdl, HCD_PORT_CMD_RESUME));

    // Recovered port should be able to connect again
    port_speed = test_hcd_wait_for_conn(port_hdl);
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS, HS) or EOPs (for LS)

    // Allocate some URBs and initialize their data buffers with control transfers
    default_pipe = test_hcd_pipe_alloc(port_hdl, NULL, TEST_DEV_ADDR, port_speed); // Create a default pipe (using a NULL EP descriptor)
    urb = test_hcd_alloc_urb(0, URB_DATA_BUFF_SIZE);
    test_hcd_ping_device(default_pipe, urb);

    test_hcd_free_urb(urb);
    test_hcd_pipe_free(default_pipe);
    test_hcd_wait_for_disconn(port_hdl, false);
}

/*
Test port suspend and resume with port reset

Purpose:
    - Test port suspend and resume procedure with port reset
    - When suspended, the port must react to reset command
    - Test exiting suspend state through port reset

Procedure:
    - Setup the HCD and a port
    - Trigger a port connection
    - Create a default pipe
    - Ping a device (send get configuration descriptor transfer)
    - Halt the default pipe
    - Suspend the port
    - Reset and recover the port
    - Ping a device
    - Trigger disconnection and cleanup
    - Teardown port and HCD
*/
TEST_CASE("Test HCD port suspend and resume port reset", "[port][low_speed][full_speed][high_speed]")
{
    usb_speed_t port_speed = test_hcd_wait_for_conn(port_hdl);  // Trigger a connection
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS, HS) or EOPs (for LS)

    // Allocate some URBs and initialize their data buffers with control transfers
    hcd_pipe_handle_t default_pipe = test_hcd_pipe_alloc(port_hdl, NULL, TEST_DEV_ADDR, port_speed); // Create a default pipe (using a NULL EP descriptor)
    urb_t *urb = test_hcd_alloc_urb(0, URB_DATA_BUFF_SIZE);
    test_hcd_ping_device(default_pipe, urb);

    // Halt the default pipe before suspending
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_ACTIVE);
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_HALT));
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_HALTED);

    // Suspend the port
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_SUSPEND));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_SUSPENDED);
    ESP_LOGI(TAG, "Suspended");
    vTaskDelay(pdMS_TO_TICKS(100)); // Give some time for bus to remain suspended

    // Reset the port
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_RESET));
    ESP_LOGI(TAG, "Port reset");

    // Port should be in enabled state, and the default pipe still halted
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_ENABLED);
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_HALTED);
    // Clear the pipe
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_CLEAR));
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_ACTIVE);

    test_hcd_ping_device(default_pipe, urb);

    test_hcd_free_urb(urb);
    test_hcd_pipe_free(default_pipe);
    test_hcd_wait_for_disconn(port_hdl, false);
}

/*
Test HCD port disable and disconnection

Purpose:
    - Test that the port disable command works correctly
    - Check that port can only be disabled when pipes have been halted
    - Check that a disconnection after port disable still triggers a HCD_PORT_EVENT_DISCONNECTION event

Procedure:
    - Setup HCD, a default pipe, and multiple URBs
    - Start transfers
    - Halt the default pipe after a short delay
    - Check that port can be disabled
    - Flush the default pipe and cleanup the default pipe
    - Check that a disconnection still works after disable
    - Teardown
*/
TEST_CASE("Test HCD port disable", "[port][low_speed][full_speed][high_speed]")
{
    usb_speed_t port_speed = test_hcd_wait_for_conn(port_hdl);  // Trigger a connection
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS, HS) or EOPs (for LS)

    // Allocate some URBs and initialize their data buffers with control transfers
    hcd_pipe_handle_t default_pipe = test_hcd_pipe_alloc(port_hdl, NULL, TEST_DEV_ADDR, port_speed); // Create a default pipe (using a NULL EP descriptor)
    urb_t *urb_list[NUM_URBS];
    for (int i = 0; i < NUM_URBS; i++) {
        urb_list[i] = test_hcd_alloc_urb(0, URB_DATA_BUFF_SIZE);
        // Initialize with a "Get Config Descriptor request"
        urb_list[i]->transfer.num_bytes = sizeof(usb_setup_packet_t) + TRANSFER_MAX_BYTES;
        USB_SETUP_PACKET_INIT_GET_CONFIG_DESC((usb_setup_packet_t *)urb_list[i]->transfer.data_buffer, 0, TRANSFER_MAX_BYTES);
        urb_list[i]->transfer.context = (void *)0xDEADBEEF;
    }

    // Enqueue URBs but immediately disable the port
    ESP_LOGI(TAG, "Enqueuing URBs");
    for (int i = 0; i < NUM_URBS; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, hcd_urb_enqueue(default_pipe, urb_list[i]));
        // Add a short delay to let the transfers run for a bit
        esp_rom_delay_us(POST_ENQUEUE_DELAY_US);
    }

    // Halt the default pipe before suspending
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_ACTIVE);
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_HALT));
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_HALTED);

    // Check that port can be disabled
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_DISABLE));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_DISABLED);
    ESP_LOGI(TAG, "Disabled");

    // Flush pipe
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_FLUSH));
    // Dequeue URBs
    for (int i = 0; i < NUM_URBS; i++) {
        urb_t *urb = hcd_urb_dequeue(default_pipe);
        TEST_ASSERT_EQUAL(urb_list[i], urb);
        TEST_ASSERT(urb->transfer.status == USB_TRANSFER_STATUS_COMPLETED ||    // The transfer completed before the pipe halted
                    urb->transfer.status == USB_TRANSFER_STATUS_CANCELED ||     // The transfer was stopped mid-way by the halt
                    urb->transfer.status == USB_TRANSFER_STATUS_NO_DEVICE);     // The transfer was never started
        if (urb->transfer.status == USB_TRANSFER_STATUS_COMPLETED) {
            // We must have transmitted at least the setup packet, but device may return less than bytes requested
            TEST_ASSERT_GREATER_OR_EQUAL(sizeof(usb_setup_packet_t), urb->transfer.actual_num_bytes);
            TEST_ASSERT_LESS_OR_EQUAL(urb->transfer.num_bytes, urb->transfer.actual_num_bytes);
        } else {
            // A failed transfer should 0 actual number of bytes transmitted
            TEST_ASSERT_EQUAL(0, urb->transfer.actual_num_bytes);
        }
        TEST_ASSERT_EQUAL(0xDEADBEEF, urb->transfer.context);
    }

    // Free URB list and pipe
    for (int i = 0; i < NUM_URBS; i++) {
        test_hcd_free_urb(urb_list[i]);
    }
    test_hcd_pipe_free(default_pipe);

    // Trigger a disconnection and cleanup
    test_hcd_wait_for_disconn(port_hdl, true);
}

/*
Test HCD port command bailout

Purpose:
    - Test that if the a port's state changes whilst a command is being executed, the port command should return
       ESP_ERR_INVALID_RESPONSE

Procedure:
    - Setup HCD and wait for connection
    - Suspend the port
    - Resume the port but trigger a disconnect from another thread during the resume command
    - Check that port command returns ESP_ERR_INVALID_RESPONSE
*/

static void concurrent_task(void *arg)
{
    SemaphoreHandle_t sync_sem = (SemaphoreHandle_t) arg;
    xSemaphoreTake(sync_sem, portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(10));  // Give a short delay let reset command start in main thread
    // Power-off the port to trigger a disconnection
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_POWER_OFF));
    vTaskDelay(portMAX_DELAY);  // Block forever and wait to be deleted
}

TEST_CASE("Test HCD port command bailout", "[port][low_speed][full_speed][high_speed]")
{
    test_hcd_wait_for_conn(port_hdl);  // Trigger a connection
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS, HS) or EOPs (for LS)

    // Create task to run port commands concurrently
    SemaphoreHandle_t sync_sem = xSemaphoreCreateBinary();
    TaskHandle_t task_handle;
    TEST_ASSERT_NOT_NULL(sync_sem);
    TEST_ASSERT_EQUAL(pdTRUE, xTaskCreatePinnedToCore(concurrent_task, "tsk", 4096, (void *) sync_sem, uxTaskPriorityGet(NULL) + 1, &task_handle, 0));

    // Suspend the device
    ESP_LOGI(TAG, "Suspending");
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_SUSPEND));
    vTaskDelay(pdMS_TO_TICKS(20)); // Short delay for device to enter suspend state

    // Attempt to resume the port. But the concurrent task should override this with a disconnection event
    ESP_LOGI(TAG, "Attempting to resume");
    xSemaphoreGive(sync_sem);   // Trigger concurrent task
    vTaskDelay(pdMS_TO_TICKS(20)); // Short delay for concurrent task to trigger disconnection
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, hcd_port_command(port_hdl, HCD_PORT_CMD_RESUME));

    // Check that concurrent task triggered a sudden disconnection
    TEST_HCD_EXPECT_PORT_EVENT(port_hdl, HCD_PORT_EVENT_DISCONNECTION);
    TEST_ASSERT_EQUAL(HCD_PORT_EVENT_DISCONNECTION, hcd_port_handle_event(port_hdl));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_RECOVERY);

    // Cleanup task and semaphore
    vTaskDelay(pdMS_TO_TICKS(10)); // Short delay for concurrent task finish running
    vTaskDelete(task_handle);
    vSemaphoreDelete(sync_sem);
}

/*
Test HCD port remote wakeup

Purpose:
    - Test that the HCD_PORT_EVENT_REMOTE_WAKEUP is triggered as the device starts remote wakeup signaling
    - Test that usb host can enable and disable and read current status of remote wakeup feature on a device

Procedure:
    - Setup HCD, a default pipe, and multiple URBs
    - Check current status of the remote wakeup feature, enable it and check again
    - Halt the default pipe, suspend the root port and expect port event
    - Manually generate remote wakeup from connected device (button press on keyboard or other remote wakeup capable device)
    - Expect HCD_PORT_EVENT_REMOTE_WAKEUP event
    - Take over the resume signaling, by resuming the root port
    - Check current status of the remote wakeup feature, disable it and check again
    - Teardown
*/
TEST_CASE("Test HCD port remote wakeup", "[port][low_speed][full_speed][high_speed][ignore]")
{
    usb_speed_t port_speed = test_hcd_wait_for_conn(port_hdl);  // Trigger a connection
    vTaskDelay(pdMS_TO_TICKS(100)); // Short delay send of SOF (for FS) or EOPs (for LS)

    hcd_pipe_handle_t default_pipe = test_hcd_pipe_alloc(port_hdl, NULL, 0, port_speed); // Create a default pipe (using a NULL EP descriptor)
    urb_t *get_status_urb = test_hcd_alloc_urb(0, URB_DATA_BUFF_SIZE);
    urb_t *set_feature_urb = test_hcd_alloc_urb(0, URB_DATA_BUFF_SIZE);

    // Enable and check remote wake-up feature
    TEST_ASSERT_EQUAL_MESSAGE(false, test_hcd_remote_wake_check(default_pipe, get_status_urb), "Remote wake-up is enabled, but expected to be disabled");
    test_hcd_remote_wake_enable(default_pipe, set_feature_urb, true);
    TEST_ASSERT_EQUAL_MESSAGE(true, test_hcd_remote_wake_check(default_pipe, get_status_urb), "Remote wake-up is disabled, but expected to be enabled");

    // Halt the default pipe before suspending
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_ACTIVE);
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_HALT));
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_HALTED);

    // Suspend the port
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_SUSPEND));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_SUSPENDED);
    ESP_LOGI(TAG, "Root port suspended");
    ESP_LOGI(TAG, "Do the remote wakeup on the connected USB device (Keyboard button press)");

    // Expect remote wakeup event from the device
    TEST_HCD_EXPECT_PORT_EVENT(port_hdl, HCD_PORT_EVENT_REMOTE_WAKEUP);
    TEST_ASSERT_EQUAL(HCD_PORT_EVENT_REMOTE_WAKEUP, hcd_port_handle_event(port_hdl));
    ESP_LOGI(TAG, "Remote wake-up detected");

    // Resume the port
    TEST_ASSERT_EQUAL(ESP_OK, hcd_port_command(port_hdl, HCD_PORT_CMD_RESUME));
    TEST_HCD_EXPECT_PORT_STATE(port_hdl, HCD_PORT_STATE_ENABLED);
    ESP_LOGI(TAG, "Resumed");

    // Clear the pipe after the port has been resumed
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_HALTED);
    TEST_ASSERT_EQUAL(ESP_OK, hcd_pipe_command(default_pipe, HCD_PIPE_CMD_CLEAR));
    TEST_HCD_EXPECT_PIPE_STATE(default_pipe, HCD_PIPE_STATE_ACTIVE);

    // Check the current wake-up status, (issue transfer to ping the device)
    TEST_ASSERT_EQUAL_MESSAGE(true, test_hcd_remote_wake_check(default_pipe, get_status_urb), "Remote wake-up is disabled, but expected to be enabled");
    test_hcd_remote_wake_enable(default_pipe, set_feature_urb, false);
    TEST_ASSERT_EQUAL_MESSAGE(false, test_hcd_remote_wake_check(default_pipe, get_status_urb), "Remote wake-up is enabled, but expected to be disabled");

    // Cleanup
    test_hcd_pipe_free(default_pipe);
    test_hcd_free_urb(get_status_urb);
    test_hcd_free_urb(set_feature_urb);
    test_hcd_wait_for_disconn(port_hdl, false);
}
