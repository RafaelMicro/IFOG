#include <stdio.h>
#include <string.h>

#include "fsl_clock.h"
#include "fsl_ctimer.h"
#include "fsl_debug_console.h"
#include "fsl_dma.h"
#include "fsl_inputmux.h"

#include "adc_stream.h"
#include "board_io.h"

#ifndef ADC_STREAM_TEST_PATTERN
#define ADC_STREAM_TEST_PATTERN 0 /* 1: the LTC2323-16 capture sends counting data instead of SPI words */
#endif

#define STREAM_IRQ_PRIORITY 4U /* below USB */

/* The longest capture must have a sample count that fits in 32 bits (2 MHz for 60 s). */
_Static_assert(2000000ULL * ADC_STREAM_MAX_SECONDS <= UINT32_MAX, "sample count of the longest capture");

/* A block as it goes on the wire. */
typedef struct
{
    uint8_t magic[4];
    uint32_t count;
    /* internal raw (uint16), or LTC2323-16 result (int16). The DMA fills up to 2 words a sample, see
     * EXT_WORDS_PER_SAMPLE; the samples are then packed to the start of the array. */
    uint16_t data[2U * ADC_STREAM_BLOCK_SAMPLES];
} stream_block_t;

#define STREAM_BLOCK_HEADER_SIZE 8U /* magic and count */
_Static_assert(sizeof(stream_block_t) == (STREAM_BLOCK_HEADER_SIZE + (4U * ADC_STREAM_BLOCK_SAMPLES)),
               "the data of a block is two words a sample");

typedef enum
{
    kPieceHeader,
    kPieceBlock,
    kPieceEnd,
} stream_piece_t;

static stream_block_t s_ring[ADC_STREAM_BLOCK_COUNT];
static volatile uint32_t s_produced; /* blocks filled */
static volatile uint32_t s_consumed; /* blocks sent */
static volatile uint32_t s_captured; /* samples filled */
static volatile uint32_t s_total;    /* samples this capture wants; set before the source starts */
static volatile bool s_producing;
static volatile bool s_overrun;

static adc_stream_state_t s_state;
static adc_source_t s_source;
static stream_piece_t s_piece; /* what the last peek returned */
static bool s_aborted;
static bool s_headerSent;
static uint32_t s_sent; /* samples sent */
static char s_header[72];
static uint32_t s_headerSize;
static uint8_t s_end[72];
static bool s_extReady; /* the LTC2323-16 side is set up: its timer is clocked and its registers may be touched */
static bool s_intReady; /* the internal ADC's 1 s timer is set up */

static const uint32_t s_ratesKhz[ADC_STREAM_RATE_COUNT] = ADC_STREAM_RATES_KHZ;
static uint32_t s_rateKhz = ADC_STREAM_DEFAULT_RATE_KHZ;
static uint32_t s_ticks; /* LTC2323-16 timer ticks per sample, set when its capture starts */

/*******************************************************************************
 * Sample sources
 ******************************************************************************/
static void HardwareStop(void);

static void SourceStop(void)
{
    s_producing = false;
    HardwareStop();
}

/* The block at s_produced now holds `count` samples. Called from the main loop (internal ADC) or from the
 * DMA interrupt (LTC2323-16). */
static void BlockDone(uint32_t count)
{
    stream_block_t *block = &s_ring[s_produced % ADC_STREAM_BLOCK_COUNT];

    (void)memcpy(block->magic, "ADCB", sizeof(block->magic));
    block->count = count;
    s_captured += count;
    s_produced++;

    if (s_captured >= s_total)
    {
        SourceStop();
    }
    /* Stop while one block is still free, so a source already writing it harms nothing. */
    else if ((s_produced - s_consumed) >= (ADC_STREAM_BLOCK_COUNT - 1U))
    {
        s_overrun = true;
        SourceStop();
    }
}

/*
 * Internal ADC: CTIMER1 matches once a second, and the main loop (ADC_StreamPeek -> SourcePoll) takes one
 * conversion for each match, the first at once. One sample is one block, so it goes out as it is taken.
 */
static volatile bool s_intDue;

