/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cstdint>
#include <string>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "esp_bit_defs.h"
#include "sdkconfig.h"
#include "usb/usb_host.h"

extern "C" {
#include "Mockenum.h"
#include "Mockhub.h"
#include "Mockusbh.h"

    static usbh_event_cb_t s_usbh_event_cb;
    static void *s_usbh_event_cb_arg;

    static esp_err_t usbh_install_capture_cb(const usbh_config_t *usbh_config, int cmock_num_calls)
    {
        (void)cmock_num_calls;
        s_usbh_event_cb = usbh_config->event_cb;
        s_usbh_event_cb_arg = usbh_config->event_cb_arg;
        return ESP_OK;
    }

    static void client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
    {
        (void)event_msg;
        (void)arg;
    }

} // extern "C"

namespace {

class HostClientFixture {
public:
    HostClientFixture()
    {
        s_usbh_event_cb = nullptr;
        s_usbh_event_cb_arg = nullptr;

        // skip_phy_setup skips usb_new_phy() / usb_del_phy(). USBH, Enum, and Hub stay mocked.
        usb_host_config_t config = {};
        config.skip_phy_setup = true;
        config.intr_flags = 1;
        config.peripheral_map = BIT0;

        usbh_install_ExpectAnyArgsAndReturn(ESP_OK);
        usbh_install_AddCallback(usbh_install_capture_cb);
        enum_install_ExpectAnyArgsAndReturn(ESP_OK);
        hub_install_ExpectAnyArgsAndReturn(ESP_OK);
        hub_root_start_ExpectAndReturn(ESP_OK);

        REQUIRE(ESP_OK == usb_host_install(&config));
        installed = true;
        // Tests invoke the captured USBH event callback to enqueue client events.
        REQUIRE(s_usbh_event_cb != nullptr);
    }

    ~HostClientFixture()
    {
        if (!installed) {
            return;
        }
        hub_root_stop_ExpectAndReturn(ESP_OK);
        hub_uninstall_ExpectAndReturn(ESP_OK);
        enum_uninstall_ExpectAndReturn(ESP_OK);
        usbh_uninstall_ExpectAndReturn(ESP_OK);
        CHECK(ESP_OK == usb_host_uninstall());
    }

    bool installed = false;
};

} // namespace

TEST_CASE_METHOD(HostClientFixture, "USB Host client register and deregister", "[usb_host][client]")
{
    // Generic clients, no class driver. The same sequence runs in per-client
    // mode and in common mode.
    usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 4,
        .flags = {
            .notify_dev_removed = 0,
            .reserved31 = 0,
        },
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = nullptr,
        },
    };
    // With three clients, NO_CLIENTS must stay clear while clients remain and
    // appear only when the last client deregisters, in either event-handling mode.
    constexpr int client_count = 3;
    usb_host_client_handle_t clients[client_count] = {};

    for (int i = 0; i < client_count; i++) {
        REQUIRE(ESP_OK == usb_host_client_register(&client_config, &clients[i]));
        REQUIRE(clients[i] != nullptr);
    }

    for (int i = 0; i < client_count - 1; i++) {
        REQUIRE(ESP_OK == usb_host_client_deregister(clients[i]));
        uint32_t event_flags = 0;
        REQUIRE(ESP_OK == usb_host_lib_handle_events(0, &event_flags));
        REQUIRE(event_flags == 0);
    }

    REQUIRE(ESP_OK == usb_host_client_deregister(clients[client_count - 1]));

    // Deregistering the last client sets USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS in
    // lib_event_flags. usb_host_uninstall() requires lib_event_flags == 0, so
    // usb_host_lib_handle_events() must clear it before teardown.
    uint32_t event_flags = 0;
    REQUIRE(ESP_OK == usb_host_lib_handle_events(0, &event_flags));
    REQUIRE(event_flags == USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS);
}

/* Two devices of one client, each with a claimed interface and an interrupt IN transfer in flight. USBH is mocked: device
 * i has address i + 1 and one endpoint */
