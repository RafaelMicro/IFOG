/*
 * Header-pin I/O on LPCXpresso55S28. See board_io.h.
 */
#include "board_io.h"


#include "fsl_anactrl.h"
#include "fsl_clock.h"
#include "fsl_debug_console.h"
#include "fsl_gpio.h"
#include "fsl_iocon.h"
#include "fsl_lpadc.h"
#include "fsl_power.h"
#include "fsl_reset.h"
#include "fsl_sctimer.h"
#include "fsl_spi.h"

/*******************************************************************************
 * Definitions
 ******************************************************************************/
#define CONTROL_PORT 1U
#define CONTROL_PIN  28U /* PIO1_28 */

#define CNV_PORT 1U
#define CNV_PIN  27U /* PIO1_27 */

#define PWM_PORT 1U
#define PWM1_PIN 10U /* PIO1_10 */
#define PWM2_PIN 17U /* PIO1_17 */

#define SPI_BUS_COUNT 2U

#define ADC_CHANNEL         0U
#define ADC_TRIGGER_ID      0U
#define ADC_OFFSET_VALUE    0x10
#define ADC_RESULT_SHIFT    3U /* 12-bit result sits in bits 14:3 */
#define ADC_READ_TIMEOUT_US 1000U

/*! Digital pin, no pull, standard slew rate. */
#define PIN_DIGITAL(func) ((uint32_t)(func) | IOCON_DIGITAL_EN)
/*! Digital output with fast slew rate, for the SPI-A outputs: SCK high and low last 20 ns each. */
#define PIN_DIGITAL_FAST(func) (PIN_DIGITAL(func) | IOCON_SLEW_FAST)
/*! SPI data input: pulled up so it reads 0xFF when nothing is connected. */
#define PIN_SPI_MISO(func) (PIN_DIGITAL(func) | IOCON_MODE_PULLUP)

/*******************************************************************************
 * Variables
 ******************************************************************************/
static bool s_adcReady = false;
static uint32_t s_pwmHandOver; /* SCT0 count at which PWM1 falls and PWM2 rises; 0 while the PWM is off */
static uint32_t s_pwmTicks;    /* SCT0 clock ticks in one PWM period; 0 while the PWM is off */

static SPI_Type *const s_spiBase[SPI_BUS_COUNT] = {SPI8, SPI2};
static bool s_spiReady[SPI_BUS_COUNT];

/* A stalled SPI must not stop start-up: the SDK waits forever when this is 0. */
_Static_assert(SPI_RETRY_TIMES > 0U, "spi wait has no timeout");
/* An unconnected MISO must read a fixed level, so a missing loopback jumper always fails. */
_Static_assert((PIN_SPI_MISO(IOCON_FUNC6) & IOCON_PIO_MODE_MASK) == IOCON_MODE_PULLUP, "miso floats");

_Static_assert(BOARD_IO_ADC_RAW_TO_MV(0U) == 0U, "adc zero");
_Static_assert(BOARD_IO_ADC_RAW_TO_MV(2048U) == 1650U, "adc half");
_Static_assert(BOARD_IO_ADC_RAW_TO_MV(4095U) == 3299U, "adc full");

/*******************************************************************************
 * Code
 ******************************************************************************/
static void ControlInit(void)
{
    const gpio_pin_config_t config = {kGPIO_DigitalOutput, 0U};

    /* The output level is written before the direction, so the pin starts low. */
    GPIO_PinInit(GPIO, CONTROL_PORT, CONTROL_PIN, &config);
    IOCON_PinMuxSet(IOCON, CONTROL_PORT, CONTROL_PIN, PIN_DIGITAL(IOCON_FUNC0));
}

void BOARD_IO_CnvFromTimer(bool fromTimer)
{
    if (fromTimer)
    {
        IOCON_PinMuxSet(IOCON, CNV_PORT, CNV_PIN, PIN_DIGITAL(IOCON_FUNC3)); /* CTIMER0_MAT3 */
    }
    else
    {
        const gpio_pin_config_t config = {kGPIO_DigitalOutput, 1U};

        GPIO_PinInit(GPIO, CNV_PORT, CNV_PIN, &config);
        IOCON_PinMuxSet(IOCON, CNV_PORT, CNV_PIN, PIN_DIGITAL(IOCON_FUNC0));
    }
}