static status_t IntSourceStart(uint32_t *rateHz)
{
    ctimer_config_t config;
    ctimer_match_config_t match = {0};

    if (!BOARD_IO_AdcReady())
    {
        return kStatus_Fail;
    }
    if (!s_intReady)
    {
        CLOCK_AttachClk(kMAIN_CLK_to_CTIMER1);
        CTIMER_GetDefaultConfig(&config);
        CTIMER_Init(CTIMER1, &config);
        s_intReady = true;
    }

    match.matchValue         = CLOCK_GetCTimerClkFreq(1U) - 1U; /* one second */
    match.enableCounterReset = true;
    match.enableInterrupt    = false; /* SetupMatch would enable the NVIC line, and there is no handler */
    match.outControl         = kCTIMER_Output_NoAction;

    CTIMER_StopTimer(CTIMER1);
    CTIMER_Reset(CTIMER1);
    CTIMER_ClearStatusFlags(CTIMER1, (uint32_t)kCTIMER_Match0Flag);
    CTIMER_SetupMatch(CTIMER1, kCTIMER_Match_0, &match);
    /* The flag is polled. MR0I is set in case the flag only latches with it; the NVIC line stays off. */
    CTIMER1->MCR |= CTIMER_MCR_MR0I_MASK;
    (void)DisableIRQ(CTIMER1_IRQn);
    s_intDue = true;
    CTIMER_StartTimer(CTIMER1);
    *rateHz = 1U;
    return kStatus_Success;
}

static void IntPoll(void)
{
    uint16_t raw;

    if (!s_producing)
    {
        return;
    }
    if (0U != (CTIMER_GetStatusFlags(CTIMER1) & (uint32_t)kCTIMER_Match0Flag))
    {
        CTIMER_ClearStatusFlags(CTIMER1, (uint32_t)kCTIMER_Match0Flag);
        s_intDue = true;
    }
    if (!s_intDue)
    {
        return;
    }
    s_intDue = false;
    if (!BOARD_IO_AdcReadRaw(&raw))
    {
        s_overrun = true; /* the conversion did not finish: the capture is short */
        SourceStop();
        return;
    }
    s_ring[s_produced % ADC_STREAM_BLOCK_COUNT].data[0] = raw;
    BlockDone(1U);
}

static void IntHardwareStop(void)
{
    if (s_intReady)
    {
        CTIMER_StopTimer(CTIMER1);
    }
}

/*
 * LTC2323-16 timing. CTIMER0 runs on the 150 MHz main clock, so a tick is 6.67 ns and one sample period is
 * `s_ticks` of them:
 *
 *   wrap                        MAT3 falls. PIO1_27 drives the external CNV through an inverter, so the
 *                               ADC's CNV rises: it acquires.
 *   count CNV_PULSE_TICKS       MAT3 rises. The ADC's CNV falls: it samples and starts converting. The
 *                               datasheet wants CNV high for at least 25 ns; 4 ticks are 26.7 ns.
 *   MR1 (s_trigTicks)           triggers the SPI TX DMA: 16 + EXT_LEAD_BITS clocks at 50 MHz, 340 ns. SSEL1
 *                               falls and the previous conversion is clocked in. The first SCK edge comes
 *                               EXT_START_LAG_NS after the trigger (DMA and SPI start-up). The datasheet wants
 *                               it 9.5 ns after CNV falls and the last one 19.1 ns before CNV rises again, so
 *                               the trigger is set EARLIER than the CNV fall: s_trigTicks is its position in
 *                               ticks from the CNV fall, negative = before it (in the period before). 0 means
 *                               a trigger on the CNV fall, which leaves the SCK about EXT_START_LAG_NS later.
 *
 * MAT3 is low from the wrap until its match and cannot be inverted, so the CNV pulse sits at the start of
 * the period. The timer starts so that the first trigger comes before the first CNV fall (see
 * ExtTriggerStart). That word reads a conversion of nobody's, so the first word received is thrown away.
 *
 * The external results go by DMA from the SPI FIFO into the ring, one linked descriptor per block.
 */
