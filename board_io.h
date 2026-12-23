/*
 * Header-pin I/O on LPCXpresso55S28.
 *
 *   SPI-A (HS SPI)         SCK PIO1_2 (P17-9),   MOSI PIO0_26 (P17-13),
 *                          MISO PIO1_3 (P17-11), SSEL1 PIO1_1 (P17-15)
 *                          External ADC LTC2323-16: SCK, MISO = its SDO1, CNV = SSEL1 or:
 *   CNV, timer version     PIO1_27 (P17-16), CTIMER0 MAT3 (adc_stream.c). Inverted: an external
 *                          inverter is needed between this pin and CNV.
 *   SPI-B (FLEXCOMM2)      SCK PIO1_23 (P18-8),  MOSI PIO1_24 (P18-10),
 *                          MISO PIO1_25 (P18-6), SSEL0 PIO1_26 (P18-18)
 *   PWM1 / PWM2 (inverse)  PIO1_10 (P18-3) / PIO1_17 (P18-19), see BOARD_IO_PwmSet
 *   Control output         PIO1_28 (P17-18)
 *   Voltage input          PIO0_23 (P19-4), ADC0 channel 0, side A, 0..3.3 V max
 *
 * Pin setup lives in board_io.c, not in the Config Tools generated pin_mux.c.
 */
#ifndef BOARD_IO_H_
#define BOARD_IO_H_

#include <stdbool.h>
#include "fsl_common.h"

/* Both buses: master, 8-bit, MSB first (a capture drives SPI-A with 16-bit words).
 * SPI-A mode 3 (external ADC, SCK idles high). SPI-B mode 1 (DAC80504 samples on the falling edge). */
/* 50 MHz, the most the HS SPI does as a master (datasheet 11.12). At 50 MHz the SDO must come back within
 * 6 ns of the falling SCK edge (half a period less the 4 ns set-up of the MCU), which a level shifter in each
 * direction can hardly do: if ext_raw comes out wrong, lower this first (25 MHz allows up to 1.2 MHz sampling;
 * ADC_StreamSetRate refuses the rates that no longer fit). */
#define BOARD_IO_SPIA_BAUD_HZ 50000000U /* HS SPI, PLL0 150 MHz / 3 = 50 MHz, / 1 */
/* FLEXCOMM2, 48 MHz / 4. A DAC80504 read needs SCK high and low for 25 ns each and has SDO valid 23 ns
 * after the rising edge, sampled on the falling one: an even divider gives both halves 41.7 ns. */
#define BOARD_IO_SPIB_BAUD_HZ 12000000U

#define BOARD_IO_ADC_VREF_MV 3300U /* assumed; verify by measurement */
#define BOARD_IO_ADC_COMMAND_ID 1U /* the command that samples the voltage input */

/*! @brief Convert a 12-bit ADC result to millivolts. */
#define BOARD_IO_ADC_RAW_TO_MV(raw) (((uint32_t)(raw) * BOARD_IO_ADC_VREF_MV) / 4096U)

typedef enum
{
    kBOARD_IO_SpiA = 0,
    kBOARD_IO_SpiB = 1,
} board_io_spi_t;

/*! @brief Configure the pins and peripherals. Call once, after the boot clocks are set. */
status_t BOARD_IO_Init(void);

/*! @brief True once this bus has been initialised. */
bool BOARD_IO_SpiReady(board_io_spi_t bus);

/*!
 * @brief Connect PIO1_27 to the timer output (CNV), or hold it high as a GPIO.
 * High is the idle level, before the first capture and after every one (CNV low, behind the inverter).
 * Held there, the external ADC sees no conversion pulses while the timer runs without SPI clocks:
 * pulses without clocks put an LTC2323 to sleep.
 */
void BOARD_IO_CnvFromTimer(bool fromTimer);

/* The PWM frequency range, in Hz. The low end: a stop waits up to 1.5 periods with interrupts off, which is
 * 1.5 ms at 1 kHz. The high end: a stop takes each pin off the timer with a write that needs about 100 ns, so
 * it stays inside a half period (no cut pulse) only up to about 2 MHz. */
#define BOARD_IO_PWM_MIN_HZ 1000U
#define BOARD_IO_PWM_MAX_HZ 2000000U

/*!
 * @brief Start the PWM pair at this frequency, 50 % each, PWM2 the inverse of PWM1; 0 stops it.
 *
 * The period is a whole number of ticks of the SCT clock (BOARD_IO_PwmClockHz, 150 MHz: 6.67 ns), the
 * nearest to the frequency asked for, so the frequency really set is clock / ticks (BOARD_IO_PwmTicks). One
 * tick is the finest step of the period and of the position of an edge; the step of the frequency is
 * about f^2 / clock: 0.0067 Hz at 1 kHz, 67 Hz at 100 kHz, 1.07 kHz at 400 kHz, 6.7 kHz at 1 MHz.
 * An odd number of ticks gives PWM2 one tick less than PWM1.
 *
 * Off, which is also the state after BOARD_IO_Init, both pins are held low. A start begins with a
 * PWM1 pulse while PWM2 is still low; a stop ends after a PWM2 pulse; no pulse is cut short. A call
 * while the pair runs stops it first, so both pins are low for a moment.
 * @return kStatus_InvalidArgument for 0 < freqHz < BOARD_IO_PWM_MIN_HZ or above BOARD_IO_PWM_MAX_HZ; the pair is
 *         left as it was.
 */
status_t BOARD_IO_PwmSet(uint32_t freqHz);

/*! @brief The SCT clock that counts the PWM period, in Hz. */
uint32_t BOARD_IO_PwmClockHz(void);

/*! @brief Ticks of the SCT clock in one PWM period; 0 while the PWM is off. */
uint32_t BOARD_IO_PwmTicks(void);

/*! @brief Drive the control output. */
void BOARD_IO_ControlWrite(bool high);

/*! @brief True once the ADC has been initialised and calibrated. */
bool BOARD_IO_AdcReady(void);

/*!
 * @brief Take one ADC sample.
 * @param raw Result, 0..4095. Unchanged when false is returned.
 * @return false if the ADC did not initialise or did not answer in time.
 */
bool BOARD_IO_AdcReadRaw(uint16_t *raw);

/*!
 * @brief Full-duplex blocking transfer. The chip select is asserted for the whole transfer.
 *
 * The wait is bounded by SPI_RETRY_TIMES (CMakeLists.txt), counted once per transfer.
 * The current value covers tens of kilobytes; raise it for longer transfers.
 *
 * @return kStatus_InvalidArgument for an unknown bus, a NULL buffer or len 0;
 *         kStatus_Fail if the bus did not initialise;
 *         kStatus_SPI_Timeout if the bus stalled.
 */
status_t BOARD_IO_SpiTransfer(board_io_spi_t bus, const uint8_t *tx, uint8_t *rx, size_t len);

#endif /* BOARD_IO_H_ */
