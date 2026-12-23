/*
 * Copyright (c) 2015 - 2016, Freescale Semiconductor, Inc.
 * Copyright 2016 - 2017 NXP
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/*${standard_header_anchor}*/
#include "fsl_device_registers.h"
#include "clock_config.h"
#include "fsl_debug_console.h"
#include "board.h"

#include "usb_device_config.h"
#include "usb.h"
#include "usb_device.h"

#include "usb_device_class.h"
#include "usb_device_cdc_acm.h"
#include "usb_device_ch9.h"

#include "usb_device_descriptor.h"
#include "virtual_com.h"
#include "board_io.h"
#include "app_cmd.h"
#include "adc_stream.h"
#include "dac80504.h"
#if (defined(FSL_FEATURE_SOC_SYSMPU_COUNT) && (FSL_FEATURE_SOC_SYSMPU_COUNT > 0U))
#include "fsl_sysmpu.h"
#endif /* FSL_FEATURE_SOC_SYSMPU_COUNT */

#if ((defined FSL_FEATURE_SOC_USBPHY_COUNT) && (FSL_FEATURE_SOC_USBPHY_COUNT > 0U))
#include "usb_phy.h"
#endif
#if defined(FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED) && (FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED > 0U) && \
    defined(USB_DEVICE_CONFIG_KEEP_ALIVE_MODE) && (USB_DEVICE_CONFIG_KEEP_ALIVE_MODE > 0U) &&             \
    defined(FSL_FEATURE_USB_KHCI_USB_RAM) && (FSL_FEATURE_USB_KHCI_USB_RAM > 0U)
extern uint8_t USB_EnterLowpowerMode(void);
#endif
/*******************************************************************************
 * Definitions
 ******************************************************************************/

/*******************************************************************************
 * Prototypes
 ******************************************************************************/
void BOARD_InitHardware(void);
void USB_DeviceClockInit(void);
void USB_DeviceIsrEnable(void);
#if USB_DEVICE_CONFIG_USE_TASK
void USB_DeviceTaskFn(void *deviceHandle);
#endif

#if (defined(USB_DEVICE_CONFIG_LPCIP3511HS) && (USB_DEVICE_CONFIG_LPCIP3511HS > 0U))
#if !((defined FSL_FEATURE_SOC_USBPHY_COUNT) && (FSL_FEATURE_SOC_USBPHY_COUNT > 0U))
void USB_DeviceHsPhyChirpIssueWorkaround(void);
void USB_DeviceDisconnected(void);
#endif
#endif
void BOARD_DbgConsole_Deinit(void);
void BOARD_DbgConsole_Init(void);
usb_status_t USB_DeviceCdcVcomCallback(class_handle_t handle, uint32_t event, void *param);
usb_status_t USB_DeviceCallback(usb_device_handle handle, uint32_t event, void *param);

/*******************************************************************************
 * Variables
 ******************************************************************************/
extern usb_device_endpoint_struct_t g_UsbDeviceCdcVcomDicEndpoints[];
extern usb_device_class_struct_t g_UsbDeviceCdcVcomConfig;
/* Data structure of virtual com device */
usb_cdc_vcom_struct_t s_cdcVcom;

/* Line coding of cdc device */
USB_DMA_INIT_DATA_ALIGN(USB_DATA_ALIGN_SIZE)
static uint8_t s_lineCoding[LINE_CODING_SIZE] = {
    /* E.g. 0x00,0xC2,0x01,0x00 : 0x0001C200 is 115200 bits per second */
    (LINE_CODING_DTERATE >> 0U) & 0x000000FFU,
    (LINE_CODING_DTERATE >> 8U) & 0x000000FFU,
    (LINE_CODING_DTERATE >> 16U) & 0x000000FFU,
    (LINE_CODING_DTERATE >> 24U) & 0x000000FFU,
    LINE_CODING_CHARFORMAT,
    LINE_CODING_PARITYTYPE,
    LINE_CODING_DATABITS};

/* Abstract state of cdc device */
USB_DMA_INIT_DATA_ALIGN(USB_DATA_ALIGN_SIZE)
static uint8_t s_abstractState[COMM_FEATURE_DATA_SIZE] = {(STATUS_ABSTRACT_STATE >> 0U) & 0x00FFU,
                                                          (STATUS_ABSTRACT_STATE >> 8U) & 0x00FFU};

/* Country code of cdc device */
USB_DMA_INIT_DATA_ALIGN(USB_DATA_ALIGN_SIZE)
static uint8_t s_countryCode[COMM_FEATURE_DATA_SIZE] = {(COUNTRY_SETTING >> 0U) & 0x00FFU,
                                                        (COUNTRY_SETTING >> 8U) & 0x00FFU};

/* CDC ACM information */
USB_DMA_NONINIT_DATA_ALIGN(USB_DATA_ALIGN_SIZE) static usb_cdc_acm_info_t s_usbCdcAcmInfo;
/* Data buffer for receiving and sending*/
USB_DMA_NONINIT_DATA_ALIGN(USB_DATA_ALIGN_SIZE) static uint8_t s_currRecvBuf[DATA_BUFF_SIZE];
volatile static uint32_t s_recvSize = 0;
volatile static uint8_t s_txBusy    = 0; /* a bulk IN transfer is in flight */
volatile static uint8_t s_linkReset = 0; /* set by USB events, handled by APPTask */