#define EXT_SPI                SPI8
#define EXT_RX_DMA_CHANNEL     2U /* HS SPI RX request */
#define EXT_TX_DMA_CHANNEL     3U /* HS SPI TX request; here triggered by the timer instead */
#define CNV_PULSE_TICKS        4U /* 26.7 ns at 150 MHz: how long the external ADC's CNV is high (>= 25 ns) */
#define EXT_CHECK_TICKS        96U /* the first period: how long to watch for a word that is not due yet */
#define EXT_TX_WORDS           1024U
#define EXT_SPI_ERRORS         (SPI_FIFOSTAT_TXERR_MASK | SPI_FIFOSTAT_RXERR_MASK)
/*
 * From the trigger to the first SCK edge. Measured 2026-12-09 on a logic analyser: the trigger was 1 tick (6.7 ns)
 * after the CNV fall and the first SCK came 153 ns after it.
 */
#define EXT_START_LAG_NS       146U
#define EXT_LAST_SCK_TO_CNV_NS 20U /* datasheet 19.1 ns */
/* Where the trigger goes, in ticks from the CNV fall. -15 puts the first SCK about 46 ns after the CNV fall (-19, 20 ns, showed a dip on CNV at the SCK start; -15 looked fine on the analyser). */
#define EXT_TRIG_DEFAULT       (-15)
static int32_t s_trigTicks = EXT_TRIG_DEFAULT;
/*
 * The LTC2323-16's SDO reaches the MCU about one SCK period late at 50 MHz (seen on the analyser: its CLKOUT lags
 * the SCK by about that much). With mode 3 each rising edge then reads the bit launched by the falling edge
 * before the last one, so B15 is read twice and B0 only at the 17th clock. EXT_LEAD_BITS = 1 clocks one bit
 * ahead of the 16 data bits, in a word of its own that is not stored (RXIGNORE): the 16 bit word that
 * follows is then B15..B0. 0 is the plain 16 clocks, for an SDO that is on time (needs D < T/2 - 4 ns).
 * The HS SPI takes at most 16 bits per word, so a sample is two words, sent by one trigger as a burst of 2.
 */
#define EXT_LEAD_BITS       1U
#define EXT_WORDS_PER_SAMPLE (1U + EXT_LEAD_BITS)
#define EXT_SAMPLES_PER_TABLE (EXT_TX_WORDS / EXT_WORDS_PER_SAMPLE) /* the counting data repeats after this many */
/* SSEL1 asserted (its bit is 0) in every word, released after the last one. */
#define EXT_TX_SSEL (SPI_FIFOWR_TXSSEL0_N_MASK | SPI_FIFOWR_TXSSEL2_N_MASK | SPI_FIFOWR_TXSSEL3_N_MASK)
#define EXT_TX_WORD(data) (SPI_FIFOWR_TXDATA(data) | EXT_TX_SSEL | SPI_FIFOWR_EOT_MASK | SPI_FIFOWR_LEN(15U))
#define EXT_TX_LEAD       (EXT_TX_SSEL | SPI_FIFOWR_RXIGNORE_MASK | SPI_FIFOWR_LEN(EXT_LEAD_BITS - 1U))

#if !ADC_STREAM_TEST_PATTERN
/* One descriptor per block, and one more that takes the first, useless word. */
DMA_ALLOCATE_LINK_DESCRIPTORS(s_rxDescriptors, ADC_STREAM_BLOCK_COUNT + 1U);
DMA_ALLOCATE_LINK_DESCRIPTORS(s_txDescriptor, 1U);
static dma_handle_t s_rxDma;
static dma_handle_t s_txDma;
static uint16_t s_rxDropped[EXT_WORDS_PER_SAMPLE]; /* the words of the first trigger */
/* The external ADC has no data input. The words count so that, with MOSI jumpered to MISO, the
 * received data shows which period each sample came from. */
static uint32_t s_txWords[EXT_TX_WORDS];
static volatile uint32_t s_extBlocks; /* blocks the SPI's DMA has finished */
#endif

static uint32_t ExtClockHz(void)
{
    CLOCK_AttachClk(kMAIN_CLK_to_CTIMER0); /* idempotent; the rate may be asked before the first capture */
    return CLOCK_GetCTimerClkFreq(0U);
}

/* Whole ticks nearest to the rate: 800 kHz and 1.6 MHz are not whole ticks of 150 MHz. */
static uint32_t ExtTicksFor(uint32_t rateKhz)
{
    uint32_t rateHz = rateKhz * 1000U;

    return (ExtClockHz() + (rateHz / 2U)) / rateHz;
}