namespace {

constexpr int gone_device_count = 2;

// Configuration with one interface and one interrupt IN endpoint
const uint8_t gone_config_desc[] = {
    0x09, 0x02, 0x19, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32, // Configuration
    0x09, 0x04, 0x00, 0x00, 0x01, 0x03, 0x00, 0x00, 0x00, // Interface 0
    0x07, 0x05, 0x81, 0x03, 0x08, 0x00, 0x0A,             // Endpoint 0x81
};

struct gone_device {
    usb_device_handle_t hdl;
    usbh_ep_config_t ep_config;
    urb_t *retired_urb; // What usbh_ep_dequeue_urb() returns next
};

struct {
    gone_device devices[gone_device_count];
    usb_host_client_handle_t client;
    std::vector<std::string> order;
    std::vector<esp_err_t> release_results;
} s_gone;

usb_device_handle_t gone_dev_hdl(int index)
{
    return reinterpret_cast<usb_device_handle_t>(&s_gone.devices[index]);
}

usbh_ep_handle_t gone_ep_hdl(int index)
{
    return reinterpret_cast<usbh_ep_handle_t>(&s_gone.devices[index].ep_config);
}

int gone_index(const void *hdl)
{
    for (int i = 0; i < gone_device_count; i++) {
        if (hdl == gone_dev_hdl(i) || hdl == gone_ep_hdl(i)) {
            return i;
        }
    }
    FAIL("Unknown handle");
    return -1;
}

// What USBH does when a device is lost: retire its transfer, then report the device gone
void lose_device(int index)
{
    gone_device *dev = &s_gone.devices[index];
    dev->retired_urb->transfer.status = USB_TRANSFER_STATUS_NO_DEVICE;
    dev->ep_config.ep_cb(gone_ep_hdl(index), USBH_EP_EVENT_URB_DONE, dev->ep_config.ep_cb_arg, false);

    usbh_event_data_t event = {};
    event.event = USBH_EVENT_DEV_GONE;
    event.dev_gone_data.dev_addr = index + 1;
    event.dev_gone_data.dev_hdl = gone_dev_hdl(index);
    hub_dev_gone_ExpectAndReturn(index + 1, ESP_ERR_NOT_FOUND);
    s_usbh_event_cb(&event, s_usbh_event_cb_arg);
}

} // namespace

extern "C" {

    static void gone_transfer_cb(usb_transfer_t *transfer)
    {
        s_gone.order.push_back("transfer " + std::to_string(gone_index(transfer->device_handle)));
    }

    static void gone_client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
    {
        (void)arg;
        REQUIRE(event_msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE);
        const int index = gone_index(event_msg->dev_gone.dev_hdl);
        s_gone.order.push_back("gone " + std::to_string(index));
        if (index == 0) {
            // The second device is lost while the client still handles the first one
            lose_device(1);
        }
        s_gone.release_results.push_back(usb_host_interface_release(s_gone.client, event_msg->dev_gone.dev_hdl, 0));
    }

} // extern "C"

TEST_CASE_METHOD(HostClientFixture, "client gets the transfers of a device before its DEV_GONE", "[usb_host][client]")
{
    s_gone = {};
    usbh_devs_open_Stub([](uint8_t dev_addr, usb_device_handle_t *dev_hdl, int) -> esp_err_t {
        *dev_hdl = gone_dev_hdl(dev_addr - 1);
        return ESP_OK;
    });
    usbh_dev_get_addr_Stub([](usb_device_handle_t dev_hdl, uint8_t *dev_addr, int) -> esp_err_t {
        *dev_addr = gone_index(dev_hdl) + 1;
        return ESP_OK;
    });
    usbh_dev_get_config_desc_Stub([](usb_device_handle_t, const usb_config_desc_t **config_desc, int) -> esp_err_t {
        *config_desc = reinterpret_cast<const usb_config_desc_t *>(gone_config_desc);
        return ESP_OK;
    });
    usbh_ep_alloc_Stub([](usb_device_handle_t dev_hdl, usbh_ep_config_t *ep_config, usbh_ep_handle_t *ep_hdl, int) -> esp_err_t {
        const int index = gone_index(dev_hdl);
        s_gone.devices[index].ep_config = *ep_config;
        *ep_hdl = gone_ep_hdl(index);
        return ESP_OK;
    });
    usbh_ep_get_handle_Stub([](usb_device_handle_t dev_hdl, uint8_t, usbh_ep_handle_t *ep_hdl, int) -> esp_err_t {
        *ep_hdl = gone_ep_hdl(gone_index(dev_hdl));
        return ESP_OK;
    });
    usbh_ep_get_context_Stub([](usbh_ep_handle_t ep_hdl, int) -> void* {
        return s_gone.devices[gone_index(ep_hdl)].ep_config.context;
    });
    usbh_ep_enqueue_urb_Stub([](usbh_ep_handle_t ep_hdl, urb_t * urb, int) -> esp_err_t {
        s_gone.devices[gone_index(ep_hdl)].retired_urb = urb;
        return ESP_OK;
    });
    usbh_ep_dequeue_urb_Stub([](usbh_ep_handle_t ep_hdl, urb_t **urb, int) -> esp_err_t {
        gone_device *dev = &s_gone.devices[gone_index(ep_hdl)];
        *urb = dev->retired_urb;
        dev->retired_urb = nullptr;
        return ESP_OK;
    });
    usbh_ep_free_IgnoreAndReturn(ESP_OK);
    usbh_dev_close_IgnoreAndReturn(ESP_OK);
    hub_root_is_suspended_IgnoreAndReturn(false);

    usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 4,
        .flags = {
            .notify_dev_removed = 0,
            .reserved31 = 0,
        },
        .async = {
            .client_event_callback = gone_client_event_cb,
            .callback_arg = nullptr,
        },
    };
    REQUIRE(ESP_OK == usb_host_client_register(&client_config, &s_gone.client));

    usb_transfer_t *transfers[gone_device_count] = {};
    for (int i = 0; i < gone_device_count; i++) {
        REQUIRE(ESP_OK == usb_host_device_open(s_gone.client, i + 1, &s_gone.devices[i].hdl));
        REQUIRE(ESP_OK == usb_host_interface_claim(s_gone.client, s_gone.devices[i].hdl, 0, 0));
        REQUIRE(ESP_OK == usb_host_transfer_alloc(8, 0, &transfers[i]));
        transfers[i]->device_handle = s_gone.devices[i].hdl;
        transfers[i]->bEndpointAddress = 0x81;
        transfers[i]->num_bytes = 8;
        transfers[i]->callback = gone_transfer_cb;
        REQUIRE(ESP_OK == usb_host_transfer_submit(transfers[i]));
    }

    // Both devices are lost at almost the same time, for example with the hub that they are on
    lose_device(0);