/* The received packet being handled, owned by APPTask. Receive is not re-armed until it is done. */
static uint32_t s_rxLen;
static uint32_t s_rxPos;
static bool s_echoPending;
static bool s_streamInFlight; /* the transfer in flight is a stream piece */
static bool s_clearPending;   /* "adc clear" arrived during a capture; reply once it has ended */

/*
 * Stream pieces go out one USB packet at a time (workaround). With transfers of several packets sent back to
 * back, leading packets were sometimes missing on the PC after the PC had paused reading. Whether the board or
 * the host side loses them is not determined; one packet per transfer did not show it.
 */
#define STREAM_CHUNK_SIZE 508U /* below the 512-byte packet, so no zero length packet follows */
static const uint8_t *s_pieceData;
static uint32_t s_pieceSize; /* bytes of the current stream piece not yet handed to USB */

/* USB device class information */
static usb_device_class_config_struct_t s_cdcAcmConfig[1] = {{
    USB_DeviceCdcVcomCallback,
    0,
    &g_UsbDeviceCdcVcomConfig,
}};

/* USB device class configuration information */
static usb_device_class_config_list_struct_t s_cdcAcmConfigList = {
    s_cdcAcmConfig,
    USB_DeviceCallback,
    1,
};

#if defined(FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED) && (FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED > 0U) && \
    defined(USB_DEVICE_CONFIG_KEEP_ALIVE_MODE) && (USB_DEVICE_CONFIG_KEEP_ALIVE_MODE > 0U) &&             \
    defined(FSL_FEATURE_USB_KHCI_USB_RAM) && (FSL_FEATURE_USB_KHCI_USB_RAM > 0U)
volatile static uint8_t s_waitForDataReceive = 0;
volatile static uint8_t s_comOpen            = 0;
#endif
/*******************************************************************************
 * Code
 ******************************************************************************/
/*! @brief Drop everything tied to the previous USB session. Called from USB events. */
static void APPResetLink(void)
{
    s_recvSize  = 0U;
    s_txBusy    = 0U;
    s_linkReset = 1U;
}

/*!
 * @brief CDC class specific callback function.
 *
 * This function handles the CDC class specific requests. A received packet length is saved in s_recvSize; APPTask
 * echoes the packet, runs the commands in it and only then calls USB_DeviceCdcAcmRecv again. The send complete event
 * only ends the transfer in flight: it sends the zero length packet if one is due, else marks the pipe idle.
 *
 * @param handle          The CDC ACM class handle.
 * @param event           The CDC ACM class event type.
 * @param param           The parameter of the class specific request.
 *
 * @return A USB error code or kStatus_USB_Success.
 */
