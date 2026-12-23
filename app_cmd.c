#include <stdbool.h>
#include <string.h>

#include "adc_stream.h"
#include "app_cmd.h"
#include "board_io.h"
#include "dac80504.h"

#define APP_CMD_LINE_SIZE 32U

static char s_line[APP_CMD_LINE_SIZE];
static uint32_t s_length;
static bool s_overlong; /* the current line cannot be a command; wait for its end */

/* The line starts "adc " or "ltc ", and is none of the other forms: what follows must be the number of seconds. */
static app_cmd_t MatchSeconds(uint32_t *seconds, app_cmd_t start, app_cmd_t bad)
{
    uint32_t value = 0U;

    if ((s_length < 5U) || (s_length > 6U)) /* one or two digits */
    {
        return bad;
    }
    for (uint32_t i = 4U; i < s_length; i++)
    {
        if ((s_line[i] < '0') || (s_line[i] > '9'))
        {
            return bad;
        }
        value = (value * 10U) + (uint32_t)(s_line[i] - '0');
    }
    if ((value == 0U) || (value > ADC_STREAM_MAX_SECONDS))
    {
        return bad;
    }
    *seconds = value;
    return start;
}

/* Decimal number of 1..maxDigits digits, up to max. */
static bool Decimal(const char *text, uint32_t length, uint32_t maxDigits, uint32_t max, uint32_t *value)
{
    uint32_t result = 0U;

    if ((length == 0U) || (length > maxDigits))
    {
        return false;
    }
    for (uint32_t i = 0U; i < length; i++)
    {
        if ((text[i] < '0') || (text[i] > '9'))
        {
            return false;
        }
        result = (result * 10U) + (uint32_t)(text[i] - '0');
    }
    *value = result;
    return result <= max;
}

/* "0x" and 1..maxDigits hex digits, up to max. */
static bool Hex(const char *text, uint32_t length, uint32_t maxDigits, uint32_t max, uint32_t *value)
{
    uint32_t result = 0U;

    if ((length < 3U) || (length > (maxDigits + 2U)) || (text[0] != '0') || (text[1] != 'x'))
    {
        return false;
    }
    for (uint32_t i = 2U; i < length; i++)
    {
        char c = text[i];
        uint32_t digit;

        if ((c >= '0') && (c <= '9'))
        {
            digit = (uint32_t)(c - '0');
        }
        else if ((c >= 'a') && (c <= 'f'))
        {
            digit = (uint32_t)(c - 'a') + 10U;
        }
        else if ((c >= 'A') && (c <= 'F'))
        {
            digit = (uint32_t)(c - 'A') + 10U;
        }
        else
        {
            return false;
        }
        result = (result * 16U) + digit;
    }
    *value = result;
    return result <= max;
}

/* The line is "dac" or starts "dac ". */
static app_cmd_t MatchDac(app_cmd_args_t *args)
{
    const char *word[4];
    uint32_t size[4];
    uint32_t words = 0U;
    uint32_t start = 4U;
    uint32_t number;

    /* Split what follows "dac " at single spaces; an empty word matches nothing below. */
    for (uint32_t i = 4U; i <= s_length; i++)
    {
        if ((i == s_length) || (s_line[i] == ' '))
        {
            if (words == 4U)
            {
                return kAPP_CmdDacBadArg;
            }
            word[words] = &s_line[start];
            size[words] = i - start;
            words++;
            start = i + 1U;
        }
    }

    if ((words == 1U) && (size[0] == 2U) && (0 == memcmp(word[0], "id", 2U)))
    {
        return kAPP_CmdDacId;
    }
    if ((words >= 2U) && (words <= 3U) && (size[0] == 3U) && (0 == memcmp(word[0], "reg", 3U)))
    {
        if (!Hex(word[1], size[1], 2U, DAC80504_REG_LAST, &number))
        {
            return kAPP_CmdDacBadArg;
        }
        args->reg = (uint8_t)number;
        if (words == 2U)
        {
            return kAPP_CmdDacRegRead;
        }
        if (!Hex(word[2], size[2], 4U, 0xFFFFU, &number))
        {
            return kAPP_CmdDacBadArg;
        }
        args->value = (uint16_t)number;
        return kAPP_CmdDacRegWrite;
    }
    if ((words >= 1U) && (words <= 2U) && Decimal(word[0], size[0], 1U, DAC80504_CHANNELS - 1U, &number))
    {
        args->channel = (uint8_t)number;
        if (words == 1U)
        {
            return kAPP_CmdDacGet;
        }
        if (Decimal(word[1], size[1], 4U, DAC80504_FULL_SCALE_MV - 1U, &number))
        {
            args->value = (uint16_t)number;
            return kAPP_CmdDacSet;
        }
    }
    return kAPP_CmdDacBadArg;
}

/* "<kHz>[.<1..3 decimals>]" as Hz: 1..5 digits without leading zeros, no sign. */
static bool KiloHertz(const char *text, uint32_t length, uint32_t *hz)
{
    uint32_t whole      = 0U;
    uint32_t fraction   = 0U;
    uint32_t wholeCount = 0U;
    uint32_t decimals   = 0U;
    uint32_t i          = 0U;

    for (; (i < length) && (text[i] >= '0') && (text[i] <= '9'); i++)
    {
        whole = (whole * 10U) + (uint32_t)(text[i] - '0');
        wholeCount++;
    }
    if ((wholeCount == 0U) || (wholeCount > 5U) || ((wholeCount > 1U) && (text[0] == '0')))
    {
        return false;
    }
    if (i < length)
    {
        if (text[i] != '.')
        {
            return false;
        }
        for (i++; i < length; i++)
        {
            if ((text[i] < '0') || (text[i] > '9') || (decimals == 3U))
            {
                return false;
            }
            fraction = (fraction * 10U) + (uint32_t)(text[i] - '0');
            decimals++;
        }
        if (decimals == 0U) /* "5." */
        {
            return false;
        }
    }
    for (; decimals < 3U; decimals++)
    {
        fraction *= 10U;
    }
    *hz = (whole * 1000U) + fraction;
    return true;
}

