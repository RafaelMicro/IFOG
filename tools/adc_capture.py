#!/usr/bin/env python3
"""Capture one round from the board (2 s) and save it as CSV.

usage: python tools/adc_capture.py <port> <out.csv> [ltc|adc]      e.g. COM353 out.csv
  ltc  the LTC2323-16 at the rate the board is set to (default); CSV columns index,ext_raw (signed)
  adc  the internal ADC, one sample a second; CSV columns index,raw,mV
Needs pyserial. Close any terminal that has the port open.
Exit code: 0 complete, 1 incomplete or failed.
"""
import sys
import time

import serial

from adc_proto import Reader, StreamError, write_csv


def capture(port_name, command):
    with serial.Serial(port_name, 115200, timeout=0.02, write_timeout=3) as port:
        time.sleep(0.2)
        reader = Reader(port)
        port.write(b"\r")  # end any partial line
        reader.drain()
        port.write(b"adc clear\r")  # also ends a round left over from before
        reader.drain()
        port.write(command + b"\r")
        result = reader.stream()
        port.write(b"adc clear\r")
        reader.drain()
        return result


def main():
    if len(sys.argv) not in (3, 4) or (len(sys.argv) == 4 and sys.argv[3] not in ("ltc", "adc")):
        print(__doc__)
        return 1
    try:
        header, samples, end = capture(sys.argv[1], sys.argv[3].encode() if len(sys.argv) == 4 else b"ltc")
    except (StreamError, serial.SerialException) as error:
        print("capture failed:", error)
        return 1

    write_csv(sys.argv[2], header, samples)

    print("%d of %d samples at %d Hz -> %s" % (len(samples), header["count"], header["rate"], sys.argv[2]))
    if samples:
        if header["src"]:
            print("ext_raw min %d, max %d" % (min(samples), max(samples)))
        else:
            mean = sum(samples) / len(samples)
            print("raw min %d, max %d, mean %.1f (%.0f mV)"
                  % (min(samples), max(samples), mean, mean * header["vref_mv"] / 4096))
    complete = len(samples) == header["count"] and end == {"sent": header["count"], "overrun": 0, "aborted": 0}
    if not complete:
        print("INCOMPLETE: overrun=%(overrun)d aborted=%(aborted)d sent=%(sent)d" % end)
    return 0 if complete else 1


if __name__ == "__main__":
    sys.exit(main())