usb_status_t USB_DeviceCdcVcomCallback(class_handle_t handle, uint32_t event, void *param)
{
#if ((defined USB_DEVICE_CONFIG_CDC_CIC_EP_DISABLE) && (USB_DEVICE_CONFIG_CDC_CIC_EP_DISABLE > 0U))
#else
    uint32_t len;
#endif
    uint8_t *uartBitmap;
    usb_device_cdc_acm_request_param_struct_t *acmReqParam;
    usb_device_endpoint_callback_message_struct_t *epCbParam;
    usb_status_t error          = kStatus_USB_InvalidRequest;
    usb_cdc_acm_info_t *acmInfo = &s_usbCdcAcmInfo;
    acmReqParam                 = (usb_device_cdc_acm_request_param_struct_t *)param;
    epCbParam                   = (usb_device_endpoint_callback_message_struct_t *)param;
    switch (event)
    {
        case kUSB_DeviceCdcEventSendResponse:
        {
            if ((epCbParam->length != 0) &&
                (0U == (epCbParam->length % g_UsbDeviceCdcVcomDicEndpoints[0].maxPacketSize)))
            {
                /* If the last packet is the size of endpoint, then send also zero-ended packet,
                 ** meaning that we want to inform the host that we do not have any additional
                 ** data, so it can flush the output.
                 */
                error = USB_DeviceCdcAcmSend(handle, USB_CDC_VCOM_BULK_IN_ENDPOINT, NULL, 0);
            }
            else
            {
                s_txBusy = 0U;
            }
        }
        break;
        case kUSB_DeviceCdcEventRecvResponse:
        {
            if ((1U == s_cdcVcom.attach) && (1U == s_cdcVcom.startTransactions))
            {
                /* Save the received data length, the data will be handled in USB_DeviceCdcVcomTask. Certainly, the
                   received data also can be handled by any other user's application. Meanwhile, once complete handling
                   the received data then we can also call USB_DeviceCdcAcmRecv here to be ready to receive the next
                   data.  */
                s_recvSize = epCbParam->length;
                error      = kStatus_USB_Success;

#if defined(FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED) && (FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED > 0U) && \
    defined(USB_DEVICE_CONFIG_KEEP_ALIVE_MODE) && (USB_DEVICE_CONFIG_KEEP_ALIVE_MODE > 0U) &&             \
    defined(FSL_FEATURE_USB_KHCI_USB_RAM) && (FSL_FEATURE_USB_KHCI_USB_RAM > 0U)
                s_waitForDataReceive = 0;
                USB0->INTEN |= USB_INTEN_SOFTOKEN_MASK;
#endif
                /* There is no data to echo to host (host sends 0 length data packet), now directly schedule buffer for
                 * next receiving event */
                if (0U == s_recvSize)
                {
                    error = USB_DeviceCdcAcmRecv(handle, USB_CDC_VCOM_BULK_OUT_ENDPOINT, s_currRecvBuf,
                                                 g_UsbDeviceCdcVcomDicEndpoints[1].maxPacketSize);
#if defined(FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED) && (FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED > 0U) && \
    defined(USB_DEVICE_CONFIG_KEEP_ALIVE_MODE) && (USB_DEVICE_CONFIG_KEEP_ALIVE_MODE > 0U) &&             \
    defined(FSL_FEATURE_USB_KHCI_USB_RAM) && (FSL_FEATURE_USB_KHCI_USB_RAM > 0U)
                    s_waitForDataReceive = 1;
                    USB0->INTEN &= ~USB_INTEN_SOFTOKEN_MASK;
#endif
                }
            }
        }
        break;
        case kUSB_DeviceCdcEventSerialStateNotif:
            ((usb_device_cdc_acm_struct_t *)handle)->hasSentState = 0;
            error                                                 = kStatus_USB_Success;
            break;
        case kUSB_DeviceCdcEventSendEncapsulatedCommand:
            break;
        case kUSB_DeviceCdcEventGetEncapsulatedResponse:
            break;
        case kUSB_DeviceCdcEventSetCommFeature:
            if (USB_DEVICE_CDC_FEATURE_ABSTRACT_STATE == acmReqParam->setupValue)
            {
                if (1U == acmReqParam->isSetup)
                {
                    *(acmReqParam->buffer) = s_abstractState;
                    *(acmReqParam->length) = sizeof(s_abstractState);
                }
                else
                {
                    /* no action, data phase, s_abstractState has been assigned */
                }
                error = kStatus_USB_Success;
            }
            else if (USB_DEVICE_CDC_FEATURE_COUNTRY_SETTING == acmReqParam->setupValue)
            {
                if (1U == acmReqParam->isSetup)
                {
                    *(acmReqParam->buffer) = s_countryCode;
                    *(acmReqParam->length) = sizeof(s_countryCode);
                }
                else
                {
                    /* no action, data phase, s_countryCode has been assigned */
                }
                error = kStatus_USB_Success;
            }
            else
            {
                /* no action, return kStatus_USB_InvalidRequest */
            }
            break;
        case kUSB_DeviceCdcEventGetCommFeature:
            if (USB_DEVICE_CDC_FEATURE_ABSTRACT_STATE == acmReqParam->setupValue)
            {
                *(acmReqParam->buffer) = s_abstractState;
                *(acmReqParam->length) = COMM_FEATURE_DATA_SIZE;
                error                  = kStatus_USB_Success;
            }
            else if (USB_DEVICE_CDC_FEATURE_COUNTRY_SETTING == acmReqParam->setupValue)
            {
                *(acmReqParam->buffer) = s_countryCode;
                *(acmReqParam->length) = COMM_FEATURE_DATA_SIZE;
                error                  = kStatus_USB_Success;
            }
            else
            {
                /* no action, return kStatus_USB_InvalidRequest */
            }
            break;
        case kUSB_DeviceCdcEventClearCommFeature:
            break;
        case kUSB_DeviceCdcEventGetLineCoding:
            *(acmReqParam->buffer) = s_lineCoding;
            *(acmReqParam->length) = LINE_CODING_SIZE;
            error                  = kStatus_USB_Success;
            break;
        case kUSB_DeviceCdcEventSetLineCoding:
        {
            if (1U == acmReqParam->isSetup)
            {
                *(acmReqParam->buffer) = s_lineCoding;
                *(acmReqParam->length) = sizeof(s_lineCoding);
            }
            else
            {
                /* no action, data phase, s_lineCoding has been assigned */
            }
            error = kStatus_USB_Success;
        }
        break;
        case kUSB_DeviceCdcEventSetControlLineState:
        {
            s_usbCdcAcmInfo.dteStatus = acmReqParam->setupValue;
            /* activate/deactivate Tx carrier */
            if (acmInfo->dteStatus & USB_DEVICE_CDC_CONTROL_SIG_BITMAP_CARRIER_ACTIVATION)
            {
                acmInfo->uartState |= USB_DEVICE_CDC_UART_STATE_TX_CARRIER;
            }
            else
            {
                acmInfo->uartState &= (uint16_t)~USB_DEVICE_CDC_UART_STATE_TX_CARRIER;
            }

            /* activate carrier and DTE. Com port of terminal tool running on PC is open now */
            if (acmInfo->dteStatus & USB_DEVICE_CDC_CONTROL_SIG_BITMAP_DTE_PRESENCE)
            {
                acmInfo->uartState |= USB_DEVICE_CDC_UART_STATE_RX_CARRIER;
            }
            /* Com port of terminal tool running on PC is closed now */
            else
            {
                acmInfo->uartState &= (uint16_t)~USB_DEVICE_CDC_UART_STATE_RX_CARRIER;
            }

            /* Indicates to DCE if DTE is present or not */
            acmInfo->dtePresent = (acmInfo->dteStatus & USB_DEVICE_CDC_CONTROL_SIG_BITMAP_DTE_PRESENCE) ? true : false;

            /* Initialize the serial state buffer */
            acmInfo->serialStateBuf[0] = NOTIF_REQUEST_TYPE;                /* bmRequestType */
            acmInfo->serialStateBuf[1] = USB_DEVICE_CDC_NOTIF_SERIAL_STATE; /* bNotification */
            acmInfo->serialStateBuf[2] = 0x00;                              /* wValue */
            acmInfo->serialStateBuf[3] = 0x00;
            acmInfo->serialStateBuf[4] = 0x00;                              /* wIndex */
            acmInfo->serialStateBuf[5] = 0x00;
            acmInfo->serialStateBuf[6] = UART_BITMAP_SIZE;                  /* wLength */
            acmInfo->serialStateBuf[7] = 0x00;
            /* Notify to host the line state */
            acmInfo->serialStateBuf[4] = acmReqParam->interfaceIndex;
            /* Lower byte of UART BITMAP */
            uartBitmap    = (uint8_t *)&acmInfo->serialStateBuf[NOTIF_PACKET_SIZE + UART_BITMAP_SIZE - 2];
            uartBitmap[0] = acmInfo->uartState & 0xFFu;
            uartBitmap[1] = (acmInfo->uartState >> 8) & 0xFFu;
#if ((defined USB_DEVICE_CONFIG_CDC_CIC_EP_DISABLE) && (USB_DEVICE_CONFIG_CDC_CIC_EP_DISABLE > 0U))
#else
            len = (uint32_t)(NOTIF_PACKET_SIZE + UART_BITMAP_SIZE);
            if (0U == ((usb_device_cdc_acm_struct_t *)handle)->hasSentState)
            {
                error = USB_DeviceCdcAcmSend(handle, USB_CDC_VCOM_INTERRUPT_IN_ENDPOINT, acmInfo->serialStateBuf, len);
                if (kStatus_USB_Success != error)
                {
                    usb_echo("kUSB_DeviceCdcEventSetControlLineState error!");
                }
                ((usb_device_cdc_acm_struct_t *)handle)->hasSentState = 1;
            }
#endif
            /* Update status */
            if (acmInfo->dteStatus & USB_DEVICE_CDC_CONTROL_SIG_BITMAP_CARRIER_ACTIVATION)
            {
                /*  To do: CARRIER_ACTIVATED */
            }
            else
            {
                /* To do: CARRIER_DEACTIVATED */
            }

            if (1U == s_cdcVcom.attach)
            {
                s_cdcVcom.startTransactions = 1;
#if defined(FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED) && (FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED > 0U) && \
    defined(USB_DEVICE_CONFIG_KEEP_ALIVE_MODE) && (USB_DEVICE_CONFIG_KEEP_ALIVE_MODE > 0U) &&             \
    defined(FSL_FEATURE_USB_KHCI_USB_RAM) && (FSL_FEATURE_USB_KHCI_USB_RAM > 0U)
                s_waitForDataReceive = 1;
                USB0->INTEN &= ~USB_INTEN_SOFTOKEN_MASK;
                s_comOpen = 1;
                usb_echo("USB_APP_CDC_DTE_ACTIVATED\r\n");
#endif
            }
            error = kStatus_USB_Success;
        }
        break;
        case kUSB_DeviceCdcEventSendBreak:
            break;
        default:
            break;
    }

    return error;
}