#if CONFIG_USB_HOST_CLIENT_EVENT_HANDLING_ALL_CLIENTS
    REQUIRE(ESP_OK == usb_host_common_clients_handle_events(10));
#else
    REQUIRE(ESP_OK == usb_host_client_handle_events(s_gone.client, 10));
#endif // CONFIG_USB_HOST_CLIENT_EVENT_HANDLING_ALL_CLIENTS

    const std::vector<std::string> expected = {"transfer 0", "gone 0", "transfer 1", "gone 1"};
    REQUIRE(s_gone.order == expected);
    const std::vector<esp_err_t> all_released = {ESP_OK, ESP_OK};
    REQUIRE(s_gone.release_results == all_released);

    for (int i = 0; i < gone_device_count; i++) {
        REQUIRE(ESP_OK == usb_host_transfer_free(transfers[i]));
        REQUIRE(ESP_OK == usb_host_device_close(s_gone.client, s_gone.devices[i].hdl));
    }
    REQUIRE(ESP_OK == usb_host_client_deregister(s_gone.client));
    uint32_t event_flags = 0;
    REQUIRE(ESP_OK == usb_host_lib_handle_events(0, &event_flags));
    REQUIRE(event_flags == USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS);
}

#if CONFIG_USB_HOST_CLIENT_EVENT_HANDLING_ALL_CLIENTS

extern "C" {

    struct recorded_event {
        int calls;
        uint8_t address;
        esp_err_t nested_result;
        esp_err_t deregister_result;
        usb_host_client_handle_t self;
        bool reenter;
        bool deregister_self;
    };

    static recorded_event s_recorded[3];

    static void record_client_event(const usb_host_client_event_msg_t *event_msg, void *arg)
    {
        const int index = static_cast<int>(reinterpret_cast<intptr_t>(arg));
        recorded_event *rec = &s_recorded[index];
        rec->calls++;
        rec->address = event_msg->new_dev.address;
        if (rec->reenter) {
            // common_handler_task is already set while this callback runs, so a nested call fails immediately.
            rec->nested_result = usb_host_common_clients_handle_events(0);
        }
        if (rec->deregister_self) {
            rec->deregister_result = usb_host_client_deregister(rec->self);
        }
    }

} // extern "C"

namespace {

constexpr uint8_t new_dev_address = 7;
constexpr int handler_client_count = 3;

usb_host_client_handle_t register_recording_client(int index)
{
    s_recorded[index] = {};
    usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 4,
        .flags = {
            .notify_dev_removed = 0,
            .reserved31 = 0,
        },
        .async = {
            .client_event_callback = record_client_event,
            .callback_arg = reinterpret_cast<void *>(static_cast<intptr_t>(index)),
        },
    };
    usb_host_client_handle_t client = nullptr;
    REQUIRE(ESP_OK == usb_host_client_register(&client_config, &client));
    REQUIRE(client != nullptr);
    s_recorded[index].self = client;
    return client;
}

void post_new_device(uint8_t address)
{
    usbh_event_data_t event = {};
    event.event = USBH_EVENT_NEW_DEV;
    event.new_dev_data.dev_addr = address;
    // Returning ESP_OK from hub_dev_new() would treat the device as a hub and suppress NEW_DEV to clients.
    hub_dev_new_ExpectAndReturn(address, ESP_ERR_NOT_FOUND);
    s_usbh_event_cb(&event, s_usbh_event_cb_arg);
}

