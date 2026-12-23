#!/usr/bin/env python3
"""Acceptance test for the USB commands and the echo path.

usage: python tools/test_cmd.py <port>

Run it without a DAC80504 connected: it expects none, and its writes set the outputs (OUT2 to full scale).
"""
import os
import sys
import time

import serial

import test_pwm

# What the board really runs at: the 150 MHz timer divides by whole ticks (800 and 1600 kHz are not exact).
RATE_HZ = {b"400": b"400000", b"800": b"797872", b"1200": b"1200000", b"1600": b"1595745", b"2000": b"2000000"}

failures = []


def drain(port, quiet=0.3, limit=3.0):
    """Read until nothing has arrived for `quiet` seconds."""
    data = bytearray()
    start = last = time.monotonic()
    while True:
        chunk = port.read(port.in_waiting or 1)
        now = time.monotonic()
        if chunk:
            data += chunk
            last = now
        if now - last > quiet or now - start > limit:
            return bytes(data)


def check(port, name, writes, expected):
    for part in writes:
        port.write(part)
        time.sleep(0.05)
    got = drain(port)
    if got == expected:
        print("PASS", name)
    else:
        print("FAIL", name, "expected", expected[:80], "got", got[:80])
        failures.append(name)


def main():
    with serial.Serial(sys.argv[1], 115200, timeout=0.02, write_timeout=3) as port:
        time.sleep(0.2)
        port.write(b"\r")  # end any partial line left by earlier input
        drain(port)

        ok = b"OK\r\n"
        check(port, "gpio 1", [b"gpio 1\r"], b"gpio 1\r" + ok)
        check(port, "gpio 0", [b"gpio 0\r"], b"gpio 0\r" + ok)
        check(port, "split command", [b"gpio", b" 1\r"], b"gpio 1\r" + ok)
        check(port, "two in one packet", [b"gpio 1\rgpio 0\r"], b"gpio 1\rgpio 0\r" + ok + ok)
        check(port, "LF terminator", [b"gpio 1\n"], b"gpio 1\n" + ok)
        check(port, "CRLF runs once", [b"gpio 0\r\n"], b"gpio 0\r\n" + ok)
        check(port, "adc clear when idle", [b"adc clear\r"], b"adc clear\r" + ok)
        for line in (b"GPIO 1\r", b"gpio  1\r", b"gpio 1 \r", b"a" * 40 + b"\r", b"x" * 40 + b"gpio 1\r", b"hello\r"):
            check(port, "echo only %r" % line[:20], [line], line)
        check(port, "recovers after overlong line", [b"gpio 0\r"], b"gpio 0\r" + ok)

        # A line starting "adc " that is not "adc clear" or "adc 1".."adc 60" is answered, nothing starts.
        bad = b"adc: use adc [1..60] or adc clear\r\n"
        for line in (b"adc 0\r", b"adc 00\r", b"adc 61\r", b"adc 100\r", b"adc -1\r", b"adc x\r", b"adc 10 \r",
                     b"adc  10\r", b"adc \r"):
            check(port, "bad argument %r" % line, [line], line + bad)
        for line in (b"adcx\r", b"ADC 5\r"):
            check(port, "echo only %r" % line, [line], line)
        check(port, "adc clear still matches", [b"adc clear\r"], b"adc clear\r" + ok)
        check(port, "gpio 0 after bad arguments", [b"gpio 0\r"], b"gpio 0\r" + ok)

        # The LTC2323-16 capture: the seconds follow the same rules as "adc N"; the rate is one of five.
        ltc_usage = b"ltc: use ltc [1..60] | ltc rate [400|800|1200|1600|2000] | ltc trig [-40..20]\r\n"
        for line in (b"ltc \r", b"ltc 0\r", b"ltc 00\r", b"ltc 61\r", b"ltc 100\r", b"ltc -1\r", b"ltc x\r",
                     b"ltc 10 \r", b"ltc  10\r", b"ltc rate x\r", b"ltc rate 0\r", b"ltc rate 100\r",
                     b"ltc rate 700\r", b"ltc rate 2400\r", b"ltc rate 80000\r", b"ltc rate 800 \r",
                     b"ltc rate  800\r", b"ltc rate 800k\r", b"ltc rate -400\r"):
            check(port, "ltc usage %r" % line, [line], line + ltc_usage)
        for line in (b"ltcx\r", b"LTC 5\r", b" ltc 5\r", b"ltc5\r"):
            check(port, "echo only %r" % line, [line], line)
        for khz in (b"800", b"1200", b"1600", b"2000", b"400"):
            check(port, "ltc rate %s" % khz, [b"ltc rate " + khz + b"\r"],
                  b"ltc rate " + khz + b"\rltc: rate " + khz + b" kHz (" + RATE_HZ[khz] + b" Hz)\r\n")
        check(port, "ltc rate read", [b"ltc rate\r"], b"ltc rate\rltc: rate 400 kHz (400000 Hz)\r\n")
        check(port, "ltc rate 800 read", [b"ltc rate 800\r", b"ltc rate\r"],
              b"ltc rate 800\rltc: rate 800 kHz (797872 Hz)\r\n" + b"ltc rate\rltc: rate 800 kHz (797872 Hz)\r\n")
        check(port, "ltc rate 1600 read", [b"ltc rate 1600\r", b"ltc rate\r"],
              b"ltc rate 1600\rltc: rate 1600 kHz (1595745 Hz)\r\n" + b"ltc rate\rltc: rate 1600 kHz (1595745 Hz)\r\n")
        check(port, "ltc rate back to 400", [b"ltc rate 400\r"], b"ltc rate 400\rltc: rate 400 kHz (400000 Hz)\r\n")

        # The SPI trigger position, in timer ticks from the CNV fall.
        for line in (b"ltc trig \r", b"ltc trig x\r", b"ltc trig 21\r", b"ltc trig -41\r", b"ltc trig 100\r",
                     b"ltc trig -\r", b"ltc trig --1\r", b"ltc trig 1 \r", b"ltc trig  1\r", b"ltc trig +1\r"):
            check(port, "ltc trig usage %r" % line, [line], line + ltc_usage)
        for ticks in (b"-40", b"20", b"0", b"-15"):
            check(port, "ltc trig %s" % ticks, [b"ltc trig " + ticks + b"\r"], b"ltc trig " + ticks + b"\r" + ok)
        check(port, "ltc trig read", [b"ltc trig\r"],
              b"ltc trig\rltc: trig -15 ticks (SCK about 46 ns after CNV falls)\r\n")
        check(port, "ltc trig 1 read", [b"ltc trig 1\r", b"ltc trig\r"],
              b"ltc trig 1\r" + ok + b"ltc trig\rltc: trig 1 ticks (SCK about 152 ns after CNV falls)\r\n")
        check(port, "ltc trig back to -15", [b"ltc trig -15\r"], b"ltc trig -15\r" + ok)

        # The PWM pair: any frequency in range, read back, off. The outputs themselves are not measured here.
        failures.extend(test_pwm.run(port))

        # DAC80504 on SPI-B. These expect no chip: nothing on MISO, or MOSI jumpered to it.
        # A write gets OK because the frame was sent; the chip does not acknowledge.
        for line in (b"dac id\r", b"dac 0\r", b"dac 3\r", b"dac reg 0x8\r", b"dac reg 0xF\r"):
            check(port, "no chip %r" % line, [line], line + b"dac: no response\r\n")
        for line in (b"dac 0 1250\r", b"dac 3 0\r", b"dac 1 2499\r", b"dac 2 007\r", b"dac reg 0x8 0x8000\r",
                     b"dac reg 0xa 0xffff\r", b"dac reg 0x03 0x0000\r", b"dac reg 0x4 0x10F\r"):
            check(port, "write %r" % line, [line], line + ok)
        for line in (b"dac reg 0x3 0x0800\r", b"dac reg 0x3 0xFFFF\r"):
            check(port, "crc mode refused %r" % line, [line], line + b"dac: CRC mode is not supported\r\n")
        usage = b"dac: use dac <0..3> [0..2499] | dac id | dac reg 0x<addr> [0x<value>]\r\n"
        for line in (b"dac\r", b"dac \r", b"dac 4\r", b"dac 00\r", b"dac 0 2500\r", b"dac 0 99999\r", b"dac 0 01250\r",
                     b"dac 0 -1\r", b"dac 0  1\r", b"dac 0 1 \r", b"dac x\r", b"dac id x\r", b"dac reg\r", b"dac reg 8\r",
                     b"dac reg 0x\r", b"dac reg 0x10\r", b"dac reg 0x8 8000\r", b"dac reg 0x8 0x10000\r",
                     b"dac reg 0x8 0x8000 1\r", b"dac reg 0xg\r"):
            check(port, "dac usage %r" % line, [line], line + usage)
        for line in (b"dacx\r", b"DAC 0\r", b" dac 0\r"):
            check(port, "echo only %r" % line, [line], line)
        check(port, "gpio 0 after dac", [b"gpio 0\r"], b"gpio 0\r" + ok)

        for length in (1, 63, 64, 511, 512, 513, 1024, 4096):
            # No CR/LF, so random bytes can never complete a command.
            data = os.urandom(length).replace(b"\r", b".").replace(b"\n", b".")
            check(port, "echo %d bytes" % length, [data], data)
        port.write(b"\r")
        drain(port)

    print("FAILED: %d" % len(failures) if failures else "ALL PASS")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