/*!
 * @brief USB device callback function.
 *
 * This function handles the usb device specific requests.
 *
 * @param handle          The USB device handle.
 * @param event           The USB device event type.
 * @param param           The parameter of the device specific request.
 *
 * @return A USB error code or kStatus_USB_Success.
 */
usb_status_t USB_DeviceCallback(usb_device_handle handle, uint32_t event, void *param)
{
    usb_status_t error = kStatus_USB_InvalidRequest;
    uint16_t *temp16   = (uint16_t *)param;
    uint8_t *temp8     = (uint8_t *)param;

    switch (event)
    {
        case kUSB_DeviceEventBusReset:
        {
            s_cdcVcom.attach               = 0;
            s_cdcVcom.currentConfiguration = 0U;
            APPResetLink();
            error = kStatus_USB_Success;

#if (defined(USB_DEVICE_CONFIG_LPCIP3511HS) && (USB_DEVICE_CONFIG_LPCIP3511HS > 0U))
#if !((defined FSL_FEATURE_SOC_USBPHY_COUNT) && (FSL_FEATURE_SOC_USBPHY_COUNT > 0U))
            /* The work-around is used to fix the HS device Chirping issue.
             * Please refer to the implementation for the detail information.
             */
            USB_DeviceHsPhyChirpIssueWorkaround();
#endif
#endif

#if (defined(USB_DEVICE_CONFIG_EHCI) && (USB_DEVICE_CONFIG_EHCI > 0U)) || \
    (defined(USB_DEVICE_CONFIG_LPCIP3511HS) && (USB_DEVICE_CONFIG_LPCIP3511HS > 0U))
            /* Get USB speed to configure the device, including max packet size and interval of the endpoints. */
            if (kStatus_USB_Success == USB_DeviceClassGetSpeed(CONTROLLER_ID, &s_cdcVcom.speed))
            {
                USB_DeviceSetSpeed(handle, s_cdcVcom.speed);
            }
#endif
        }
        break;
#if (defined(USB_DEVICE_CONFIG_DETACH_ENABLE) && (USB_DEVICE_CONFIG_DETACH_ENABLE > 0U))
        case kUSB_DeviceEventDetach:
        {
#if (defined(USB_DEVICE_CONFIG_LPCIP3511HS) && (USB_DEVICE_CONFIG_LPCIP3511HS > 0U))
#if !((defined FSL_FEATURE_SOC_USBPHY_COUNT) && (FSL_FEATURE_SOC_USBPHY_COUNT > 0U))
            USB_DeviceDisconnected();
#endif
#endif
            APPResetLink();
            error = kStatus_USB_Success;
        }
        break;
#endif
        case kUSB_DeviceEventSetConfiguration:
            if (0U == (*temp8))
            {
                s_cdcVcom.attach               = 0;
                s_cdcVcom.currentConfiguration = 0U;
                APPResetLink();
                error = kStatus_USB_Success;
            }
            else if (USB_CDC_VCOM_CONFIGURE_INDEX == (*temp8))
            {
                s_cdcVcom.attach               = 1;
                s_cdcVcom.currentConfiguration = *temp8;
                error                          = kStatus_USB_Success;
                /* Schedule buffer for receive */
                USB_DeviceCdcAcmRecv(s_cdcVcom.cdcAcmHandle, USB_CDC_VCOM_BULK_OUT_ENDPOINT, s_currRecvBuf,
                                     g_UsbDeviceCdcVcomDicEndpoints[1].maxPacketSize);
            }
            else
            {
                /* no action, return kStatus_USB_InvalidRequest */
            }
            break;
        case kUSB_DeviceEventSetInterface:
            if (0U != s_cdcVcom.attach)
            {
                uint8_t interface        = (uint8_t)((*temp16 & 0xFF00U) >> 0x08U);
                uint8_t alternateSetting = (uint8_t)(*temp16 & 0x00FFU);
                if (interface == USB_CDC_VCOM_COMM_INTERFACE_INDEX)
                {
                    if (alternateSetting < USB_CDC_VCOM_COMM_INTERFACE_ALTERNATE_COUNT)
                    {
                        s_cdcVcom.currentInterfaceAlternateSetting[interface] = alternateSetting;
                        error                                                 = kStatus_USB_Success;
                    }
                }
                else if (interface == USB_CDC_VCOM_DATA_INTERFACE_INDEX)
                {
                    if (alternateSetting < USB_CDC_VCOM_DATA_INTERFACE_ALTERNATE_COUNT)
                    {
                        s_cdcVcom.currentInterfaceAlternateSetting[interface] = alternateSetting;
                        error                                                 = kStatus_USB_Success;
                    }
                }
                else
                {
                    /* no action, return kStatus_USB_InvalidRequest */
                }
            }
            break;
        case kUSB_DeviceEventGetConfiguration:
            if (NULL != param)
            {
                /* Get current configuration request */
                *temp8 = s_cdcVcom.currentConfiguration;
                error  = kStatus_USB_Success;
            }
            break;
        case kUSB_DeviceEventGetInterface:
            if (NULL != param)
            {
                /* Get current alternate setting of the interface request */
                uint8_t interface = (uint8_t)((*temp16 & 0xFF00U) >> 0x08U);
                if (interface < USB_CDC_VCOM_INTERFACE_COUNT)
                {
                    *temp16 = (*temp16 & 0xFF00U) | s_cdcVcom.currentInterfaceAlternateSetting[interface];
                    error   = kStatus_USB_Success;
                }
            }
            break;
        case kUSB_DeviceEventGetDeviceDescriptor:
            if (NULL != param)
            {
                error = USB_DeviceGetDeviceDescriptor(handle, (usb_device_get_device_descriptor_struct_t *)param);
            }
            break;
        case kUSB_DeviceEventGetConfigurationDescriptor:
            if (NULL != param)
            {
                error = USB_DeviceGetConfigurationDescriptor(handle,
                                                             (usb_device_get_configuration_descriptor_struct_t *)param);
            }
            break;
        case kUSB_DeviceEventGetStringDescriptor:
            if (NULL != param)
            {
                /* Get device string descriptor request */
                error = USB_DeviceGetStringDescriptor(handle, (usb_device_get_string_descriptor_struct_t *)param);
            }
            break;
        default:
            /* no action, return kStatus_USB_InvalidRequest */
            break;
    }

    return error;
}

