cmake_minimum_required(VERSION 3.13)

include(${CMAKE_CURRENT_LIST_DIR}/pico_sdk_import.cmake)

project(ads1256_ch0 C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if (NOT PICO_BOARD)
    set(PICO_BOARD pico)
endif()

pico_sdk_init()

if (NOT TARGET picotool)
    find_program(PICOTOOL_EXECUTABLE picotool
        PATHS
            "$ENV{PICOTOOL_PATH}"
            /mnt/d/proj/pico-misc/ad_da/build-make/_deps/picotool-build
            /mnt/d/proj/pico-examples/build/_deps/picotool-build
    )
    if (PICOTOOL_EXECUTABLE)
        add_executable(picotool IMPORTED)
        set_target_properties(picotool PROPERTIES
            IMPORTED_LOCATION "${PICOTOOL_EXECUTABLE}"
        )
        set(picotool_FOUND TRUE)
    endif()
endif()

add_executable(ads1256_ch0
    src/main.c
    src/ads1256.c
)

target_include_directories(ads1256_ch0 PRIVATE
    src
    ${CMAKE_CURRENT_LIST_DIR}/../shared
)

target_link_libraries(ads1256_ch0
    pico_stdlib
    hardware_spi
    hardware_uart
    hardware_timer
    pico_multicore
    pico_stdio_usb
)

pico_enable_stdio_uart(ads1256_ch0 1)
pico_enable_stdio_usb(ads1256_ch0 1)

target_compile_definitions(ads1256_ch0 PRIVATE
    PICO_DEFAULT_UART_BAUD_RATE=921600
    PICO_ENABLE_USB_RESET_VIA_BAUD_RATE=1
    PICO_USB_RESET_MAGIC_BAUD_RATE=1200
    PICO_STDIO_USB_ENABLE_IRQ_BACKGROUND_TASK=0
    PICO_STDIO_USB_ENABLE_TINYUSB_INIT=1
    CFG_TUD_CDC_RX_BUFSIZE=256
    CFG_TUD_CDC_TX_BUFSIZE=8192
)

pico_add_extra_outputs(ads1256_ch0)