static uint32_t ExtRateOfTicks(uint32_t ticks)
{
    return (ExtClockHz() + (ticks / 2U)) / ticks;
}

/* The estimated time from the CNV fall to the first SCK edge, in ns; 0 if the trigger is early enough to be negative. */
static uint32_t ExtSckDelayNs(void)
{
    int64_t delay = (((int64_t)s_trigTicks * 1000000000LL) / (int64_t)ExtClockHz()) + (int64_t)EXT_START_LAG_NS;

    return (delay > 0) ? (uint32_t)delay : 0U;
}

/* The word must be clocked out between CNV falling and the next period's CNV rising. */
static bool RateFits(uint32_t ticks)
{
    uint64_t clockHz  = ExtClockHz();
    uint64_t periodNs = ((uint64_t)ticks * 1000000000ULL) / clockHz;
    uint64_t usedNs   = (((uint64_t)CNV_PULSE_TICKS * 1000000000ULL) / clockHz) + ExtSckDelayNs() +
                      (((16ULL + EXT_LEAD_BITS) * 1000000000ULL) / BOARD_IO_SPIA_BAUD_HZ) + EXT_LAST_SCK_TO_CNV_NS;

    return usedNs <= periodNs;
}

#if ADC_STREAM_TEST_PATTERN
/* One match per block period; the interrupt writes the running sample count. */
void CTIMER0_IRQHandler(void)
{
    CTIMER_ClearStatusFlags(CTIMER0, (uint32_t)kCTIMER_Match0Flag);
    if (s_producing && (s_source == kADC_SourceLtc))
    {
        stream_block_t *block = &s_ring[s_produced % ADC_STREAM_BLOCK_COUNT];
        uint32_t first        = s_captured;
        uint32_t count        = MIN(s_total - first, ADC_STREAM_BLOCK_SAMPLES);

        for (uint32_t i = 0U; i < count; i++)
        {
            block->data[i] = (uint16_t)(first + i);
        }
        BlockDone(count);
    }
    SDK_ISR_EXIT_BARRIER;
}

static void ExtHardwareStop(void)
{
    CTIMER_StopTimer(CTIMER0);
}

static void ExtPoll(void)
{
}

static status_t ExtSourceStart(uint32_t *rateHz)
{
    ctimer_config_t config;
    ctimer_match_config_t match = {0};
    uint32_t clockHz;

    CLOCK_AttachClk(kMAIN_CLK_to_CTIMER0);
    CTIMER_GetDefaultConfig(&config);
    CTIMER_Init(CTIMER0, &config);
    s_extReady = true;

    s_ticks = ExtTicksFor(s_rateKhz);
    clockHz = ExtClockHz();
    *rateHz = ExtRateOfTicks(s_ticks);
    match.matchValue         = (uint32_t)(((uint64_t)clockHz * ADC_STREAM_BLOCK_SAMPLES) / *rateHz) - 1U;
    match.enableCounterReset = true;
    match.enableInterrupt    = true;
    match.outControl         = kCTIMER_Output_NoAction;

    CTIMER_StopTimer(CTIMER0);
    CTIMER_Reset(CTIMER0);
    CTIMER_ClearStatusFlags(CTIMER0, (uint32_t)kCTIMER_Match0Flag);
    CTIMER_SetupMatch(CTIMER0, kCTIMER_Match_0, &match);

    NVIC_SetPriority(CTIMER0_IRQn, STREAM_IRQ_PRIORITY);
    (void)EnableIRQ(CTIMER0_IRQn);
    CTIMER_StartTimer(CTIMER0);
    return kStatus_Success;
}

static void ExtPrepare(void)
{
}
#else
/* MR1: where the trigger sits in the timer's period, from s_trigTicks. */
static uint32_t ExtTriggerTick(void)
{
    int32_t tick = (int32_t)CNV_PULSE_TICKS + s_trigTicks;

    return (uint32_t)((tick < 0) ? (tick + (int32_t)s_ticks) : tick);
}

/*
 * Start the timer, with the SPI TX DMA armed; returns false if it sent a word before the first trigger:
 * the external column would then be one row off.
 *
 * The first trigger must come before the first CNV fall, so that its word (thrown away) is the one clocked
 * in right after that fall. A trigger before the CNV fall by more than the CNV pulse sits at the end of the
 * period before: the timer then starts just past the CNV fall, and that trigger is the end of the first
 * period. A trigger on or just before the fall, or after it, is first met in the second period: the timer
 * starts just past it.
 */