/* Both pins as GPIO outputs driving low: the state at boot and while the PWM is off. */
static void PwmPinsLow(void)
{
    const gpio_pin_config_t config = {kGPIO_DigitalOutput, 0U};

    GPIO_PinInit(GPIO, PWM_PORT, PWM1_PIN, &config);
    GPIO_PinInit(GPIO, PWM_PORT, PWM2_PIN, &config);
    IOCON_PinMuxSet(IOCON, PWM_PORT, PWM1_PIN, PIN_DIGITAL(IOCON_FUNC0));
    IOCON_PinMuxSet(IOCON, PWM_PORT, PWM2_PIN, PIN_DIGITAL(IOCON_FUNC0));
}

/*
 * Stop a running pair without cutting a pulse: take each pin off the SCT while it is low anyway,
 * PWM1 just after its pulse, PWM2 just after the one that follows. Interrupts are off so that both
 * writes land inside their half period; this takes at most about one and a half periods.
 */
static void PwmStop(void)
{
    uint32_t primask = DisableGlobalIRQ();

    while (SCT0->COUNT > s_pwmHandOver) /* get into the PWM1 half ... */
    {
    }
    while (SCT0->COUNT <= s_pwmHandOver) /* ... and see it end */
    {
    }
    IOCON_PinMuxSet(IOCON, PWM_PORT, PWM1_PIN, PIN_DIGITAL(IOCON_FUNC0));
    while (SCT0->COUNT > s_pwmHandOver) /* the end of the PWM2 half */
    {
    }
    IOCON_PinMuxSet(IOCON, PWM_PORT, PWM2_PIN, PIN_DIGITAL(IOCON_FUNC0));
    EnableGlobalIRQ(primask);

    SCTIMER_StopTimer(SCT0, (uint32_t)kSCTIMER_Counter_U);
    s_pwmHandOver = 0U;
}

status_t BOARD_IO_PwmSet(uint32_t freqHz)
{
    sctimer_config_t config;
    uint32_t periodEvent;
    uint32_t pulseEvent;
    uint32_t ticks;
    uint32_t periodMatch;
    status_t status;

    if ((freqHz != 0U) && ((freqHz < BOARD_IO_PWM_MIN_HZ) || (freqHz > BOARD_IO_PWM_MAX_HZ)))
    {
        return kStatus_InvalidArgument; /* before anything is touched: a running pair keeps running */
    }
    if (s_pwmHandOver != 0U)
    {
        PwmStop(); /* a change of frequency goes through a stop as well */
    }
    s_pwmTicks = 0U;
    PwmPinsLow();

    SCTIMER_GetDefaultConfig(&config);
    status = SCTIMER_Init(SCT0, &config); /* resets SCT0, leaving it stopped, and the driver's event count */
    if ((status != kStatus_Success) || (freqHz == 0U))
    {
        return status;
    }

    /*
     * The period is a whole number of SCT clock ticks, the nearest to the frequency asked for. SCTIMER_SetupPwm
     * is not used: it takes the frequency in whole Hz and divides, so below about 12 kHz it cannot reach every
     * period the counter has.
     */
    ticks       = (BOARD_IO_PwmClockHz() + (freqHz / 2U)) / freqHz;
    periodMatch = ticks - 1U; /* the counter runs 0..periodMatch */
    status = SCTIMER_CreateAndScheduleEvent(SCT0, kSCTIMER_MatchEventOnly, periodMatch, 0U, kSCTIMER_Counter_U,
                                            &periodEvent);
    if (status == kStatus_Success)
    {
        status = SCTIMER_CreateAndScheduleEvent(SCT0, kSCTIMER_MatchEventOnly, periodMatch / 2U, 0U,
                                                kSCTIMER_Counter_U, &pulseEvent);
    }
    if (status != kStatus_Success)
    {
        return status;
    }
    SCTIMER_SetupCounterLimitAction(SCT0, kSCTIMER_Counter_U, periodEvent);

    /* PWM1: set at the end of the period, cleared half way, so high for the first half. */
    SCTIMER_SetupOutputSetAction(SCT0, (uint32_t)kSCTIMER_Out_3, periodEvent);
    SCTIMER_SetupOutputClearAction(SCT0, (uint32_t)kSCTIMER_Out_3, pulseEvent);
    /* PWM2: the opposite actions, so always the inverse of PWM1 (no dead time). */
    SCTIMER_SetupOutputClearAction(SCT0, (uint32_t)kSCTIMER_Out_4, periodEvent);
    SCTIMER_SetupOutputSetAction(SCT0, (uint32_t)kSCTIMER_Out_4, pulseEvent);

    /*
     * Start with both outputs low and the counter on the period match: the first clock raises PWM1, and the
     * pair alternates from there. Both registers can be written only while the counter is halted.
     */
    SCT0->OUTPUT &= ~((1UL << (uint32_t)kSCTIMER_Out_3) | (1UL << (uint32_t)kSCTIMER_Out_4));
    SCT0->COUNT = periodMatch;

    IOCON_PinMuxSet(IOCON, PWM_PORT, PWM1_PIN, PIN_DIGITAL(IOCON_FUNC4)); /* SCT0_OUT3 */
    IOCON_PinMuxSet(IOCON, PWM_PORT, PWM2_PIN, PIN_DIGITAL(IOCON_FUNC4)); /* SCT0_OUT4 */

    SCTIMER_StartTimer(SCT0, (uint32_t)kSCTIMER_Counter_U);
    s_pwmHandOver = periodMatch / 2U; /* the count of the pulse event: PWM1 falls and PWM2 rises there */
    s_pwmTicks    = ticks;
    return kStatus_Success;
}

