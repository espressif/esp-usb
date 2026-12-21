/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "tinyusb.h"

/**
 * @brief Test device setup
 */
void test_device_setup(void);

/**
 * @brief Test device release
 */
void test_device_release(void);

/**
 * @brief Test device wait
 *
 * Waits the tusb_mount_cb() which indicates the device connected to the Host and enumerated.
 */
void test_device_wait(void);

/**
 * @brief Wait for the device attachment without asserting the result
 *
 * @param[in] timeout_ms Timeout in milliseconds
 * @return true if the device attached within the timeout, false otherwise
 */
bool test_device_wait_attach(uint32_t timeout_ms);

/**
 * @brief TinyUSB callback for device mount.
 *
 * @note
 * For Linux-based Hosts: Reflects the SetConfiguration() request from the Host Driver.
 * For Win-based Hosts: SetConfiguration() request is present only with available Class in device descriptor.
 */
void test_device_event_handler(tinyusb_event_t *event, void *arg);
