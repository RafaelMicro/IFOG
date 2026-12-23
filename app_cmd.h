/*
 * Line commands received on the USB virtual COM:
 *   "gpio 1", "gpio 0"
 *   "pwm K" (K kHz, BOARD_IO_PWM_MIN_HZ..MAX_HZ, up to 3 decimals: "pwm 100", "pwm 123.456"), "pwm 0" (off),
 *   "pwm" (read back what is set)
 *   "adc", "adc N" (internal ADC, one sample per second for N seconds, 1 or 2 digits, up to
 *   ADC_STREAM_MAX_SECONDS), "adc clear" (stops either capture)
 *   "ltc", "ltc N" (LTC2323-16 at the chosen rate for N seconds), "ltc rate" (read the rate),
 *   "ltc rate K" (K kHz, one of ADC_STREAM_RATES_KHZ), "ltc trig" (read the SPI trigger position),
 *   "ltc trig T" (T ticks from the CNV fall, -40..20, see ADC_StreamSetTrigger)
 *   "dac C" (read channel C, 0..3), "dac C MV" (set it, 0..2499 mV), "dac id",
 *   "dac reg 0xA" (read register), "dac reg 0xA 0xVVVV" (write it)
 * A command is a whole line, matched exactly, ended by CR or LF.
 */
#ifndef APP_CMD_H_
#define APP_CMD_H_

#include <stdint.h>

typedef enum
{
    kAPP_CmdNone = 0,
    kAPP_CmdGpioLow,
    kAPP_CmdGpioHigh,
    kAPP_CmdPwm,
    kAPP_CmdPwmGet,
    kAPP_CmdPwmBadArg, /* a line starting "pwm " that is none of the forms above */
    kAPP_CmdAdcStart,
    kAPP_CmdAdcClear,
    kAPP_CmdAdcBadArg, /* a line starting "adc " that is neither of the two above */
    kAPP_CmdLtcStart,
    kAPP_CmdLtcRateSet,
    kAPP_CmdLtcRateGet,
    kAPP_CmdLtcTrigSet,
    kAPP_CmdLtcTrigGet,
    kAPP_CmdLtcBadArg, /* "ltc" followed by anything but the forms above */
    kAPP_CmdDacSet,
    kAPP_CmdDacGet,
    kAPP_CmdDacId,
    kAPP_CmdDacRegRead,
    kAPP_CmdDacRegWrite,
    kAPP_CmdDacBadArg, /* "dac" or a line starting "dac " that is none of the above */
} app_cmd_t;

typedef struct
{
    uint32_t seconds; /* AdcStart, LtcStart */
    uint32_t rateKhz; /* LtcRateSet */
    int32_t trigTicks; /* LtcTrigSet */
    uint32_t pwmHz;   /* Pwm: 0 is off, else BOARD_IO_PWM_MIN_HZ..MAX_HZ */
    uint8_t channel;  /* DacSet, DacGet */
    uint8_t reg;      /* DacRegRead, DacRegWrite */
    uint16_t value;   /* DacSet: mV; DacRegWrite: register value */
} app_cmd_args_t;

/*!
 * @brief Take one received byte; returns a command when CR/LF ends a matching line.
 * Only the members listed for the returned command are meaningful.
 */
app_cmd_t APP_CmdFeed(uint8_t byte, app_cmd_args_t *args);

/*! @brief Forget a partly received line. */
void APP_CmdReset(void);

#endif /* APP_CMD_H_ */
