#!/usr/bin/env python3
"""Acceptance test for the PWM commands: "pwm <kHz>", "pwm 0" and the read back "pwm".

A setting answers with what was really set (the same line "pwm" gives), "pwm 0" with "pwm: off".

usage: python tools/test_pwm.py <port>

It touches only the two PWM pins, so it is safe with a DAC80504 connected (test_cmd.py is not: it writes the DAC).
The frequency is checked as the board reports it; the pins themselves are not measured here.
"""
import sys
import time

import serial

CLOCK = 150000000  # the SCT clock the board counts the period with (BOARD_IO_PwmClockHz)
OFF = b"pwm: off\r\n"
USAGE = b"pwm: use pwm <1..2000 kHz, up to 3 decimals> | pwm 0 | pwm\r\n"


def readback(freq_hz):
    """The answer to "pwm" when `freq_hz` was asked for: the period is the nearest whole number of ticks."""
    ticks = (CLOCK + freq_hz // 2) // freq_hz
    tick_ns100 = (100000000000 + CLOCK // 2) // CLOCK

    def mhz(t):
        return (CLOCK * 1000 + t // 2) // t

    def text(t):
        return b"%d.%03d" % (mhz(t) // 1000, mhz(t) % 1000)

    return (b"pwm: %s Hz = %d ticks of %d.%02d ns; one tick shorter %s Hz, longer %s Hz\r\n"
            % (text(ticks), ticks, tick_ns100 // 100, tick_ns100 % 100, text(ticks - 1), text(ticks + 1)))


def drain(port, quiet=0.3, limit=3.0):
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


def run(port):
    """Run every case on an open port; returns the names of the ones that failed."""
    failures = []

    def check(name, write, expected):
        port.write(write)
        got = drain(port)
        if got == expected:
            print("PASS", name)
        else:
            print("FAIL", name, "expected", expected[:100], "got", got[:100])
            failures.append(name)

    port.write(b"\r")  # end any partial line left by earlier input
    drain(port)

    check("pwm 0 first", b"pwm 0\r", b"pwm 0\r" + OFF)
    check("read back when off", b"pwm\r", b"pwm\r" + OFF)

    # kHz with up to 3 decimals, so 1 Hz; the board rounds to the nearest period it can count.
    for khz, hz in ((b"100", 100000), (b"400", 400000), (b"123.456", 123456), (b"1", 1000), (b"1.001", 1001),
                    (b"12.3", 12300), (b"750", 750000), (b"1000", 1000000), (b"2000", 2000000)):
        line = b"pwm " + khz + b"\r"
        check("pwm %s" % khz, line, line + readback(hz))
        check("read back %s" % khz, b"pwm\r", b"pwm\r" + readback(hz))
    check("pwm 100 again (restarts)", b"pwm 100\r", b"pwm 100\r" + readback(100000))
    check("read back after restart", b"pwm\r", b"pwm\r" + readback(100000))

    # The 150 MHz clock has no whole period for every frequency: periods near 100 kHz are 67 Hz apart, so
    # 100.02 kHz is still the 1500 tick period (100.000 kHz), 100.05 kHz the 1499 tick one (100.067 kHz).
    for khz, hz in ((b"100.02", 100020), (b"100.05", 100050), (b"100.2", 100200)):
        check("pwm %s" % khz, b"pwm " + khz + b"\r", b"pwm " + khz + b"\r" + readback(hz))
        check("read back %s" % khz, b"pwm\r", b"pwm\r" + readback(hz))

    # A refused line leaves the running pair alone.
    check("pwm 100", b"pwm 100\r", b"pwm 100\r" + readback(100000))
    for line in (b"pwm \r", b"pwm 00\r", b"pwm 0.0\r", b"pwm 0.999\r", b"pwm 2000.001\r", b"pwm 2001\r",
                 b"pwm 100000\r", b"pwm 007\r", b"pwm -1\r", b"pwm +1\r", b"pwm 1.\r", b"pwm .5\r", b"pwm 1.0000\r",
                 b"pwm 100 \r", b"pwm  400\r", b"pwm on\r", b"pwm 1e3\r", b"pwm 1,5\r", b"pwm 12.3.4\r"):
        check("pwm usage %r" % line, line, line + USAGE)
    check("kept after refused lines", b"pwm\r", b"pwm\r" + readback(100000))
    for line in (b"pwmx\r", b"PWM 100\r", b" pwm 100\r"):
        check("echo only %r" % line, line, line)

    check("pwm 0", b"pwm 0\r", b"pwm 0\r" + OFF)
    check("pwm 0 again", b"pwm 0\r", b"pwm 0\r" + OFF)
    check("read back when off again", b"pwm\r", b"pwm\r" + OFF)
    return failures


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    with serial.Serial(sys.argv[1], 115200, timeout=0.02, write_timeout=3) as port:
        time.sleep(0.2)
        failures = run(port)
    print("FAILED: %d" % len(failures) if failures else "ALL PASS")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
