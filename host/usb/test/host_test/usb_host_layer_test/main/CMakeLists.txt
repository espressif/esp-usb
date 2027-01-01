set(srcs)
list(APPEND srcs "test_main.cpp"
                 "usb_host_install_unit_test.cpp"
                 "usb_helpers_descriptor_parsing_test.cpp"
                 "usb_host_client_events_test.cpp"
                 )

idf_component_register(SRCS  ${srcs}
                        REQUIRES cmock usb
                        WHOLE_ARCHIVE)

# The FIFO configuration per root port in hub_config_t is sized with HCD_NUM_PORTS
target_compile_definitions(${COMPONENT_LIB} PRIVATE -DSOC_USB_OTG_PERIPH_NUM=2)
