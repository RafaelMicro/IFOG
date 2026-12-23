"""PC side of the board's ADC stream.

    "ADC3 src=<0|1> rate=<hz> count=<n> vref_mv=<mv>\\r\\n"    src 0: internal ADC (1 sample/s), 1: LTC2323-16
    blocks: "ADCB" + uint32 LE n + n x 16 bit LE: src 0 uint16 internal ADC (0..4095), src 1 int16 LTC2323-16
    end:    "ADCB" + uint32 LE 0, then "END sent=<n> overrun=<0|1> aborted=<0|1>\\r\\n"
"""
import array
import os
import struct
import sys
import time

SRC_INTERNAL, SRC_LTC = 0, 1


class StreamError(Exception):
    pass


def _fields(line):
    """b'END sent=3 overrun=0' -> {'sent': 3, 'overrun': 0}"""
    return {k: int(v) for k, v in (item.split("=") for item in line.decode("ascii").split()[1:])}


CSV_CHUNK = 400000


def csv_columns(header):
    return "index,ext_raw" if header["src"] == SRC_LTC else "index,raw,mV"


def write_csv(path, header, data, on_progress=None):
    """Write index,ext_raw (LTC2323-16) or index,raw,mV (internal ADC).

    on_progress(rows_written) is called after each chunk.
    The file appears under `path` only once it is complete; until then it is `path`.part.
    """
    vref = header["vref_mv"]
    part = path + ".part"
    try:
        with open(part, "w", newline="") as out:
            out.write(csv_columns(header) + "\n")
            for first in range(0, len(data), CSV_CHUNK):
                chunk = data[first : first + CSV_CHUNK]
                if header["src"] == SRC_LTC:
                    out.writelines("%d,%d\n" % row for row in enumerate(chunk, first))
                else:
                    out.writelines("%d,%d,%d\n" % (i, raw, raw * vref // 4096) for i, raw in enumerate(chunk, first))
                if on_progress:
                    on_progress(first + len(chunk))
        os.replace(part, path)
    except BaseException:
        try:
            os.remove(part)
        except OSError:
            pass
        raise


class Reader:
    def __init__(self, port):
        self.port = port
        self.buf = bytearray()
        self.header = None  # header of the capture being read
        self.data = None  # its blocks known to be whole, kept if the stream then breaks

    def _fill(self, deadline, what):
        chunk = self.port.read(self.port.in_waiting or 1)
        if chunk:
            self.buf += chunk
        elif time.monotonic() > deadline:
            raise StreamError("timeout waiting for %s, last bytes %r" % (what, bytes(self.buf[-60:])))

    def exact(self, size, timeout=3.0):
        deadline = time.monotonic() + timeout
        while len(self.buf) < size:
            self._fill(deadline, "%d bytes" % size)
        data = bytes(self.buf[:size])
        del self.buf[:size]
        return data

    def until(self, marker, timeout=3.0):
        """Return everything up to and including `marker`."""
        deadline = time.monotonic() + timeout
        while marker not in self.buf:
            self._fill(deadline, repr(marker))
        return self.exact(self.buf.index(marker) + len(marker))

    def drain(self, quiet=0.3, limit=5.0):
        """Read until nothing has arrived for `quiet` seconds; return and forget it."""
        start = last = time.monotonic()
        while True:
            chunk = self.port.read(self.port.in_waiting or 1)
            now = time.monotonic()
            if chunk:
                self.buf += chunk
                last = now
            if now - last > quiet or now - start > limit:
                data = bytes(self.buf)
                self.buf.clear()
                return data

    def stream(self, on_block=None):
        """Read one capture. Returns (header dict, samples, end dict).

        The samples are unsigned for the internal ADC (header["src"] 0, a block a second) and signed for
        the LTC2323-16 (1). on_block(samples_so_far) is called after each block.
        """
        preamble = self.until(b"\r\n")
        start = preamble.find(b"ADC3 ")
        if start < 0:
            raise StreamError("no stream header, got %r" % preamble)
        header = self.header = _fields(preamble[start:])
        if header["src"] not in (SRC_INTERNAL, SRC_LTC):
            raise StreamError("unknown source %d" % header["src"])

        data = self.data = array.array("h" if header["src"] == SRC_LTC else "H")
        block = None
        while True:
            magic, count = struct.unpack("<4sI", self.exact(8))
            if magic != b"ADCB" or count > 65536:
                raise StreamError("bad block header %r count=%d" % (magic, count))
            # The next header is where it should be, so the block before it was whole.
            if block is not None:
                data += block
            if count == 0:
                break
            block = array.array(data.typecode, self.exact(2 * count))
            if sys.byteorder == "big":
                block.byteswap()
            if on_block:
                on_block(len(data) + count)

        line = self.until(b"\r\n")
        if not line.startswith(b"END "):
            raise StreamError("no END line, got %r" % line)
        return header, data, _fields(line)
