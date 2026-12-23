#!/usr/bin/env python3
"""Acceptance test for the ADC streams.

usage: python tools/test_stream.py <port> [--pattern|--loopback] [--rate KHZ] [--rounds N] [--seconds S]
                                   [--full-only]
  --pattern    the firmware sends counting data: LTC sample i must be i & 0xFFFF
  --loopback   normal firmware, SPI-A MOSI jumpered to MISO, no external ADC: sample i must be
               (i + 1) & 0x1FF, which tests the SPI DMA path
  --rate KHZ   LTC2323-16 sample rate, one of 400 800 1200 1600 2000 (default 400)
  --rounds N   repeat the full-round case N times (default 1)
  --seconds S  capture with "ltc S" (default: plain "ltc", 2 s)
  --full-only  run just the full rounds
The internal ADC (1 sample a second) is tested last, unless --full-only.
"""
import argparse
import re
import sys
import time

import serial

from adc_proto import Reader, StreamError

OK = b"OK\r\n"

failures = []


def looped_back(samples):
    """The first thing wrong with the LTC column of --loopback, else ""."""
    for i, value in enumerate(samples):
        if value != ((i + 1) & 0x1FF):
            return "sample %d is %d" % (i, value)
    return ""


def expect(name, condition, detail=""):
    print("PASS" if condition else "FAIL", name, "" if condition else detail)
    if not condition:
        failures.append(name)


def in_order(samples):
    """The first thing wrong with the counting data of --pattern, else ""."""
    for i, value in enumerate(samples):
        if value & 0xFFFF != (i & 0xFFFF):
            return "sample %d is %d" % (i, value)
    return ""


class Board:
    def __init__(self, port, check, seconds=None, rate_khz=400):
        self.port = port
        self.reader = Reader(port)
        self.check = check  # in_order, looped_back or None
        self.seconds = seconds or 2
        self.line = b"ltc %d\r" % seconds if seconds else b"ltc\r"
        self.rate_khz = rate_khz
        self.rate = 0  # the board's real rate in Hz, known after set_rate
        self.total = 0

    def values(self, name, samples):
        if self.check:
            wrong = self.check(samples)
            expect(name, not wrong, wrong)

    def command(self, line):
        self.port.write(line)
        return self.reader.drain()

    def clear(self):
        """Back to idle from any state."""
        self.port.write(b"\r")
        self.reader.drain()
        self.port.write(b"adc clear\r")
        self.reader.drain()

    def set_rate(self):
        got = self.command(b"ltc rate %d\r" % self.rate_khz)
        found = re.search(rb"ltc: rate (\d+) kHz \((\d+) Hz\)", got)
        expect("rate %d kHz accepted, and answered with what was set" % self.rate_khz,
               got.startswith(b"ltc rate %d\r" % self.rate_khz) and found and int(found.group(1)) == self.rate_khz, got[:80])
        got = self.command(b"ltc rate\r")
        found = re.search(rb"ltc: rate (\d+) kHz \((\d+) Hz\)", got)
        expect("rate read back", found and int(found.group(1)) == self.rate_khz, got[:80])
        self.rate = int(found.group(2)) if found else self.rate_khz * 1000
        expect("rate within 0.5 %% of %d kHz" % self.rate_khz, abs(self.rate - self.rate_khz * 1000) <= self.rate_khz * 5,
               self.rate)
        self.total = self.rate * self.seconds

    def header_for(self, seconds):
        return {"src": 1, "rate": self.rate, "count": self.rate * seconds, "vref_mv": 3300}

    def capture(self, on_block=None, line=None):
        self.port.write(line or self.line)
        return self.reader.stream(on_block)

    def once(self, written, at):
        """on_block callback that writes `written` when `at` samples have arrived."""
        sent = []

        def callback(count):
            if count >= at and not sent:
                sent.append(True)
                self.port.write(written)

        return callback

    def full_round(self, name, on_block=None, line=None, seconds=None):
        seconds = seconds or self.seconds
        total = self.rate * seconds
        start = time.monotonic()
        header, samples, end = self.capture(on_block, line)
        elapsed = time.monotonic() - start
        expect(name + ": header", header == self.header_for(seconds), header)
        expect(name + ": sample count", len(samples) == total, len(samples))
        self.values(name + ": values", samples)
        expect(name + ": end", end == {"sent": total, "overrun": 0, "aborted": 0}, end)
        expect(name + ": elapsed %.2f s" % elapsed, seconds - 0.1 <= elapsed <= seconds + 0.3)
        extra = self.reader.drain()
        expect(name + ": nothing after END", extra == b"", extra[:80])


def internal_adc(board):
    """The internal ADC: one sample a second, one block each."""
    start = time.monotonic()
    board.port.write(b"adc 3\r")
    header, samples, end = board.reader.stream()
    elapsed = time.monotonic() - start
    expect("adc 3: header", header == {"src": 0, "rate": 1, "count": 3, "vref_mv": 3300}, header)
    expect("adc 3: three samples in range", len(samples) == 3 and all(0 <= v <= 4095 for v in samples), list(samples))
    expect("adc 3: end", end == {"sent": 3, "overrun": 0, "aborted": 0}, end)
    expect("adc 3: first at once, then a second apart (%.2f s)" % elapsed, 1.9 <= elapsed <= 2.6)
    board.reader.drain()
    board.command(b"adc clear\r")

    board.port.write(b"adc 10\r")
    board.reader.until(b"\r\n")  # the header
    time.sleep(2.5)
    board.port.write(b"adc clear\r")
    got = board.reader.drain()
    expect("adc 10 stopped early: END flagged aborted", re.search(rb"END sent=[2-4] overrun=0 aborted=1", got), got[-120:])
    got = board.command(b"adc clear\r")
    expect("adc clear when idle", got == b"adc clear\r" + OK, got[:80])