/* The line is "pwm" or starts "pwm ". */
static app_cmd_t MatchPwm(app_cmd_args_t *args)
{
    uint32_t hz;

    if (s_length == 3U)
    {
        return kAPP_CmdPwmGet;
    }
    if ((s_length == 5U) && (s_line[4] == '0'))
    {
        args->pwmHz = 0U;
        return kAPP_CmdPwm;
    }
    if (KiloHertz(&s_line[4], s_length - 4U, &hz) && (hz >= BOARD_IO_PWM_MIN_HZ) && (hz <= BOARD_IO_PWM_MAX_HZ))
    {
        args->pwmHz = hz;
        return kAPP_CmdPwm;
    }
    return kAPP_CmdPwmBadArg;
}

/* The line is "ltc" or starts "ltc ". */
static app_cmd_t MatchLtc(app_cmd_args_t *args)
{
    static const uint32_t rates[] = ADC_STREAM_RATES_KHZ;
    uint32_t number;

    if (s_length == 3U)
    {
        args->seconds = ADC_STREAM_DEFAULT_SECONDS;
        return kAPP_CmdLtcStart;
    }
    if ((s_length == 8U) && (0 == memcmp("ltc rate", s_line, 8U)))
    {
        return kAPP_CmdLtcRateGet;
    }
    if ((s_length > 9U) && (0 == memcmp("ltc rate ", s_line, 9U)))
    {
        if (!Decimal(&s_line[9], s_length - 9U, 4U, 9999U, &number))
        {
            return kAPP_CmdLtcBadArg;
        }
        for (uint32_t i = 0U; i < (sizeof(rates) / sizeof(rates[0])); i++)
        {
            if (rates[i] == number)
            {
                args->rateKhz = number;
                return kAPP_CmdLtcRateSet;
            }
        }
        return kAPP_CmdLtcBadArg;
    }
    if ((s_length == 8U) && (0 == memcmp("ltc trig", s_line, 8U)))
    {
        return kAPP_CmdLtcTrigGet;
    }
    if ((s_length > 9U) && (0 == memcmp("ltc trig ", s_line, 9U)))
    {
        bool negative = (s_line[9] == '-');
        uint32_t digits = s_length - 9U - (negative ? 1U : 0U);

        if (!Decimal(&s_line[negative ? 10 : 9], digits, 2U, 99U, &number))
        {
            return kAPP_CmdLtcBadArg;
        }
        args->trigTicks = negative ? -(int32_t)number : (int32_t)number;
        return ((args->trigTicks >= ADC_STREAM_TRIG_MIN) && (args->trigTicks <= ADC_STREAM_TRIG_MAX)) ?
                   kAPP_CmdLtcTrigSet :
                   kAPP_CmdLtcBadArg;
    }
    return MatchSeconds(&args->seconds, kAPP_CmdLtcStart, kAPP_CmdLtcBadArg);
}

static app_cmd_t Match(app_cmd_args_t *args)
{
    static const struct
    {
        const char *text;
        app_cmd_t command;
    } commands[] = {
        {"gpio 0", kAPP_CmdGpioLow},
        {"gpio 1", kAPP_CmdGpioHigh},
        {"adc clear", kAPP_CmdAdcClear},
    };

    for (uint32_t i = 0U; i < (sizeof(commands) / sizeof(commands[0])); i++)
    {
        if ((strlen(commands[i].text) == s_length) && (0 == memcmp(commands[i].text, s_line, s_length)))
        {
            return commands[i].command;
        }
    }
    if ((s_length >= 3U) && (0 == memcmp("pwm", s_line, 3U)) && ((s_length == 3U) || (s_line[3] == ' ')))
    {
        return MatchPwm(args);
    }
    if ((s_length == 3U) && (0 == memcmp("adc", s_line, 3U)))
    {
        args->seconds = ADC_STREAM_DEFAULT_SECONDS;
        return kAPP_CmdAdcStart;
    }
    if ((s_length >= 4U) && (0 == memcmp("adc ", s_line, 4U)))
    {
        return MatchSeconds(&args->seconds, kAPP_CmdAdcStart, kAPP_CmdAdcBadArg);
    }
    if ((s_length >= 3U) && (0 == memcmp("ltc", s_line, 3U)) && ((s_length == 3U) || (s_line[3] == ' ')))
    {
        return MatchLtc(args);
    }
    if ((s_length == 3U) && (0 == memcmp("dac", s_line, 3U)))
    {
        return kAPP_CmdDacBadArg;
    }
    if ((s_length >= 4U) && (0 == memcmp("dac ", s_line, 4U)))
    {
        return MatchDac(args);
    }
    return kAPP_CmdNone;
}

app_cmd_t APP_CmdFeed(uint8_t byte, app_cmd_args_t *args)
{
    app_cmd_t command = kAPP_CmdNone;

    if ((byte == (uint8_t)'\r') || (byte == (uint8_t)'\n'))
    {
        if (!s_overlong)
        {
            command = Match(args);
        }
        APP_CmdReset();
    }
    else if (s_length < (APP_CMD_LINE_SIZE - 1U))
    {
        s_line[s_length++] = (char)byte;
    }
    else
    {
        s_overlong = true;
    }
    return command;
}

void APP_CmdReset(void)
{
    s_length   = 0U;
    s_overlong = false;
}