static void CDC_VCOM_BMEnterCritical(uint32_t *sr)
{
    *sr = DisableGlobalIRQ();
}

static void CDC_VCOM_BMExitCritical(uint32_t sr)
{
    EnableGlobalIRQ(sr);
}

/*!
 * @brief Application initialization function.
 *
 * This function initializes the application.
 *
 * @return None.
 */
static void APPInit(void)
{
    USB_DeviceClockInit();
#if (defined(FSL_FEATURE_SOC_SYSMPU_COUNT) && (FSL_FEATURE_SOC_SYSMPU_COUNT > 0U))
    SYSMPU_Enable(SYSMPU, 0);
#endif /* FSL_FEATURE_SOC_SYSMPU_COUNT */

    s_cdcVcom.speed        = USB_SPEED_FULL;
    s_cdcVcom.attach       = 0;
    s_cdcVcom.cdcAcmHandle = (class_handle_t)NULL;
    s_cdcVcom.deviceHandle = NULL;

    if (kStatus_USB_Success != USB_DeviceClassInit(CONTROLLER_ID, &s_cdcAcmConfigList, &s_cdcVcom.deviceHandle))
    {
        usb_echo("USB device init failed\r\n");
    }
    else
    {
        usb_echo("USB device CDC virtual com demo\r\n");
        s_cdcVcom.cdcAcmHandle = s_cdcAcmConfigList.config->classHandle;
    }

    USB_DeviceIsrEnable();

    /*Add one delay here to make the DP pull down long enough to allow host to detect the previous disconnection.*/
    SDK_DelayAtLeastUs(5000, SDK_DEVICE_MAXIMUM_CPU_CLOCK_FREQUENCY);
    USB_DeviceRun(s_cdcVcom.deviceHandle);
}