uint32_t BOARD_IO_PwmClockHz(void)
{
    return CLOCK_GetFreq(kCLOCK_BusClk);
}

uint32_t BOARD_IO_PwmTicks(void)
{
    return s_pwmTicks;
}

static status_t AdcInit(void)
{
    lpadc_config_t config;
    lpadc_conv_command_config_t command;
    lpadc_conv_trigger_config_t trigger;
    status_t status;
    uint16_t raw;

    /* Analog function: digital buffer off, analog switch closed. */
    IOCON_PinMuxSet(IOCON, 0U, 23U, (uint32_t)IOCON_FUNC0 | IOCON_ANALOG_EN | IOCON_PIO_ASW(1U));

    CLOCK_SetClkDiv(kCLOCK_DivAdcAsyncClk, 8U, true);
    CLOCK_AttachClk(kMAIN_CLK_to_ADC_CLK);
    POWER_DisablePD(kPDRUNCFG_PD_LDOGPADC);
    ANACTRL_Init(ANACTRL);
    ANACTRL_EnableVref1V(ANACTRL, true);

    LPADC_GetDefaultConfig(&config);
    config.powerLevelMode          = kLPADC_PowerLevelAlt4;
    config.enableAnalogPreliminary = false; /* set after a first conversion, UM11126 38.7.1.1 */
    config.referenceVoltageSource  = kLPADC_ReferenceVoltageAlt2;
    LPADC_Init(ADC0, &config);

    LPADC_GetDefaultConvCommandConfig(&command);
    command.channelNumber = ADC_CHANNEL;
    LPADC_SetConvCommandConfig(ADC0, BOARD_IO_ADC_COMMAND_ID, &command);

    LPADC_GetDefaultConvTriggerConfig(&trigger);
    trigger.targetCommandId       = BOARD_IO_ADC_COMMAND_ID;
    trigger.enableHardwareTrigger = false;
    LPADC_SetConvTriggerConfig(ADC0, ADC_TRIGGER_ID, &trigger);

    /*
     * UM11126 38.7.1.1: start one conversion with PWREN = 0, then pre-enable the analog part.
     * CFG ignores writes while the ADC is enabled (38.6.7, seen on this board), so disable it for
     * that write. Without PWREN every timer trigger waits the 27 us power-up delay.
     */
    s_adcReady = true;
    if (!BOARD_IO_AdcReadRaw(&raw))
    {
        s_adcReady = false;
        return kStatus_Fail;
    }
    s_adcReady = false; /* until calibrated */
    LPADC_Enable(ADC0, false);
    ADC0->CFG |= ADC_CFG_PWREN_MASK;
    LPADC_Enable(ADC0, true);
    if (0U == (ADC0->CFG & ADC_CFG_PWREN_MASK))
    {
        return kStatus_Fail;
    }

    LPADC_SetOffsetValue(ADC0, ADC_OFFSET_VALUE, ADC_OFFSET_VALUE);
    SDK_DelayAtLeastUs(1U, SystemCoreClock);
    /* The timeouts are set in CMakeLists.txt; without them these loops never end. */
    LPADC_PrepareAutoCalibration(ADC0);
    status = LPADC_FinishAutoCalibration(ADC0);
    if (status != kStatus_Success)
    {
        return status;
    }

    s_adcReady = true;
    return kStatus_Success;
}

