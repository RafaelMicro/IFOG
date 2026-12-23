/*
 * One capture, streamed while it is sampled. The internal ADC and the external LTC2323-16 are captured
 * separately, one at a time:
 *
 *   internal ADC   1 sample per second, 1..ADC_STREAM_MAX_SECONDS samples.
 *   LTC2323-16     ADC_StreamSetRate rate, free running for 1..ADC_STREAM_MAX_SECONDS seconds.
 *
 * Wire format, in order:
 *   "ADC3 src=<0|1> rate=<hz> count=<n> vref_mv=<mv>\r\n"     src 0 internal ADC, 1 LTC2323-16
 *   blocks: "ADCB" + uint32 LE n + n x 16 bit LE: src 0 internal raw (uint16, 0..4095), src 1 LTC2323-16 (int16)
 *   end:    "ADCB" + uint32 LE 0, then "END sent=<n> overrun=<0|1> aborted=<0|1>\r\n"
 *
 * The caller owns the transport: it takes a piece with ADC_StreamPeek, sends it, and calls
 * ADC_StreamConsumed once the transfer has completed. Call everything from the main loop.
 */
#ifndef ADC_STREAM_H_
#define ADC_STREAM_H_

#include <stdbool.h>
#include <stdint.h>
#include "fsl_common.h"

typedef enum
{
    kADC_SourceInternal = 0, /* ADC0 channel 0, one sample per second */
    kADC_SourceLtc      = 1, /* LTC2323-16 on SPI-A */
} adc_source_t;

/* LTC2323-16 sample rates, in kHz, that ADC_StreamSetRate accepts. The USB link has to carry 2 bytes per
 * sample: 4 MB/s at 2 MHz (measured, 60 s without overrun). */
#define ADC_STREAM_RATES_KHZ     {400U, 800U, 1200U, 1600U, 2000U}
#define ADC_STREAM_RATE_COUNT    5U
#define ADC_STREAM_DEFAULT_RATE_KHZ 400U
/* Capture length in seconds, chosen by command. The tools assume the same limits. */
#define ADC_STREAM_DEFAULT_SECONDS 2U
#define ADC_STREAM_MAX_SECONDS     60U
#define ADC_STREAM_BLOCK_SAMPLES 512U /* the LTC2323-16 gets two SPI words a sample: 1024 DMA transfers a block, the most one descriptor does */
#define ADC_STREAM_BLOCK_COUNT   72U /* 144 KB of samples, about 18 ms of slack at 2 MHz, 91 ms at 400 kHz */

typedef enum
{
    kADC_StreamIdle = 0,
    kADC_StreamRunning, /* until the end marker has been sent */
    kADC_StreamDone,    /* waits for ADC_StreamReset */
} adc_stream_state_t;

adc_stream_state_t ADC_StreamState(void);

/*!
 * @brief Start sampling for this many seconds. Only from Idle.
 * kStatus_InvalidArgument outside 1..ADC_STREAM_MAX_SECONDS.
 */
status_t ADC_StreamStart(adc_source_t source, uint32_t seconds);

/*!
 * @brief Choose the LTC2323-16 sample rate. Only from Idle.
 * @param rateKhz one of ADC_STREAM_RATES_KHZ.
 * @return kStatus_InvalidArgument for any other value, or a rate whose conversion and SPI word do not fit
 *         in one period at the SPI-A clock; kStatus_Fail if not Idle.
 */
status_t ADC_StreamSetRate(uint32_t rateKhz);

/*! @brief The rate the next LTC2323-16 capture really runs at, in Hz (the timer divides its clock by whole ticks). */
uint32_t ADC_StreamRateHz(void);

/*! @brief The rate chosen with ADC_StreamSetRate, in kHz. */
uint32_t ADC_StreamRateKhz(void);

/*!
 * @brief Where the SPI word is triggered, in timer ticks (6.67 ns) from the CNV fall; negative is earlier.
 * It sets the time from the CNV fall to the first SCK edge: about 146 ns + ticks x 6.67 ns (146 ns is the
 * start-up lag measured on the board). Only from Idle; kStatus_InvalidArgument outside
 * ADC_STREAM_TRIG_MIN..MAX or if the word then no longer fits the period at the current rate.
 */
#define ADC_STREAM_TRIG_MIN (-40)
#define ADC_STREAM_TRIG_MAX 20
status_t ADC_StreamSetTrigger(int32_t ticks);

/*! @brief The trigger position set with ADC_StreamSetTrigger. */
int32_t ADC_StreamTrigger(void);

/*! @brief The estimated time from the CNV fall to the first SCK edge, in ns. */
uint32_t ADC_StreamSckDelayNs(void);

/*! @brief Stop sampling early. What is buffered is still sent, then the end marker. */
void ADC_StreamAbort(void);

/*! @brief Stop sampling, drop everything, go to Idle. */
void ADC_StreamReset(void);

/*! @brief The next piece to send. False if there is none yet. */
bool ADC_StreamPeek(const uint8_t **data, uint32_t *size);

/*! @brief The piece returned by the last ADC_StreamPeek has been sent. */
void ADC_StreamConsumed(void);

/*! @brief Call once at boot, before the first capture. */
void ADC_StreamPrepare(void);

#endif /* ADC_STREAM_H_ */