static bool ExtTriggerStart(void)
{
    uint32_t primask;
    uint32_t trigger = ExtTriggerTick();
    bool wrapped     = (s_trigTicks < -(int32_t)CNV_PULSE_TICKS); /* the trigger is in the period before the fall */
    uint32_t start   = wrapped ? (CNV_PULSE_TICKS + 1U) : (MAX(CNV_PULSE_TICKS, trigger) + 1U);
    uint32_t limit   = wrapped ? trigger : s_ticks; /* the first trigger, or the wrap */
    uint32_t tick;
    uint32_t lastTick;
    uint32_t xfer;
    uint32_t good;
    bool early;

    /* MAT3 may have stopped high; the reset clears it. */
    CTIMER_Reset(CTIMER0);
    (void)CTIMER_SetupPwmPeriod(CTIMER0, kCTIMER_Match_0, kCTIMER_Match_3, s_ticks - 1U, CNV_PULSE_TICKS, false);

    /*
     * MR1 triggers the SPI TX DMA. A match that no channel takes leaves the timer's DMA request set:
     * the edge triggered channel then sees no more edges, or sends one word as soon as it is armed
     * (both seen on this board).
     */
    CTIMER0->MR[1] = trigger;
    CTIMER0->TC    = start;
    BOARD_IO_CnvFromTimer(true); /* MAT3 is low here: the ADC's CNV rises and it acquires */
    primask = DisableGlobalIRQ();
    good    = DMA0->CHANNEL[EXT_TX_DMA_CHANNEL].XFERCFG; /* a word sent when the channel was armed shows here */
    CTIMER_StartTimer(CTIMER0);
    /*
     * Watch the TX channel for a while. A pass of this loop takes about 33 ticks (seen on this board), more than
     * the margin to the trigger at the faster rates. So each pass reads the channel BEFORE the counter, and
     * its state counts only if the counter was still short of the first trigger: a word that is due can then
     * never be taken for a stray one.
     */
    lastTick = start;
    do
    {
        xfer = DMA0->CHANNEL[EXT_TX_DMA_CHANNEL].XFERCFG;
        tick = CTIMER0->TC;
        if ((tick < lastTick) || (tick >= limit)) /* wrapped, or the trigger is near: interrupts are off */
        {
            break;
        }
        good     = xfer;
        lastTick = tick;
    } while (tick < (start + EXT_CHECK_TICKS));
    early = (good & DMA_CHANNEL_XFERCFG_XFERCOUNT_MASK) != DMA_CHANNEL_XFERCFG_XFERCOUNT(EXT_TX_WORDS - 1U);
    EnableGlobalIRQ(primask);
    return !early;
}

static void ExtHardwareStop(void)
{
    CTIMER_StopTimer(CTIMER0);
    BOARD_IO_CnvFromTimer(false); /* back to the idle level, wherever MAT3 stopped */

    DMA_AbortTransfer(&s_txDma);
    DMA_DisableChannel(DMA0, EXT_TX_DMA_CHANNEL);
    /* A word on the wire finishes by itself, within a microsecond. */
    for (uint32_t i = 0U; (i < 10000U) && (0U == (EXT_SPI->STAT & SPI_STAT_MSTIDLE_MASK)); i++)
    {
    }
    DMA_AbortTransfer(&s_rxDma);
    DMA_DisableChannel(DMA0, EXT_RX_DMA_CHANNEL);
    EXT_SPI->FIFOCFG &= ~SPI_FIFOCFG_DMARX_MASK;
    EXT_SPI->FIFOCFG |= SPI_FIFOCFG_EMPTYTX_MASK | SPI_FIFOCFG_EMPTYRX_MASK;
    EXT_SPI->FIFOSTAT = EXT_SPI_ERRORS;
}