static status_t SpiBusInit(board_io_spi_t bus, spi_ssel_t ssel, uint32_t baudHz, uint32_t clockHz,
                           spi_clock_polarity_t polarity, spi_clock_phase_t phase, uint8_t postDelay)
{
    spi_master_config_t config;
    status_t status;

    SPI_MasterGetDefaultConfig(&config); /* 8-bit, MSB first */
    config.polarity = polarity;
    config.phase    = phase;
    config.baudRate_Bps = baudHz;
    config.sselNum      = ssel;
    config.sselPol      = kSPI_SpolActiveAllLow;
    /* SCK clocks between the last edge and chip select rising. */
    config.delayConfig.postDelay = postDelay;

    status           = SPI_MasterInit(s_spiBase[bus], &config, clockHz);
    s_spiReady[bus]  = (status == kStatus_Success);
    return status;
}

static status_t SpiInit(void)
{
    status_t statusA;
    status_t statusB;

    /* HS SPI: PLL0 (150 MHz, set by the boot clocks) / 3 = 50 MHz. */
    CLOCK_SetClkDiv(kCLOCK_DivPll0Clk, 0U, true);
    CLOCK_SetClkDiv(kCLOCK_DivPll0Clk, 3U, false);
    CLOCK_AttachClk(kPLL0_DIV_to_HSLSPI);

    /* FLEXCOMM2: FRO HF (96 MHz) / 2 = 48 MHz. */
    CLOCK_SetupFROClocking(96000000U);
    CLOCK_SetClkDiv(kCLOCK_DivFrohfClk, 0U, true);
    CLOCK_SetClkDiv(kCLOCK_DivFrohfClk, 2U, false);
    CLOCK_AttachClk(kFRO_HF_DIV_to_FLEXCOMM2);

    RESET_PeripheralReset(kHSLSPI_RST_SHIFT_RSTn);
    RESET_PeripheralReset(kFC2_RST_SHIFT_RSTn);

    /* SPI-A */
    IOCON_PinMuxSet(IOCON, 1U, 2U, PIN_DIGITAL_FAST(IOCON_FUNC6));  /* HS_SPI_SCK */
    IOCON_PinMuxSet(IOCON, 0U, 26U, PIN_DIGITAL_FAST(IOCON_FUNC9)); /* HS_SPI_MOSI */
    IOCON_PinMuxSet(IOCON, 1U, 3U, PIN_SPI_MISO(IOCON_FUNC6));      /* HS_SPI_MISO */
    IOCON_PinMuxSet(IOCON, 1U, 1U, PIN_DIGITAL_FAST(IOCON_FUNC5));  /* HS_SPI_SSEL1 */
    BOARD_IO_CnvFromTimer(false); /* the other CNV, inverted outside: idles high until a capture */

    /* SPI-B */
    IOCON_PinMuxSet(IOCON, 1U, 23U, PIN_DIGITAL(IOCON_FUNC1)); /* FC2_SCK */
    IOCON_PinMuxSet(IOCON, 1U, 24U, PIN_DIGITAL(IOCON_FUNC1)); /* FC2 MOSI */
    IOCON_PinMuxSet(IOCON, 1U, 25U, PIN_SPI_MISO(IOCON_FUNC1)); /* FC2 MISO */
    IOCON_PinMuxSet(IOCON, 1U, 26U, PIN_DIGITAL(IOCON_FUNC1)); /* FC2_SSEL0 */

    /* SPI-A, mode 3: the external ADC has bit 15 out when CNV falls and keeps it through the first
     * falling edge, so each bit is taken on the rising edge after a falling one. Mode 0 would take bit 15
     * twice and never bit 0. It also wants 19.1 ns from the last clock to CNV rising; one SCK is 20 ns. */
    statusA = SpiBusInit(kBOARD_IO_SpiA, kSPI_Ssel1, BOARD_IO_SPIA_BAUD_HZ, CLOCK_GetHsLspiClkFreq(),
                         kSPI_ClockPolarityActiveLow, kSPI_ClockPhaseSecondEdge, 1U);
    statusB = SpiBusInit(kBOARD_IO_SpiB, kSPI_Ssel0, BOARD_IO_SPIB_BAUD_HZ, CLOCK_GetFlexCommClkFreq(2U),
                         kSPI_ClockPolarityActiveHigh, kSPI_ClockPhaseSecondEdge, 0U);

    return (statusA != kStatus_Success) ? statusA : statusB;
}

