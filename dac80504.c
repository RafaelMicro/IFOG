#include <stdio.h>

#include "fsl_debug_console.h"

#include "board_io.h"
#include "dac80504.h"

#define FRAME_SIZE 3U
#define FRAME_READ 0x80U

_Static_assert(DAC80504_MV_TO_CODE(0U) == 0U, "dac zero");
_Static_assert(DAC80504_MV_TO_CODE(1250U) == 0x8000U, "dac half");
_Static_assert(DAC80504_MV_TO_CODE(2499U) == 65510U, "dac top");
_Static_assert(DAC80504_CODE_TO_MV(DAC80504_MV_TO_CODE(1U)) == 1U, "dac read back 1");
_Static_assert(DAC80504_CODE_TO_MV(DAC80504_MV_TO_CODE(1999U)) == 1999U, "dac read back 1999");
_Static_assert(DAC80504_ID_OK(0x0417U) && DAC80504_ID_OK(0x0497U), "dac id");
_Static_assert(!DAC80504_ID_OK(0x0000U) && !DAC80504_ID_OK(0xFFFFU) && !DAC80504_ID_OK(0x1417U), "dac id other");

/* One chip select cycle of 24 bits, shown on the debug console for bring-up. */
static status_t Frame(uint8_t first, uint16_t data, uint8_t rx[FRAME_SIZE])
{
    uint8_t tx[FRAME_SIZE] = {first, (uint8_t)(data >> 8U), (uint8_t)data};
    status_t status        = BOARD_IO_SpiTransfer(kBOARD_IO_SpiB, tx, rx, FRAME_SIZE);
    char line[40];

    /* Formatted here: the lite debug console pads with spaces, not zeros. */
    (void)snprintf(line, sizeof(line), "dac: tx %02x %02x %02x rx %02x %02x %02x", tx[0], tx[1], tx[2], rx[0], rx[1], rx[2]);
    PRINTF("%s\r\n", line);
    return status;
}

status_t DAC80504_Write(uint8_t reg, uint16_t value)
{
    uint8_t rx[FRAME_SIZE] = {0U};

    if ((reg > DAC80504_REG_LAST) || ((reg == DAC80504_REG_CONFIG) && (0U != (value & DAC80504_CONFIG_CRC_EN))))
    {
        return kStatus_InvalidArgument;
    }
    return Frame(reg, value, rx);
}

status_t DAC80504_Read(uint8_t reg, uint16_t *value)
{
    uint8_t rx[FRAME_SIZE] = {0U};
    uint8_t command        = (uint8_t)(FRAME_READ | reg);
    status_t status;

    if ((reg > DAC80504_REG_LAST) || (value == NULL))
    {
        return kStatus_InvalidArgument;
    }
    status = Frame(command, 0U, rx);
    if (status != kStatus_Success)
    {
        return status;
    }
    /* The answer comes during a second frame, here a no-operation. */
    status = Frame(DAC80504_REG_NOP, 0U, rx);
    if (status != kStatus_Success)
    {
        return status;
    }
    /* Nothing connected reads 0xFF, a looped MOSI reads the no-operation: neither echoes the command. */
    if (rx[0] != command)
    {
        return kStatus_NoData;
    }
    *value = (uint16_t)(((uint16_t)rx[1] << 8U) | rx[2]);
    return kStatus_Success;
}

status_t DAC80504_Init(void)
{
    return DAC80504_Write(DAC80504_REG_GAIN, DAC80504_GAIN_RANGE);
}

status_t DAC80504_SetMillivolts(uint8_t channel, uint32_t millivolts)
{
    status_t status;

    if ((channel >= DAC80504_CHANNELS) || (millivolts >= DAC80504_FULL_SCALE_MV))
    {
        return kStatus_InvalidArgument;
    }
    status = DAC80504_Init();
    if (status != kStatus_Success)
    {
        return status;
    }
    return DAC80504_Write((uint8_t)(DAC80504_REG_DAC0 + channel), (uint16_t)DAC80504_MV_TO_CODE(millivolts));
}

status_t DAC80504_GetMillivolts(uint8_t channel, uint32_t *millivolts)
{
    uint16_t code = 0U;
    status_t status;

    if ((channel >= DAC80504_CHANNELS) || (millivolts == NULL))
    {
        return kStatus_InvalidArgument;
    }
    status = DAC80504_Read((uint8_t)(DAC80504_REG_DAC0 + channel), &code);
    if (status == kStatus_Success)
    {
        *millivolts = DAC80504_CODE_TO_MV(code);
    }
    return status;
}