/* The SPI's DMA finished a block. */
static void BlockCaptured(dma_handle_t *handle, void *userData, bool transferDone, uint32_t intmode)
{
    if (!s_producing || (s_source != kADC_SourceLtc))
    {
        return;
    }
    if (!transferDone)
    {
        s_overrun = true;
        SourceStop();
        return;
    }
    s_extBlocks++;

    while (s_producing && (s_extBlocks > s_produced))
    {
        uint16_t *words = s_ring[s_produced % ADC_STREAM_BLOCK_COUNT].data;
        uint32_t count  = MIN(s_total - s_captured, ADC_STREAM_BLOCK_SAMPLES);

        /* The data word is the last of a sample's words; a word before it is the lead clock, which is no data. */
        for (uint32_t i = 0U; i < count; i++)
        {
            words[i] = words[(i * EXT_WORDS_PER_SAMPLE) + EXT_LEAD_BITS];
        }
        BlockDone(count);
    }
}

/* An SPI error ends the capture: a word was lost, so the rows no longer belong to their periods. */
static void ExtPoll(void)
{
    uint32_t primask = DisableGlobalIRQ();

    if (s_producing && (0U != (EXT_SPI->FIFOSTAT & EXT_SPI_ERRORS)))
    {
        s_overrun = true;
        SourceStop();
    }
    EnableGlobalIRQ(primask);
}

/* The SPI side of ExtSourceInit. The bus itself is set up by board_io. */
static void ExtInit(void)
{
    static dma_channel_trigger_t trigger = {kDMA_RisingEdgeTrigger,
                                            (EXT_WORDS_PER_SAMPLE == 2U) ? kDMA_EdgeBurstTransfer2 :
                                                                           kDMA_EdgeBurstTransfer1,
                                            kDMA_NoWrap};
    void *rxFifo = (void *)(uintptr_t)&EXT_SPI->FIFORD;
    uint32_t ringXfer = DMA_CHANNEL_XFER(true, false, true, false, sizeof(uint16_t), kDMA_AddressInterleave0xWidth,
                                         kDMA_AddressInterleave1xWidth,
                                         EXT_WORDS_PER_SAMPLE * ADC_STREAM_BLOCK_SAMPLES * sizeof(uint16_t));

    for (uint32_t i = 0U; i < EXT_SAMPLES_PER_TABLE; i++)
    {
        if (EXT_LEAD_BITS != 0U)
        {
            s_txWords[i * EXT_WORDS_PER_SAMPLE] = EXT_TX_LEAD;
        }
        s_txWords[(i * EXT_WORDS_PER_SAMPLE) + EXT_LEAD_BITS] = EXT_TX_WORD(i);
    }

    DMA_SetupDescriptor(&s_rxDescriptors[ADC_STREAM_BLOCK_COUNT],
                        DMA_CHANNEL_XFER(true, false, false, false, sizeof(uint16_t), kDMA_AddressInterleave0xWidth,
                                         kDMA_AddressInterleave1xWidth, sizeof(s_rxDropped)),
                        rxFifo, s_rxDropped, &s_rxDescriptors[0]);
    for (uint32_t i = 0U; i < ADC_STREAM_BLOCK_COUNT; i++)
    {
        DMA_SetupDescriptor(&s_rxDescriptors[i], ringXfer, rxFifo, s_ring[i].data,
                            &s_rxDescriptors[(i + 1U) % ADC_STREAM_BLOCK_COUNT]);
    }
    DMA_SetupDescriptor(&s_txDescriptor[0],
                        DMA_CHANNEL_XFER(true, false, false, false, sizeof(uint32_t), kDMA_AddressInterleave1xWidth,
                                         kDMA_AddressInterleave0xWidth, sizeof(s_txWords)),
                        s_txWords, (void *)(uintptr_t)&EXT_SPI->FIFOWR, &s_txDescriptor[0]);

    DMA_SetChannelConfig(DMA0, EXT_RX_DMA_CHANNEL, NULL, true);
    DMA_CreateHandle(&s_rxDma, DMA0, EXT_RX_DMA_CHANNEL);
    DMA_SetCallback(&s_rxDma, BlockCaptured, NULL);
    DMA_SetChannelConfig(DMA0, EXT_TX_DMA_CHANNEL, &trigger, false);
    DMA_CreateHandle(&s_txDma, DMA0, EXT_TX_DMA_CHANNEL);

    /* The TX word starts the external conversion, so its channel goes first. */
    DMA_SetChannelPriority(DMA0, EXT_TX_DMA_CHANNEL, kDMA_ChannelPriority0);
    DMA_SetChannelPriority(DMA0, EXT_RX_DMA_CHANNEL, kDMA_ChannelPriority1);

    INPUTMUX_Init(INPUTMUX);
    INPUTMUX_AttachSignal(INPUTMUX, EXT_TX_DMA_CHANNEL, kINPUTMUX_Ctimer0M1ToDma0);
}

