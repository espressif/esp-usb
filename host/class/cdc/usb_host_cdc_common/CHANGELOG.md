# Changelog for USB Host CDC-COMMON driver

All notable changes to this component will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- Added support for `CONFIG_USB_HOST_CLIENT_EVENT_HANDLING_ALL_CLIENTS`: no private client task is created, and blocking APIs called from the shared event task handle client events while they wait.

### Fixed

- Synchronize endpoint data toggles before starting transfers when opening an interface, preventing packet loss after reopening.

## [1.0.0] - 2026-08-05

- Initial version