/*! @brief Start a bulk IN transfer. Returns false if the class driver refused it. */
static bool APPSend(const uint8_t *data, uint32_t size)
{
    s_txBusy = 1U; /* before the call: the completion interrupt may come at once */
    if (kStatus_USB_Success != USB_DeviceCdcAcmSend(s_cdcVcom.cdcAcmHandle, USB_CDC_VCOM_BULK_IN_ENDPOINT,
                                                    (uint8_t *)(uintptr_t)data, size))
    {
        s_txBusy = 0U;
        return false;
    }
    return true;
}

/*! @brief clock / ticks in mHz, rounded; the largest value (2.03 MHz) is 2.03e9, so it fits 32 bits. */
static uint32_t PwmMilliHz(uint32_t clock, uint32_t ticks)
{
    return (uint32_t)((((uint64_t)clock * 1000U) + (ticks / 2U)) / ticks);
}

/*! @brief The LTC2323-16 sample rate: the one asked for and the one the timer really gives. */
static const char *APPLtcRateStatus(void)
{
    static char s_rateReply[48];

    (void)snprintf(s_rateReply, sizeof(s_rateReply), "ltc: rate %u kHz (%u Hz)\r\n", (unsigned)ADC_StreamRateKhz(),
                   (unsigned)ADC_StreamRateHz());
    return s_rateReply;
}

/*! @brief What the PWM is doing: the frequency really set and the step the setting has there. */
static const char *APPPwmStatus(void)
{
    static char s_pwmReply[128];
    uint32_t ticks     = BOARD_IO_PwmTicks();
    uint32_t clock     = BOARD_IO_PwmClockHz();
    uint32_t tickNs100 = (uint32_t)((100000000000ULL + (clock / 2U)) / clock); /* ns x 100 */
    uint32_t now;
    uint32_t up;
    uint32_t down;

    if (ticks == 0U)
    {
        return "pwm: off\r\n";
    }
    /* The frequency of the period one tick shorter and one tick longer: the step the setting has here.
     * In mHz, since a tick is much less than 1 Hz below 12 kHz. */
    now  = PwmMilliHz(clock, ticks);
    up   = PwmMilliHz(clock, ticks - 1U);
    down = PwmMilliHz(clock, ticks + 1U);

    (void)snprintf(s_pwmReply, sizeof(s_pwmReply),
                   "pwm: %u.%03u Hz = %u ticks of %u.%02u ns; one tick shorter %u.%03u Hz, longer %u.%03u Hz\r\n",
                   (unsigned)(now / 1000U), (unsigned)(now % 1000U), (unsigned)ticks, (unsigned)(tickNs100 / 100U),
                   (unsigned)(tickNs100 % 100U), (unsigned)(up / 1000U), (unsigned)(up % 1000U),
                   (unsigned)(down / 1000U), (unsigned)(down % 1000U));
    return s_pwmReply;
}

/*! @brief The reply for a DAC access that did not succeed. */
static const char *APPDacError(status_t status)
{
    return (status == kStatus_NoData) ? "dac: no response\r\n" : "dac: spi error\r\n";
}

/*!
 * @brief Carry out a DAC command. A formatted reply lives until the next one; replies are only made
 * while no transfer is in flight.
 */
static const char *APPRunDacCommand(app_cmd_t command, const app_cmd_args_t *args)
{
    static char s_reply[48];
    uint32_t millivolts = 0U;
    uint16_t value      = 0U;
    status_t status;

    switch (command)
    {
        case kAPP_CmdDacSet:
            status = DAC80504_SetMillivolts(args->channel, args->value);
            return (status == kStatus_Success) ? "OK\r\n" : APPDacError(status);
        case kAPP_CmdDacGet:
            status = DAC80504_GetMillivolts(args->channel, &millivolts);
            if (status != kStatus_Success)
            {
                return APPDacError(status);
            }
            (void)snprintf(s_reply, sizeof(s_reply), "dac%u: %u mV\r\n", (unsigned)args->channel, (unsigned)millivolts);
            return s_reply;
        case kAPP_CmdDacId:
            status = DAC80504_Read(DAC80504_REG_ID, &value);
            if (status != kStatus_Success)
            {
                return APPDacError(status);
            }
            (void)snprintf(s_reply, sizeof(s_reply), "dac: %s id=0x%04X\r\n",
                           DAC80504_ID_OK(value) ? "DAC80504" : "unexpected", (unsigned)value);
            return s_reply;
        case kAPP_CmdDacRegRead:
            status = DAC80504_Read(args->reg, &value);
            if (status != kStatus_Success)
            {
                return APPDacError(status);
            }
            (void)snprintf(s_reply, sizeof(s_reply), "reg 0x%X = 0x%04X\r\n", (unsigned)args->reg, (unsigned)value);
            return s_reply;
        case kAPP_CmdDacRegWrite:
            status = DAC80504_Write(args->reg, args->value);
            if (status == kStatus_InvalidArgument)
            {
                return "dac: CRC mode is not supported\r\n";
            }
            return (status == kStatus_Success) ? "OK\r\n" : APPDacError(status);
        default:
            return "dac: use dac <0..3> [0..2499] | dac id | dac reg 0x<addr> [0x<value>]\r\n";
    }
}