static void ExtSourceInit(void)
{
    ctimer_config_t config;

    if (s_extReady)
    {
        return;
    }

    CLOCK_AttachClk(kMAIN_CLK_to_CTIMER0);
    CTIMER_GetDefaultConfig(&config);
    CTIMER_Init(CTIMER0, &config);

    DMA_Init(DMA0);
    ExtInit();
    NVIC_SetPriority(DMA0_IRQn, STREAM_IRQ_PRIORITY);

    s_extReady = true;
}

static status_t ExtSourceStart(uint32_t *rateHz)
{
    if (!BOARD_IO_SpiReady(kBOARD_IO_SpiA))
    {
        return kStatus_Fail;
    }
    ExtSourceInit();

    s_ticks = ExtTicksFor(s_rateKhz);
    if (!RateFits(s_ticks))
    {
        return kStatus_InvalidArgument;
    }

    ExtHardwareStop();
    s_extBlocks = 0U;
    DMA_SubmitChannelDescriptor(&s_rxDma, &s_rxDescriptors[ADC_STREAM_BLOCK_COUNT]);
    DMA_StartTransfer(&s_rxDma);
    DMA_SubmitChannelDescriptor(&s_txDma, &s_txDescriptor[0]);
    DMA_StartTransfer(&s_txDma);
    EXT_SPI->FIFOCFG |= SPI_FIFOCFG_DMARX_MASK;
    if (!ExtTriggerStart())
    {
        PRINTF("adc_stream: external word before the first period\r\n");
        return kStatus_Fail;
    }

    *rateHz = ExtRateOfTicks(s_ticks); /* what the timer really does */
    return kStatus_Success;
}

/* Set the SPI side up at boot, so that the first capture starts like every other. */
static void ExtPrepare(void)
{
    ExtSourceInit();
    ExtHardwareStop();
}
#endif

static void HardwareStop(void)
{
    IntHardwareStop();
    if (s_extReady)
    {
        ExtHardwareStop();
    }
}

static void SourcePoll(void)
{
    if (s_source == kADC_SourceInternal)
    {
        IntPoll();
    }
    else
    {
        ExtPoll();
    }
}

static status_t SourceStart(uint32_t *rateHz)
{
    HardwareStop(); /* no-op for what is not set up yet */
    return (s_source == kADC_SourceInternal) ? IntSourceStart(rateHz) : ExtSourceStart(rateHz);
}

void ADC_StreamPrepare(void)
{
    if (BOARD_IO_SpiReady(kBOARD_IO_SpiA))
    {
        ExtPrepare();
    }
}

/*******************************************************************************
 * LTC2323-16 sample rate
 ******************************************************************************/
status_t ADC_StreamSetRate(uint32_t rateKhz)
{
    if (s_state != kADC_StreamIdle)
    {
        return kStatus_Fail;
    }
    for (uint32_t i = 0U; i < ADC_STREAM_RATE_COUNT; i++)
    {
        if (s_ratesKhz[i] == rateKhz)
        {
            if (!RateFits(ExtTicksFor(rateKhz)))
            {
                return kStatus_InvalidArgument;
            }
            s_rateKhz = rateKhz;
            return kStatus_Success;
        }
    }
    return kStatus_InvalidArgument;
}

uint32_t ADC_StreamRateKhz(void)
{
    return s_rateKhz;
}

uint32_t ADC_StreamRateHz(void)
{
    return ExtRateOfTicks(ExtTicksFor(s_rateKhz));
}

status_t ADC_StreamSetTrigger(int32_t ticks)
{
    int32_t old = s_trigTicks;

    if (s_state != kADC_StreamIdle)
    {
        return kStatus_Fail;
    }
    if ((ticks < ADC_STREAM_TRIG_MIN) || (ticks > ADC_STREAM_TRIG_MAX))
    {
        return kStatus_InvalidArgument;
    }
    s_trigTicks = ticks;
    if (!RateFits(ExtTicksFor(s_rateKhz))) /* a later trigger can push the word past the next CNV rise */
    {
        s_trigTicks = old;
        return kStatus_InvalidArgument;
    }
    return kStatus_Success;
}