status_t BOARD_IO_Init(void)
{
    status_t spiStatus;
    status_t pwmStatus;
    status_t adcStatus;

    CLOCK_EnableClock(kCLOCK_Iocon);
    CLOCK_EnableClock(kCLOCK_Gpio1);

    ControlInit();

    /* Run every part even if one fails; report the first failure. */
    spiStatus = SpiInit();
    pwmStatus = BOARD_IO_PwmSet(0U); /* off until a command asks for it */
    adcStatus = AdcInit();

    if (spiStatus != kStatus_Success)
    {
        return spiStatus;
    }
    return (pwmStatus != kStatus_Success) ? pwmStatus : adcStatus;
}

status_t BOARD_IO_SpiTransfer(board_io_spi_t bus, const uint8_t *tx, uint8_t *rx, size_t len)
{
    spi_transfer_t transfer;

    if (((uint32_t)bus >= SPI_BUS_COUNT) || (tx == NULL) || (rx == NULL) || (len == 0U))
    {
        return kStatus_InvalidArgument;
    }
    if (!s_spiReady[bus])
    {
        return kStatus_Fail;
    }

    transfer.txData      = (uint8_t *)tx;
    transfer.rxData      = rx;
    transfer.dataSize    = len;
    transfer.configFlags = kSPI_FrameAssert;

    return SPI_MasterTransferBlocking(s_spiBase[bus], &transfer);
}

bool BOARD_IO_SpiReady(board_io_spi_t bus)
{
    return ((uint32_t)bus < SPI_BUS_COUNT) && s_spiReady[bus];
}

void BOARD_IO_ControlWrite(bool high)
{
    GPIO_PinWrite(GPIO, CONTROL_PORT, CONTROL_PIN, high ? 1U : 0U);
}

bool BOARD_IO_AdcReady(void)
{
    return s_adcReady;
}

bool BOARD_IO_AdcReadRaw(uint16_t *raw)
{
    lpadc_conv_result_t result;

    if (!s_adcReady || (raw == NULL))
    {
        return false;
    }

    LPADC_DoSoftwareTrigger(ADC0, 1UL << ADC_TRIGGER_ID);
    for (uint32_t waited = 0U; waited < ADC_READ_TIMEOUT_US; waited++)
    {
        if (LPADC_GetConvResult(ADC0, &result, 0U))
        {
            *raw = (uint16_t)(result.convValue >> ADC_RESULT_SHIFT);
            return true;
        }
        SDK_DelayAtLeastUs(1U, SystemCoreClock);
    }
    return false;
}