/*! @brief Carry out a command. Returns the reply, or NULL if there is none. */
static const char *APPRunCommand(app_cmd_t command, const app_cmd_args_t *args)
{
    switch (command)
    {
        case kAPP_CmdGpioLow:
            BOARD_IO_ControlWrite(false);
            return "OK\r\n";
        case kAPP_CmdGpioHigh:
            BOARD_IO_ControlWrite(true);
            return "OK\r\n";
        case kAPP_CmdPwm:
            /* The reply is the result, so that nobody has to ask for it: what was really set. */
            return (kStatus_Success == BOARD_IO_PwmSet(args->pwmHz)) ? APPPwmStatus() : "pwm: not ready\r\n";
        case kAPP_CmdPwmGet:
            return APPPwmStatus();
        case kAPP_CmdPwmBadArg:
            return "pwm: use pwm <1..2000 kHz, up to 3 decimals> | pwm 0 | pwm\r\n";
        case kAPP_CmdAdcStart:
            if (kADC_StreamIdle != ADC_StreamState())
            {
                return "adc: buffer full, send adc clear\r\n";
            }
            return (kStatus_Success == ADC_StreamStart(kADC_SourceInternal, args->seconds)) ? NULL :
                                                                                               "adc: not ready\r\n";
        case kAPP_CmdAdcBadArg:
            return "adc: use adc [1..60] or adc clear\r\n";
        case kAPP_CmdLtcStart:
            if (kADC_StreamIdle != ADC_StreamState())
            {
                return "adc: buffer full, send adc clear\r\n";
            }
            return (kStatus_Success == ADC_StreamStart(kADC_SourceLtc, args->seconds)) ? NULL : "ltc: not ready\r\n";
        case kAPP_CmdLtcRateSet:
        {
            status_t status = ADC_StreamSetRate(args->rateKhz);

            if (status == kStatus_Success)
            {
                return APPLtcRateStatus(); /* what was really set, so that nobody has to ask */
            }
            return (status == kStatus_InvalidArgument) ? "ltc: rate too high for the SPI-A clock\r\n" :
                                                         "adc: buffer full, send adc clear\r\n";
        }
        case kAPP_CmdLtcRateGet:
            return APPLtcRateStatus();
        case kAPP_CmdLtcTrigSet:
        {
            status_t status = ADC_StreamSetTrigger(args->trigTicks);

            if (status == kStatus_Success)
            {
                return "OK\r\n";
            }
            return (status == kStatus_InvalidArgument) ? "ltc: trig does not fit the period at this rate\r\n" :
                                                         "adc: buffer full, send adc clear\r\n";
        }
        case kAPP_CmdLtcTrigGet:
        {
            static char s_trigReply[64];

            (void)snprintf(s_trigReply, sizeof(s_trigReply), "ltc: trig %d ticks (SCK about %u ns after CNV falls)\r\n",
                           (int)ADC_StreamTrigger(), (unsigned)ADC_StreamSckDelayNs());
            return s_trigReply;
        }
        case kAPP_CmdLtcBadArg:
            return "ltc: use ltc [1..60] | ltc rate [400|800|1200|1600|2000] | ltc trig [-40..20]\r\n";
        case kAPP_CmdAdcClear:
            ADC_StreamReset();
            return "OK\r\n";
        case kAPP_CmdDacSet:
        case kAPP_CmdDacGet:
        case kAPP_CmdDacId:
        case kAPP_CmdDacRegRead:
        case kAPP_CmdDacRegWrite:
        case kAPP_CmdDacBadArg:
            return APPRunDacCommand(command, args);
        default:
            return NULL;
    }
}

/*! @brief The received packet is fully handled; accept the next one. */
static void APPReceiveNext(void)
{
    s_rxLen = 0U;
    (void)USB_DeviceCdcAcmRecv(s_cdcVcom.cdcAcmHandle, USB_CDC_VCOM_BULK_OUT_ENDPOINT, s_currRecvBuf,
                               g_UsbDeviceCdcVcomDicEndpoints[1].maxPacketSize);
#if defined(FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED) && (FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED > 0U) && \
    defined(USB_DEVICE_CONFIG_KEEP_ALIVE_MODE) && (USB_DEVICE_CONFIG_KEEP_ALIVE_MODE > 0U) &&             \
    defined(FSL_FEATURE_USB_KHCI_USB_RAM) && (FSL_FEATURE_USB_KHCI_USB_RAM > 0U)
    s_waitForDataReceive = 1;
    USB0->INTEN &= ~USB_INTEN_SOFTOKEN_MASK;
#endif
}

/*!
 * @brief With the bulk IN pipe idle, send the next thing owed for the received packet:
 * first its echo, then one reply per command in it.
 */
static void APPServePacket(void)
{
    if (0U == s_rxLen)
    {
        return;
    }
    if (s_echoPending)
    {
        s_echoPending = !APPSend(s_currRecvBuf, s_rxLen);
        return;
    }
    while (s_rxPos < s_rxLen)
    {
        app_cmd_args_t args = {0U};
        app_cmd_t command   = APP_CmdFeed(s_currRecvBuf[s_rxPos++], &args);
        const char *reply   = APPRunCommand(command, &args);
        if (NULL != reply)
        {
            (void)APPSend((const uint8_t *)reply, strlen(reply));
            return;
        }
        if (kADC_StreamRunning == ADC_StreamState())
        {
            return; /* the rest of the packet is handled as input during a capture */
        }
    }
    APPReceiveNext();
}