int32_t ADC_StreamTrigger(void)
{
    return s_trigTicks;
}

uint32_t ADC_StreamSckDelayNs(void)
{
    return ExtSckDelayNs();
}

/*******************************************************************************
 * Stream
 ******************************************************************************/
adc_stream_state_t ADC_StreamState(void)
{
    return s_state;
}

status_t ADC_StreamStart(adc_source_t source, uint32_t seconds)
{
    uint32_t rateHz;
    int length;

    if (s_state != kADC_StreamIdle)
    {
        return kStatus_Fail;
    }
    if ((seconds == 0U) || (seconds > ADC_STREAM_MAX_SECONDS) ||
        ((source != kADC_SourceInternal) && (source != kADC_SourceLtc)))
    {
        return kStatus_InvalidArgument;
    }

    s_source     = source;
    s_total      = ((source == kADC_SourceLtc) ? ADC_StreamRateHz() : 1U) * seconds;
    s_produced   = 0U;
    s_consumed   = 0U;
    s_captured   = 0U;
    s_sent       = 0U;
    s_overrun    = false;
    s_aborted    = false;
    s_headerSent = false;

    s_producing = true;
    if (SourceStart(&rateHz) != kStatus_Success)
    {
        SourceStop();
        return kStatus_Fail;
    }

    length = snprintf(s_header, sizeof(s_header), "ADC3 src=%u rate=%u count=%u vref_mv=%u\r\n", (unsigned)source,
                      (unsigned)rateHz, (unsigned)s_total, (unsigned)BOARD_IO_ADC_VREF_MV);
    s_headerSize = (uint32_t)length;
    s_state      = kADC_StreamRunning;
    return kStatus_Success;
}

void ADC_StreamAbort(void)
{
    uint32_t primask = DisableGlobalIRQ();

    if ((s_state == kADC_StreamRunning) && s_producing)
    {
        s_aborted = true;
        SourceStop();
    }
    EnableGlobalIRQ(primask);
}

void ADC_StreamReset(void)
{
    uint32_t primask = DisableGlobalIRQ();

    SourceStop();
    s_state = kADC_StreamIdle;
    EnableGlobalIRQ(primask);
}

bool ADC_StreamPeek(const uint8_t **data, uint32_t *size)
{
    bool producing;

    if (s_state != kADC_StreamRunning)
    {
        return false;
    }
    SourcePoll();
    if (!s_headerSent)
    {
        s_piece = kPieceHeader;
        *data   = (const uint8_t *)s_header;
        *size   = s_headerSize;
        return true;
    }

    producing = s_producing; /* read before s_produced: once false, s_produced is final */
    if (s_consumed != s_produced)
    {
        const stream_block_t *block = &s_ring[s_consumed % ADC_STREAM_BLOCK_COUNT];

        s_piece = kPieceBlock;
        *data   = (const uint8_t *)block;
        *size   = STREAM_BLOCK_HEADER_SIZE + (block->count * sizeof(block->data[0]));
        return true;
    }
    if (producing)
    {
        return false;
    }

    (void)memcpy(s_end, "ADCB\0\0\0\0", 8U);
    {
        int length = snprintf((char *)&s_end[8], sizeof(s_end) - 8U, "END sent=%u overrun=%u aborted=%u\r\n",
                              (unsigned)s_sent, s_overrun ? 1U : 0U, s_aborted ? 1U : 0U);
        *size      = 8U + (uint32_t)length;
    }
    s_piece = kPieceEnd;
    *data   = s_end;
    return true;
}

void ADC_StreamConsumed(void)
{
    if (s_state != kADC_StreamRunning)
    {
        return;
    }
    switch (s_piece)
    {
        case kPieceHeader:
            s_headerSent = true;
            break;
        case kPieceBlock:
            s_sent += s_ring[s_consumed % ADC_STREAM_BLOCK_COUNT].count;
            s_consumed++;
            break;
        default:
            s_state = kADC_StreamDone;
            break;
    }
}