void deregister_clients(usb_host_client_handle_t *clients, int count)
{
    for (int i = 0; i < count; i++) {
        REQUIRE(ESP_OK == usb_host_client_deregister(clients[i]));
        clients[i] = nullptr;
        uint32_t event_flags = 0;
        REQUIRE(ESP_OK == usb_host_lib_handle_events(0, &event_flags));
        REQUIRE(event_flags == (i == count - 1 ? USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS : 0));
    }
}

} // namespace

TEST_CASE("common handler rejects events when the host is not installed", "[usb_host][common]")
{
    // No HostClientFixture, so usb_host_install() never runs and this hits
    // the p_host_lib_obj == NULL guard.
    REQUIRE(ESP_ERR_INVALID_STATE == usb_host_common_clients_handle_events(0));
}

TEST_CASE_METHOD(HostClientFixture, "per-client handler rejects events when common handling is selected", "[usb_host][common]")
{
    // Host is installed, so this reaches the common-mode guard in
    // usb_host_client_handle_events() rather than the not-installed check.
    usb_host_client_handle_t client = register_recording_client(0);

    REQUIRE(ESP_ERR_INVALID_STATE == usb_host_client_handle_events(client, 0));

    usb_host_client_handle_t clients[1] = {client};
    deregister_clients(clients, 1);
}

TEST_CASE_METHOD(HostClientFixture, "common handler reports timeout only when it waits", "[usb_host][common]")
{
    // Nothing is posted. A zero timeout is a poll and returns ESP_OK; a
    // positive timeout with no wakeup returns ESP_ERR_TIMEOUT.
    usb_host_client_handle_t client = register_recording_client(0);

    REQUIRE(ESP_OK == usb_host_common_clients_handle_events(0));
    REQUIRE(s_recorded[0].calls == 0);

    REQUIRE(ESP_ERR_TIMEOUT == usb_host_common_clients_handle_events(1));
    REQUIRE(s_recorded[0].calls == 0);

    usb_host_client_handle_t clients[1] = {client};
    deregister_clients(clients, 1);
}

TEST_CASE_METHOD(HostClientFixture, "common handler rejects a nested call from the client callback", "[usb_host][common]")
{
    // Client 0 re-enters the common handler from its callback. That nested
    // call fails, and the outer call still delivers NEW_DEV to every client.
    usb_host_client_handle_t clients[handler_client_count] = {};
    for (int i = 0; i < handler_client_count; i++) {
        clients[i] = register_recording_client(i);
    }
    s_recorded[0].reenter = true;

    post_new_device(new_dev_address);
    REQUIRE(ESP_OK == usb_host_common_clients_handle_events(10));
    REQUIRE(s_recorded[0].nested_result == ESP_ERR_INVALID_STATE);
    for (int i = 0; i < handler_client_count; i++) {
        REQUIRE(s_recorded[i].calls == 1);
        REQUIRE(s_recorded[i].address == new_dev_address);
    }

    deregister_clients(clients, handler_client_count);
}

TEST_CASE_METHOD(HostClientFixture, "common handler rejects deregister from the client callback", "[usb_host][common]")
{
    // Client 0 deregisters itself from its callback, while the common handler
    // still owns it. Deregister fails, and NEW_DEV is still delivered.
    usb_host_client_handle_t clients[handler_client_count] = {};
    for (int i = 0; i < handler_client_count; i++) {
        clients[i] = register_recording_client(i);
    }
    s_recorded[0].deregister_self = true;

    post_new_device(new_dev_address);
    REQUIRE(ESP_OK == usb_host_common_clients_handle_events(10));
    REQUIRE(s_recorded[0].deregister_result == ESP_ERR_INVALID_STATE);
    for (int i = 0; i < handler_client_count; i++) {
        REQUIRE(s_recorded[i].calls == 1);
        REQUIRE(s_recorded[i].address == new_dev_address);
    }

    deregister_clients(clients, handler_client_count);
}

TEST_CASE_METHOD(HostClientFixture, "register rejects a client past the common snapshot length", "[usb_host][common]")
{
    // The common-clients snapshot holds 8 pointers. The ninth register
    // returns ESP_ERR_NO_MEM and does not publish a handle.
    constexpr int snapshot_length = 8;
    usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 4,
        .flags = {
            .notify_dev_removed = 0,
            .reserved31 = 0,
        },
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = nullptr,
        },
    };
    usb_host_client_handle_t clients[snapshot_length] = {};

    for (int i = 0; i < snapshot_length; i++) {
        REQUIRE(ESP_OK == usb_host_client_register(&client_config, &clients[i]));
        REQUIRE(clients[i] != nullptr);
    }

    usb_host_client_handle_t extra = nullptr;
    REQUIRE(ESP_ERR_NO_MEM == usb_host_client_register(&client_config, &extra));
    REQUIRE(extra == nullptr);

    deregister_clients(clients, snapshot_length);
}

#endif // CONFIG_USB_HOST_CLIENT_EVENT_HANDLING_ALL_CLIENTS
