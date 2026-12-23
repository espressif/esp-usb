# Changelog for USB Host Library

All notable changes to this component will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.7.0] - 2026-12-16

### Added

- Added a global client-event handling mode selection in Kconfig, allowing applications to choose between per-client handling and one shared handling path for all clients.
- Added `usb_host_common_clients_handle_events()` so applications can drive all registered clients from one task when `CONFIG_USB_HOST_CLIENT_EVENT_HANDLING_ALL_CLIENTS` is enabled.
- Added `CONFIG_USB_HOST_ISR_HANDLER_IN_IRAM` (disabled by default) to place the USB Host interrupt handler, the functions it calls, including the USB-DWC HAL interrupt functions in IRAM.

### Fixed

- Fixed the reset recovery delay of external hub ports (`CONFIG_USB_HOST_EXT_PORT_RESET_RECOVERY_DELAY_MS`) starting when the port reset was requested instead of when the hub ended the reset, so a device that needs its recovery time failed enumeration (https://github.com/espressif/esp-usb/issues/687).
- Fixed bInterval range check for HS interrupt pipes, restraining the interval to 1..16.
- Fixed over-reported `actual_num_bytes` for interrupt IN transfers. The software channel halt is asynchronous, so QTDs following a short packet can still execute and receive the device's next data, which was then counted as part of the transfer (https://github.com/espressif/esp-usb/issues/663).
- Fixed isochronous transfers losing their first packet (`USB_TRANSFER_STATUS_SKIPPED`) on High-Speed ports: the HCD interrupt handler is now placed in RAM, so it enables the channel for the next transfer in time (https://github.com/espressif/esp-usb/issues/654).
- Fixed a skipped stage being treated as failed in `set_next_stage()` in `enum.c` when the stage before it was an allowed fail.
- Fixed an assertion in the External Port Driver when the parent Hub fails the port-handling completion notification, seen on root port power loss while external Hub ports are being handled (https://github.com/espressif/esp-usb/issues/677).

## [1.6.1] - 2026-11-13

### Added

- Added public API for resetting host channel data toggle. This is used together with ClearFeature(ENDPOINT_HALT) request from class drivers during device's EP recovery.

### Fixed

- Fixed a device object and HCD channel leak when the enumeration filter rejects a device connected through an external hub (https://github.com/espressif/esp-usb/pull/590).
- Fixed possible OOB read during string descriptor print
- Fixed an assertion in `_buffer_parse()` when a channel error interrupt arrives with no buffer executing, seen on device disconnect on ESP32-P4
- Fixed an assertion in `device_release()` when an external Hub is disconnected while one of its control transfers is in flight

## [1.6.0] - 2026-10-05

### Added

- Added DWC2 internal DMA access to the external RAM for ESP32-S31. The option already exists for the ESP32-P4, extending it for the ESP32-S31. The option is configurable via Kconfig.
- Added `usb_host_config_t.fsls_only` so High-Speed USB-OTG peripherals can operate as Full/Low-Speed only hosts. Set this field when calling `usb_host_install()`.
- Added check for maximum transfer size, per transfer type, when enqueuing an URB

### Fixed

- Fixed cache sync for IN data buffer for transfer lengths nearing to the transfer limits
- Fixed a race that could trigger an assertion when closing a device immediately after its control transfer completion callback.
- Fixed an assertion in `device_release()` when an external Hub is disconnected while one of its control transfers is in flight
- Fixed a use-after-free of an external Hub disconnected while a device on one of its ports is still waiting to be recycled
- Fixed an external Hub held for good by a port whose device the Hub Driver could not add
- Fixed an abort when the root port is powered off while its disconnected device is still being freed, and when it is powered off with a port event not yet handled
- Fixed a root port that stayed in recovery, refusing every power-on, after losing a device that was never added or was already freed

## [1.5.0] - 2026-06-16

### Changed

- This component now requires ESP-IDF version >= 5.5.3

### Added

- Automatic root-port suspend before light sleep when `esp_light_sleep_start()` is called (https://github.com/espressif/esp-usb/pull/445), configurable in menuconfig via `CONFIG_ESP_SLEEP_EVENT_CALLBACKS`
- Added `USB_HOST_CLIENT_EVENT_DEV_REMOVED` and the `notify_dev_removed` client flag so clients can monitor removal of devices they have not opened.

## [1.4.1] - 2026-05-29

### Fixed

- Fixed race between root port disconnect handling and device recycle path that could abort with `ESP_ERR_NOT_FOUND` from `dev_tree_node_dev_gone()` (https://github.com/espressif/esp-idf/issues/18366)
- List also suspended devices in `usb_host_device_addr_list_fill()` function

## [1.4.0] - 2026-04-02

### Added

- Add ESP32-S31 to supported targets

### Fixed

- Fixed possible out-of-bounds read in `usb_parse_next_descriptor()` in case of malicious Configuration descriptor

## [1.3.0] - 2026-03-04

### Added

- USB Dual Host support on ESP32-P4

### Fixed

- Various security fixes

## [1.2.0] - 2026-02-05

### Added

- Device initiated remote wakeup (https://github.com/espressif/esp-usb/pull/298)

### Fixed

- Fixed deadlock that prevented closing devices from high priority tasks (https://github.com/espressif/esp-idf/issues/17707)

## [1.1.0] - 2025-12-04

### Added

- Global suspend/resume (https://github.com/espressif/esp-usb/pull/275)

### Fixed

- Hardware FIFO size biasing Kconfig now shows allocation formulas instead of chip-specific examples

## [1.0.1] - 2025-10-16

### Fixed

- Compatibility with esp-idf 5.5 and 5.4 releases (https://github.com/espressif/esp-usb/pull/273)
- Printing of High Speed periodic endpoint descriptor now also shows additional transactions in microframe (https://github.com/espressif/esp-usb/pull/282)

## [1.0.0] - 2025-09-18

- First release: taken from usb component present in esp-idf at commit [`166269f`](https://github.com/espressif/esp-idf/commit/166269fb9338607aa9726ecc4ea2d1763de31f0e)
