/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include <catch2/catch_test_macros.hpp>

#include "usb/uvc_host.h"
#include "uvc_descriptors_priv.h"

#include "test_parsing_helpers.hpp"
#include "descriptors/sandberg_134_40.hpp"
using namespace sandberg_134_40;

SCENARIO("Camera descriptor parsing: Sandberg 134-40", "[sandberg][dual][grey]")
{
    const usb_config_desc_t *cfg = (const usb_config_desc_t *)cfg_desc;

    GIVEN("Color camera") {
        uvc_host_stream_format_t formats[] = {
            {1920, 1080, 30, UVC_VS_FORMAT_MJPEG},
            FORMAT_MJPEG_30_5(640, 480),
            {1920, 1080, 5, UVC_VS_FORMAT_YUY2},
            FORMAT_UNCOMPRESSED_30_5(640, 480),
        };

        for (uvc_host_stream_format_t this_format : formats) {
            SECTION(std::to_string(this_format.h_res) + "x" + std::to_string(this_format.v_res) + "@" + std::to_string(this_format.fps) + " format " + std::to_string(this_format.format)) {
                REQUIRE_FORMAT_SUPPORTED(cfg, this_format, 1);
            }
        }

        THEN("It has no grayscale format") {
            uvc_host_stream_format_t this_format = {640, 360, 30, UVC_VS_FORMAT_GREY};
            REQUIRE_FORMAT_NOT_SUPPORTED(cfg, this_format);
        }
    }

    GIVEN("Infrared camera") {
        THEN("Its frame list has the grayscale format") {
            uvc_host_frame_info_t list[4];
            size_t size = 4;
            REQUIRE(ESP_OK == uvc_desc_get_frame_list(cfg, 1, &list, &size));
            REQUIRE(size == 1);
            REQUIRE(list[0].format == UVC_VS_FORMAT_GREY);
            REQUIRE(list[0].h_res == 640);
            REQUIRE(list[0].v_res == 360);
            REQUIRE(list[0].default_interval == 333333);
            REQUIRE(list[0].interval_type == 1);
            REQUIRE(list[0].interval[0] == 333333);
        }

        THEN("A format descriptor that is too short for its GUID is not recognized") {
            uvc_host_stream_format_t this_format = {640, 360, 30, UVC_VS_FORMAT_GREY};
            const uvc_format_desc_t *format_desc = nullptr;
            const uvc_frame_desc_t *frame_desc = nullptr;
            REQUIRE(ESP_OK == uvc_desc_get_frame_format_by_format(cfg, 3, &this_format, &format_desc, &frame_desc));
            REQUIRE(UVC_VS_FORMAT_GREY == uvc_desc_parse_format(format_desc));
            uint8_t truncated[sizeof(uvc_format_desc_t)] = {};
            memcpy(truncated, format_desc, format_desc->bLength);
            truncated[0] = 9;
            REQUIRE(-1 == uvc_desc_parse_format((const uvc_format_desc_t *)truncated));
        }

        const float rates[] = {30.0f, 0.0f};
        for (float fps : rates) {
            THEN("The grayscale format is found at " + std::to_string(fps) + " fps") {
                uvc_host_stream_format_t this_format = {640, 360, fps, UVC_VS_FORMAT_GREY};
                uint8_t bInterfaceNumber = 0;
                uint16_t bcdUVC = 0;
                REQUIRE(ESP_OK == uvc_desc_get_streaming_interface_num(cfg, 1, &this_format, &bcdUVC, &bInterfaceNumber));
                REQUIRE(bInterfaceNumber == 3);
                const uvc_format_desc_t *format_desc = nullptr;
                const uvc_frame_desc_t *frame_desc = nullptr;
                REQUIRE(ESP_OK == uvc_desc_get_frame_format_by_format(cfg, bInterfaceNumber, &this_format, &format_desc, &frame_desc));
                REQUIRE(format_desc != nullptr);
                REQUIRE(frame_desc != nullptr);
            }
        }
    }
}