/*!
 * @brief Input during a capture: nothing is echoed or answered, only "adc clear" is acted on.
 * Does not wait for the bulk IN pipe, so the next packet can be received while blocks stream.
 */
static void APPParseDuringCapture(void)
{
    s_echoPending = false;
    while (s_rxPos < s_rxLen)
    {
        app_cmd_args_t ignored;

        if (kAPP_CmdAdcClear == APP_CmdFeed(s_currRecvBuf[s_rxPos++], &ignored))
        {
            ADC_StreamAbort();
            s_clearPending = true;
        }
    }
    APPReceiveNext();
}

/*! @brief The bulk IN pipe is idle: give it to the stream, a deferred reply or the received packet. */
static void APPServeTx(void)
{
    if (s_streamInFlight && (0U == s_pieceSize))
    {
        s_streamInFlight = false;
        ADC_StreamConsumed();
    }

    if (kADC_StreamRunning == ADC_StreamState())
    {
        if (!s_streamInFlight)
        {
            s_streamInFlight = ADC_StreamPeek(&s_pieceData, &s_pieceSize);
        }
        if (s_streamInFlight)
        {
            uint32_t chunk = MIN(s_pieceSize, STREAM_CHUNK_SIZE);

            if (APPSend(s_pieceData, chunk))
            {
                s_pieceData += chunk;
                s_pieceSize -= chunk;
            }
        }
    }
    else if (s_clearPending)
    {
        static const char ok[] = "OK\r\n";

        ADC_StreamReset();
        s_clearPending = !APPSend((const uint8_t *)ok, sizeof(ok) - 1U);
    }
    else
    {
        APPServePacket();
    }
}

/*!
 * @brief Application task function.
 *
 * This function runs the task for application.
 *
 * @return None.
 */
static void APPTask(void)
{
    uint32_t usbOsaCurrentSr;

    if (0U != s_linkReset)
    {
        s_linkReset      = 0U;
        /* A reset can arrive between the attach check and a send below. That send goes to a deinitialised
         * endpoint and never completes, so nothing else would mark the pipe idle again. */
        s_txBusy         = 0U;
        s_rxLen          = 0U;
        s_streamInFlight = false;
        s_pieceSize      = 0U;
        s_clearPending   = false;
        APP_CmdReset();
        ADC_StreamReset();
    }

    if ((1U == s_cdcVcom.attach) && (1U == s_cdcVcom.startTransactions))
    {
        /* endpoint callback length is USB_CANCELLED_TRANSFER_LENGTH (0xFFFFFFFFU) when transfer is canceled */
        if (0U == s_rxLen)
        {
            CDC_VCOM_BMEnterCritical(&usbOsaCurrentSr);
            if ((0U != s_recvSize) && (USB_CANCELLED_TRANSFER_LENGTH != s_recvSize))
            {
                s_rxLen       = s_recvSize;
                s_rxPos       = 0U;
                s_echoPending = true;
                s_recvSize    = 0U;
            }
            CDC_VCOM_BMExitCritical(usbOsaCurrentSr);
        }

        if ((0U != s_rxLen) && (kADC_StreamRunning == ADC_StreamState()))
        {
            APPParseDuringCapture();
        }

        if (0U == s_txBusy)
        {
            APPServeTx();
        }
#if defined(FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED) && (FSL_FEATURE_USB_KHCI_KEEP_ALIVE_ENABLED > 0U) && \
    defined(USB_DEVICE_CONFIG_KEEP_ALIVE_MODE) && (USB_DEVICE_CONFIG_KEEP_ALIVE_MODE > 0U) &&             \
    defined(FSL_FEATURE_USB_KHCI_USB_RAM) && (FSL_FEATURE_USB_KHCI_USB_RAM > 0U)
        if ((s_waitForDataReceive))
        {
            if (s_comOpen == 1)
            {
                /* Wait for all the packets been sent during opening the com port. Otherwise these packets may
                 * wake up the system.
                 */
                usb_echo("Waiting to enter lowpower ...\r\n");
                for (uint32_t i = 0U; i < 16000000U; ++i)
                {
                    __NOP(); /* delay */
                }

                s_comOpen = 0;
            }
            usb_echo("Enter lowpower\r\n");
            BOARD_DbgConsole_Deinit();
            USB0->INTEN &= ~USB_INTEN_TOKDNEEN_MASK;
            USB_EnterLowpowerMode();

            s_waitForDataReceive = 0;
            USB0->INTEN |= USB_INTEN_TOKDNEEN_MASK;
            BOARD_DbgConsole_Init();
            usb_echo("Exit  lowpower\r\n");
        }
#endif
    }
}

#if defined(__CC_ARM) || (defined(__ARMCC_VERSION)) || defined(__GNUC__)
int main(void)
#else
void main(void)
#endif
{
    BOARD_InitHardware();

    if (kStatus_Success != BOARD_IO_Init())
    {
        usb_echo("board_io init failed\r\n");
    }
    (void)DAC80504_Init(); /* output range 0..2.5 V; "dac id" tells whether a chip answers */
    ADC_StreamPrepare();

    APPInit();

    while (1)
    {
        APPTask();

#if USB_DEVICE_CONFIG_USE_TASK
        USB_DeviceTaskFn(s_cdcVcom.deviceHandle);
#endif
    }
}
