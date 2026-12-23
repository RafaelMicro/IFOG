/*
 * DAC80504 (four 16-bit voltage outputs) on SPI-B.
 *
 *   SCLK = SPI-B SCK, SDI = MOSI, SDO = MISO, CS = SSEL0 (see board_io.h)
 *
 * A frame is 24 bits: bit 23 read, bits 22:20 zero, bits 19:16 register address, bits 15:0 data.
 * A read takes two frames; the second returns the read bit, the address and the data.
 * The chip does not acknowledge writes. CRC mode is not supported.
 */
#ifndef DAC80504_H_
#define DAC80504_H_

#include <stdint.h>
#include "fsl_common.h"

#define DAC80504_CHANNELS      4U
#define DAC80504_FULL_SCALE_MV 2500U /* 2.5 V reference / 2, buffer gain 2 */

#define DAC80504_REG_NOP    0x0U
#define DAC80504_REG_ID     0x1U
#define DAC80504_REG_CONFIG 0x3U
#define DAC80504_REG_GAIN   0x4U
#define DAC80504_REG_DAC0   0x8U /* DAC1..3 follow */
#define DAC80504_REG_LAST   0xFU

#define DAC80504_CONFIG_CRC_EN 0x0800U
#define DAC80504_GAIN_RANGE    0x010FU /* reference divided by 2, every buffer gain 2: 0..2.5 V */

/*! @brief True for a DEVICE ID value of a 16-bit, 4-channel part (reset pin and version ignored). */
#define DAC80504_ID_OK(id) (((id) & 0xFF7CU) == 0x0414U)

#define DAC80504_MV_TO_CODE(mv)   ((((uint32_t)(mv) * 65536U) + (DAC80504_FULL_SCALE_MV / 2U)) / DAC80504_FULL_SCALE_MV)
#define DAC80504_CODE_TO_MV(code) ((((uint32_t)(code) * DAC80504_FULL_SCALE_MV) + 32768U) / 65536U)

/*! @brief Set the 0..2.5 V range. */
status_t DAC80504_Init(void);

/*!
 * @brief Write one register.
 * @return kStatus_InvalidArgument for a register above 0xF or a value that would turn CRC mode on;
 *         otherwise what the SPI transfer returns.
 */
status_t DAC80504_Write(uint8_t reg, uint16_t value);

/*! @brief Read one register. kStatus_NoData if the chip does not answer; value is then unchanged. */
status_t DAC80504_Read(uint8_t reg, uint16_t *value);

/*! @brief Set an output, 0..2499 mV. Writes the range first, in case it was changed. */
status_t DAC80504_SetMillivolts(uint8_t channel, uint32_t millivolts);

/*! @brief The output setting read back from the chip, assuming the 0..2.5 V range. */
status_t DAC80504_GetMillivolts(uint8_t channel, uint32_t *millivolts);

#endif /* DAC80504_H_ */
