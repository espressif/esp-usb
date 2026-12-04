/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include "ext_port.h"

typedef enum {
    RECYCLE_PORT_PRESENT = 0,
    RECYCLE_PORT_IS_GONE
} test_recycle_flag_t;

typedef enum {
    GONE_DEVICE_PRESENT = 0,
    GONE_DEVICE_NOT_PRESENT
} test_gone_flag_t;

/**
 * @brief External Port setup test
 * Create queues for events/callbacks and install External Port driver
 */
void test_ext_port_setup(void);

/**
 * @brief External Port teardown test
 * Uninstall External Port driver and delete queues
 */
void test_ext_port_teardown(void);

/**
 * @brief Configure the hub request callback to fail parent requests of the given type
 *
 * Matching requests are still queued, but the callback answers them with the given error
 * instead of ESP_OK. Pass ESP_OK to answer all requests successfully again.
 * Resets the failed request counter.
 *
 * @param[in] type Parent request type to fail
 * @param[in] ret Error to answer the matching requests with
 */
void test_ext_port_set_hub_request_fail(ext_port_parent_request_type_t type, esp_err_t ret);

/**
 * @brief Get the number of parent requests answered with the injected error
 *
 * @return Number of matching requests failed since the last test_ext_port_set_hub_request_fail() call
 */
int test_ext_port_get_hub_request_fail_count(void);

/**
 * @brief Create External Port
 *
 * Creates the port.
 * Verifies that creating new port triggers the process request callback.
 * Verifies that processing newly added port requires the Get Port Status request on the parent hub.
 *
 * @param[in] config External Port configuration
 * @return
 *    - External Port handle if port is created successfully
 */
ext_port_hdl_t test_ext_port_new(ext_port_config_t *config);

/**
 * @brief Test power on the Port
 *
 * Requests actual port status from parent hub.
 * Set status to the External Port Driver.
 * Verifies that setting the port status triggers the process request callback.
 * Verifies that processing the port after setting the status triggers the Get Port Status request on the parent hub.
 *
 * @param[in] port1 Port number
 * @param[in] port_hdl External Port handle
 */
void test_ext_port_power_on(uint8_t port1, ext_port_hdl_t port_hdl);

/**
 * @brief Test Port disconnected
 *
 * Handles the port that doesn't have a connection.
 *
 * @param[in] port1 Port number
 * @param[in] port_hdl External Port handle
 */
void test_ext_port_disconnected(uint8_t port1, ext_port_hdl_t port_hdl);

/**
 * @brief Test External Port connected
 *
 * Handles the port that has a connection
 *
 * @param[in] port1 Port number
 * @param[in] port_hdl External Port handle
 * @return
 *    - usb_speed_t Port speed
 */
usb_speed_t test_ext_port_connected(uint8_t port1, ext_port_hdl_t port_hdl);

/**
 * @brief Test External Port imitate disconnection
 *
 * Imitates the port disconnection via sending changed status to the External Port Driver
 *
 * @param[in] port1 Port number
 * @param[in] port_hdl External Port handle
 */
void test_ext_port_imitate_disconnection(uint8_t port1, ext_port_hdl_t port_hdl);

/**
 * @brief Test External Port disable
 *
 * @param[in] port1 Port number
 * @param[in] port_hdl External Port handle
 */
void test_ext_port_disable(uint8_t port1, ext_port_hdl_t port_hdl);

/**
 * @brief Test External Port recycle
 *
 * @param[in] port_hdl External Port handle
 * @param[in] flag Device presence
 */
void test_ext_port_gone(ext_port_hdl_t port_hdl, test_gone_flag_t flag);

/**
 * @brief Test External Port delete
 *
 * @param[in] port_hdl External Port handle
 */
void test_ext_port_delete(ext_port_hdl_t port_hdl);

/**
 * @brief Test External Port recycle
 *
 * @param[in] port_hdl External Port handle
 * @param[in] flag Port recycle flag
 */
void test_ext_port_recycle(ext_port_hdl_t port_hdl, test_recycle_flag_t flag);