def run(board, rounds, full_only):
    board.clear()
    board.set_rate()
    total = board.total
    if full_only:
        for number in range(1, rounds + 1):
            board.full_round("%d s round %d" % (board.seconds, number))
            board.command(b"adc clear\r")
        return

    for number in range(1, rounds + 1):
        board.full_round("round %d" % number)
        got = board.command(b"ltc\r")
        expect("ltc without clear", got == b"ltc\radc: buffer full, send adc clear\r\n", got[:80])
        got = board.command(b"ltc rate 800\r")
        expect("rate change without clear", got == b"ltc rate 800\radc: buffer full, send adc clear\r\n", got[:80])
        got = board.command(b"adc clear\r")
        expect("adc clear after round", got == b"adc clear\r" + OK, got[:80])

    # Other input during a capture is neither echoed nor executed.
    board.full_round("input during capture",
                     board.once(b"hello\rgpio 1\rltc\radc\rltc rate 800\rdac 0 100\rdac id\r", total // 2))
    board.command(b"adc clear\r")
    got = board.command(b"ltc rate\r")
    expect("rate kept after ignored input", (b"ltc: rate %d kHz" % board.rate_khz) in got, got[:80])

    _, samples, end = board.capture(board.once(b"adc clear\r", total // 4))
    expect("abort: flagged", end["aborted"] == 1 and end["overrun"] == 0, end)
    expect("abort: stopped early", end["sent"] == len(samples) < total, (end, len(samples)))
    board.values("abort: values", samples)
    got = board.reader.drain()
    expect("abort: OK after END", got == OK, got[:80])
    got = board.command(b"hello\r")
    expect("abort: echo back", got == b"hello\r", got[:80])

    # A pause longer than the board's ring. Either the board flags the overrun and sends what it has, or the
    # PC's USB driver buffered it all (it buffers a few MB, and how much varies): then every sample must be there.
    # A silent gap is the failure.
    stalled = []

    def stall(count):
        if count >= total // 8 and not stalled:
            stalled.append(True)
            time.sleep(1.5)

    _, samples, end = board.capture(stall)
    if end["overrun"]:
        expect("host stall: overrun flagged, data short", end["aborted"] == 0 and end["sent"] == len(samples) < total,
               (end, len(samples)))
    else:
        expect("host stall: absorbed by the PC, nothing lost", end == {"sent": total, "overrun": 0, "aborted": 0}
               and len(samples) == total, (end, len(samples)))
    board.values("host stall: no silent gap", samples)
    board.reader.drain()
    got = board.command(b"adc clear\r")
    expect("host stall: clear", got == b"adc clear\r" + OK, got[:80])

    board.full_round("after stall")
    board.command(b"adc clear\r")

    # Short pauses the board's ring can absorb: it then sends its backlog back to back,
    # which is where packets once went missing. Nothing may be lost. The ring holds 71 blocks of 512.
    ring_seconds = 71 * 512 / board.rate
    for number in range(1, 4):
        marks = {"next": total // 16}

        def pause(count):  # a bit under half of what the ring holds
            if marks["next"] <= count < total - total // 4:
                marks["next"] = count + total // 16
                time.sleep(0.4 * ring_seconds)

        _, samples, end = board.capture(pause)
        name = "short pauses %d" % number
        expect(name + ": all received", end == {"sent": total, "overrun": 0, "aborted": 0} and len(samples) == total,
               (end, len(samples)))
        board.values(name + ": no gap", samples)
        board.reader.drain()
        board.command(b"adc clear\r")

    board.full_round("ltc 05", line=b"ltc 05\r", seconds=5)
    board.command(b"adc clear\r")

    internal_adc(board)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("port")
    parser.add_argument("--pattern", action="store_true")
    parser.add_argument("--loopback", action="store_true")
    parser.add_argument("--rate", type=int, default=400, choices=(400, 800, 1200, 1600, 2000))
    parser.add_argument("--rounds", type=int, default=1)
    parser.add_argument("--seconds", type=int)
    parser.add_argument("--full-only", action="store_true")
    args = parser.parse_args()

    with serial.Serial(args.port, 115200, timeout=0.02, write_timeout=3) as port:
        port.set_buffer_size(rx_size=262144)
        time.sleep(0.2)
        check = in_order if args.pattern else looped_back if args.loopback else None
        board = Board(port, check, args.seconds, args.rate)
        try:
            run(board, args.rounds, args.full_only)
        except (StreamError, serial.SerialException) as error:
            print("FAIL stopped:", error)
            failures.append("stopped")
            board.clear()

    print("FAILED: %d" % len(failures) if failures else "ALL PASS")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
