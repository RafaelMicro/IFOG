
# Copyright 2026 NXP
#
# SPDX-License-Identifier: BSD-3-Clause

cmake_minimum_required(VERSION 3.22.0)

cmake_path(APPEND conf_file_path ${CMAKE_CURRENT_LIST_DIR} ${board} prj.conf)
set(CONF_FILE ${conf_file_path} ${CONF_FILE})
include("${SdkRootDirPath}/cmake/extension/mcux.cmake")

project(
  dev_cdc_vcom_bm
  LANGUAGES
    "ASM"
    "C"
    "CXX"
  PROJECT_BOARD_PORT_PATH "${board_root}/${board}/usb_examples/usb_device_cdc_vcom/bm"
)

include("${SdkRootDirPath}/CMakeLists.txt")


include(${board}/board_files.cmake)
mcux_add_iar_configuration(
  LD "--semihosting"
)


mcux_add_include(
    INCLUDES .
)
mcux_add_macro(
  CC "-DUSB_STACK_BM"
)

mcux_add_mdk_configuration(
  LD "--library_type=microlib"
)


mcux_add_source(
    SOURCES usb_device_descriptor.c
            usb_device_descriptor.h
            virtual_com.c
            virtual_com.h
            board_io.c
            board_io.h
            app_cmd.c
            app_cmd.h
            adc_stream.c
            adc_stream.h
            dac80504.c
            dac80504.h
)
# The SDK waits forever for ADC calibration and SPI transfers unless these are set.
mcux_add_macro(
  CC "-DLPADC_GAIN_CAL_READY_TIMEOUT=1000000U -DLPADC_CALIBRATION_READY_TIMEOUT=1000000U -DSPI_RETRY_TIMES=10000000U"
)
mcux_add_armgcc_configuration(
  CC "-mno-unaligned-access"
  TARGETS "release"
)

mcux_add_iar_configuration(
  CC "--no_unaligned_access"
  TARGETS "release"
)

mcux_add_mdk_configuration(
  CC "-mno-unaligned-access"
)

mcux_add_iar_configuration(
  LD "--config_def=__heap_size__=0x1000"
)

mcux_add_iar_configuration(
  LD "--config_def=__stack_size__=0x2000"
)

mcux_add_iar_configuration(
  LD "--config_def=__usb_use_usbram__=1"
)

mcux_add_mdk_configuration(
  LD "--predefine=\"-D__heap_size__=0x1000\""
)

mcux_add_mdk_configuration(
  LD "--predefine=\"-D__stack_size__=0x2000\""
)

mcux_add_mdk_configuration(
  LD "--predefine=\"-D__usb_use_usbram__=1\""
)


mcux_add_include(
    INCLUDES bm
)
mcux_add_macro(
  CC "-DUSB_STACK_USE_DEDICATED_RAM=1"
)


mcux_add_source(
    SOURCES bm/hardware_init.c
            bm/pin_mux.c
            bm/pin_mux.h
)
mcux_convert_binary(
  BINARY "${APPLICATION_BINARY_DIR}/${MCUX_SDK_PROJECT_NAME}.bin"
)

