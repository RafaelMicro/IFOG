#!/usr/bin/env python3
"""Acceptance test for tools/vcom.py.

usage: python tools/test_vcom.py [port [vcom.exe | vcom.bat]]
With vcom.exe, or the vcom.bat of the portable folder, the board tests run a copy of that in place of
vcom.py.
Without a port only the tests that need no board run. With a port, exactly one board must be connected,
and no DAC80504: it sends "dac 0 1250" (OUT0 to 1.25 V) and expects "dac id" to find no chip.
"""
import array
import collections
import contextlib
import io
import os
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from collections import namedtuple
from unittest import mock

import serial

import adc_proto
import vcom

VCOM = os.path.join(os.path.dirname(os.path.abspath(__file__)), "vcom.py")
command = [sys.executable, "-u", VCOM]  # or a copy of vcom.exe
run_from = None  # for the .exe and .bat: some other folder, to see that the CSVs still go next to them
batch = False  # command is a .bat: run through cmd, and it holds its window after an error
BAD = "adc: use adc [1..60] or adc clear"
SAVED = r"已存檔: (.+?\.csv)"
HEADER = {"src": 1, "rate": 400000, "count": 2, "vref_mv": 3300}  # LTC2323-16
HEADER_ADC = {"src": 0, "rate": 1, "count": 2, "vref_mv": 3300}  # internal ADC

failures = []


def expect(name, condition, detail=""):
    print("PASS" if condition else "FAIL", name, "" if condition else detail, flush=True)
    if not condition:
        failures.append(name)


Port = namedtuple("Port", "device vid pid description", defaults=("",))


class GonePort:
    """A port whose device has been unplugged."""

    in_waiting = 0

    def write(self, data):
        raise serial.SerialException("device gone")

    def read(self, size):
        raise serial.SerialException("device gone")


def offline():
    board, other = Port("COM7", 0x1FC9, 0x0094), Port("COM8", 0x1FC9, 0x0090)
    expect("pick: none", vcom.pick_port([other, Port("COM1", None, None)]) is None)
    expect("pick: one", vcom.pick_port([other, board]) == "COM7")
    expect("pick: two", vcom.pick_port([board, Port("COM9", 0x1FC9, 0x0094)]) is None)

    ext = array.array("h", [-1, 32767])
    with tempfile.TemporaryDirectory() as folder:
        first = vcom.save_capture(HEADER, ext, True, folder)
        second = vcom.save_capture(HEADER, ext, True, folder)
        partial = vcom.save_capture(HEADER, ext, False, folder)
        expect("save: two files", first and second and first != second and len(os.listdir(folder)) == 3,
               os.listdir(folder))
        with open(first) as f:
            text = f.read()
        expect("save: content", text == "index,ext_raw\n0,-1\n1,32767\n", text)
        expect("save: incomplete name", partial and partial.endswith(".csv") and "_incomplete" in partial, partial)
        expect("save: ltc name has the real rate", re.fullmatch(r"ltc_\d{8}_\d{6}_400\.0kHz\.csv", os.path.basename(first)),
               first)
        expect("save: cannot write",
               vcom.save_capture(HEADER, ext, True, os.path.join(folder, "no", "such")) is None)
        internal = vcom.save_capture(HEADER_ADC, array.array("H", [0, 4095]), True, folder)
        with open(internal) as f:
            text = f.read()
        expect("save: internal adc content", text == "index,raw,mV\n0,0,0\n1,4095,3299\n", text)
        expect("save: internal adc name", re.fullmatch(r"adc_\d{8}_\d{6}\.csv", os.path.basename(internal)), internal)

        lines = queue.SimpleQueue()
        lines.put("gpio 1")
        code = vcom.run(GonePort(), lines, folder)
        expect("unplugged: non-zero exit", code != 0, code)


def choose(scans, *typed):
    """Run vcom.choose_port. `scans` are the port lists seen one after the other, `typed` the answers.
    Returns (port chosen, how often it asked, what it printed)."""
    scans, typed = list(scans), list(typed)
    asked = [0]

    def ask(prompt):
        asked[0] += 1
        return typed.pop(0) if typed else None

    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        name = vcom.choose_port(lambda: scans.pop(0) if len(scans) > 1 else scans[0], ask)
        vcom.flush_output()
    return name, asked[0], out.getvalue()


def offline_commands():
    for line in ("adc", "adc 5", "adc 0", "adc x", "ltc", "ltc 5", "ltc 61", "ltc x"):
        expect("capture command: %r" % line, vcom.is_capture(line), line)
    for line in ("adc clear", "ltc rate", "ltc rate 800", "ltc rate 700", "ltc rate x", "ltc trig", "ltc trig -19", "gpio 1", "dac 0 1", "adcx", "hello", ""):
        expect("not a capture: %r" % line, not vcom.is_capture(line), line)


def offline_choose():
    board, second = Port("COM7", 0x1FC9, 0x0094, "board"), Port("COM9", 0x1FC9, 0x0094, "board two")
    other = Port("COM1", None, None, "plain port")

    name, asked, said = choose([[other, board]])
    expect("choose: the only board, no question", name == "COM7" and asked == 0 and "COM7" in said, (name, asked, said))
    name, asked, said = choose([[board, second]], "2")
    expect("choose: two boards, picked by number", name == "COM9" and asked == 1, (name, asked, said))
    expect("choose: the list shows number, port and name", "1) COM7" in said and "board two" in said, said)
    name, asked, said = choose([[other]], "1")
    expect("choose: no board, any port can be picked", name == "COM1" and asked == 1, (name, asked, said))
    name, asked, said = choose([[other], [other, board]], "")
    expect("choose: Enter searches again", name == "COM7" and asked == 1, (name, asked, said))
    for word in ("q", "Q", "quit", " exit "):
        name, asked, said = choose([[other]], word)
        expect("choose: %r leaves" % word, name is None and asked == 1, (name, asked, said))
    name, asked, said = choose([[other]], None)
    expect("choose: end of input leaves", name is None and asked == 1, (name, asked, said))
    name, asked, said = choose([[board, second]], "0", "3", "x", "\u00b2", " 1 ")
    expect("choose: wrong answers ask again", name == "COM7" and asked == 5 and said.count("沒有這個編號") == 4,
           (name, asked, said))
    name, asked, said = choose([[]], "1", "q")
    expect("choose: no ports at all", name is None and asked == 2 and "(沒有)" in said, (name, asked, said))

    with mock.patch("builtins.input", side_effect=EOFError), contextlib.redirect_stdout(io.StringIO()):
        expect("ask: end of input", vcom.ask("? ") is None)
    with mock.patch("builtins.input", side_effect=KeyboardInterrupt), contextlib.redirect_stdout(io.StringIO()):
        expect("ask: Ctrl+C", vcom.ask("? ") is None)

    expect("csv folder: script uses the current one", vcom.csv_folder() == os.getcwd(), vcom.csv_folder())
    with mock.patch.object(sys, "frozen", True, create=True), \
            mock.patch.object(sys, "executable", os.path.join("C:\\", "tool", "vcom.exe")):
        expect("csv folder: exe uses its own", vcom.csv_folder() == os.path.join("C:\\", "tool"), vcom.csv_folder())


class Typed:
    """Lines typed at the prompt, one each time the tool waits; nothing is typed during a capture."""

    def __init__(self, *lines):
        self.lines = list(lines) + [None]

    def get(self, timeout=None):
        return self.lines.pop(0)

    def get_nowait(self):
        raise queue.Empty


def ext_of(i):
    """The external sample the fake board puts next to internal sample i: negative, to check the sign."""
    return -(i % 30000) - 1


class FakeBoard:
    """Enough of the board to drive vcom without hardware.

    "ltc" streams numbered blocks of 1024 samples; "adc" streams 3 internal samples, one block each.
    """

    port = "FAKE"

    def __init__(self, blocks=8, drop_in=None, unplug_after=None, overrun=False, silent=False, pace=0.0,
                 magic=b"ADC3"):
        self.magic = magic
        self.blocks, self.drop_in, self.unplug_after = blocks, drop_in, unplug_after
        self.overrun, self.silent, self.pace = overrun, silent, pace
        self.chunks = collections.deque()
        self.delivered_blocks = 0
        self.last_read = None
        self.longest_gap = 0.0  # between reads while stream data was waiting

    def write(self, data):
        if self.silent:
            return
        self.chunks.append((data, False))
        if data == b"adc clear\r":
            self.chunks.append((b"OK\r\n", False))
        elif data == b"adc\r":
            self.chunks.append((b"%s src=0 rate=1 count=3 vref_mv=3300\r\n" % self.magic, False))
            for number in range(3):
                raw = array.array("H", [number * 1000])
                self.chunks.append((b"ADCB" + (1).to_bytes(4, "little") + raw.tobytes(), True))
            self.chunks.append((b"ADCB\0\0\0\0END sent=3 overrun=0 aborted=0\r\n", False))
        elif data == b"ltc\r":
            self.chunks.append((b"%s src=1 rate=400000 count=%d vref_mv=3300\r\n" % (self.magic, self.blocks * 1024),
                                False))
            for number in range(self.blocks):
                ext = array.array("h", [ext_of(number * 1024 + i) for i in range(1024)])
                wire = b"ADCB" + (1024).to_bytes(4, "little") + ext.tobytes()
                if number == self.drop_in:
                    wire = wire[:100] + wire[354:]  # one 254-byte transfer lost
                self.chunks.append((wire, True))
            end = b"END sent=%d overrun=%d aborted=0\r\n" % (self.blocks * 1024, self.overrun)
            self.chunks.append((b"ADCB\0\0\0\0" + end, False))

    @property
    def in_waiting(self):
        return len(self.chunks[0][0]) if self.chunks else 0

    def read(self, size):
        if not self.chunks:
            self.last_read = None
            time.sleep(0.01)
            return b""
        data, is_block = self.chunks.popleft()
        if is_block:
            now = time.monotonic()
            if self.last_read is not None:
                self.longest_gap = max(self.longest_gap, now - self.last_read)
            if self.unplug_after is not None and self.delivered_blocks >= self.unplug_after:
                raise serial.SerialException("device gone")
        if len(data) > size:
            self.chunks.appendleft((data[size:], is_block))
            data = data[:size]
        elif is_block:
            self.delivered_blocks += 1
        if self.pace:
            time.sleep(self.pace)
        self.last_read = time.monotonic()
        return data


class FailingSamples:
    """Samples whose second CSV chunk cannot be written, like a disk that fills up."""

    def __len__(self):
        return adc_proto.CSV_CHUNK + 10

    def __getitem__(self, part):
        if part.start:
            raise OSError(28, "No space left on device")
        return array.array("h", bytes(2 * 1000))


class SelectedConsole(io.StringIO):
    """A console that blocks for a while on the first progress line, as when its window is being selected."""

    blocked = False

    def write(self, text):
        if "擷取中" in text and not self.blocked:
            self.blocked = True
            time.sleep(0.6)
        return super().write(text)


def session(board, *lines):
    """Run vcom against a fake board. Returns (exit code, {file name: [value column]}, what it printed)."""
    out = io.StringIO()
    with tempfile.TemporaryDirectory() as folder, contextlib.redirect_stdout(out):
        code = vcom.run(board, Typed(*lines), folder)
        files = {}
        for name in os.listdir(folder):
            with open(os.path.join(folder, name)) as f:
                rows = (row.split(",") for row in f.read().splitlines()[1:])
                files[name] = [int(row[1]) for row in rows]
    return code, files, out.getvalue()


def numbered(count):
    return [ext_of(i) for i in range(count)]


def only(files):
    return list(files.items())[0] if len(files) == 1 else ("", None)


def offline_fake_board():
    code, files, said = session(FakeBoard(), "ltc")
    name, values = only(files)
    expect("fake: whole capture", code == 0 and "_incomplete" not in name and values == numbered(8192),
           (code, list(files), said[-200:]))

    code, files, said = session(FakeBoard(), "adc")
    name, values = only(files)
    expect("fake: internal adc capture", code == 0 and name.startswith("adc_") and values == [0, 1000, 2000],
           (code, list(files), said[-200:]))

    code, files, said = session(FakeBoard(), "ltc rate 800")
    expect("fake: rate command is not a capture", code == 0 and files == {}, (code, list(files), said[-200:]))

    code, files, said = session(FakeBoard(overrun=True), "ltc")
    expect("fake: overrun is marked incomplete", "_incomplete" in only(files)[0], (list(files), said[-200:]))

    code, files, said = session(FakeBoard(drop_in=5), "ltc", "gpio 1")
    name, values = only(files)
    expect("lost data mid stream: good part saved as incomplete",
           "_incomplete" in name and values == numbered(5 * 1024), (list(files), len(values or []), said[-300:]))
    expect("lost data mid stream: session goes on", code == 0, (code, said[-300:]))

    code, files, said = session(FakeBoard(unplug_after=6), "ltc")
    name, values = only(files)
    expect("unplugged mid stream: non-zero exit", code != 0, code)
    expect("unplugged mid stream: good part saved as incomplete",
           "_incomplete" in name and values and values == numbered(len(values)) and len(values) >= 5 * 1024,
           (list(files), len(values or []), said[-300:]))

    code, files, said = session(FakeBoard(silent=True), "gpio 1")
    expect("port that does not answer: refused", code != 0 and "已連線" not in said, (code, said[-300:]))

    code, files, said = session(FakeBoard(magic=b"ADC2"), "ltc")
    expect("firmware with the old format: no file", files == {}, (list(files), said[-300:]))

    with tempfile.TemporaryDirectory() as folder, contextlib.redirect_stdout(io.StringIO()):
        saved = vcom.save_capture(HEADER, FailingSamples(), True, folder)
        left = os.listdir(folder)
    expect("write fails half way: nothing left behind", saved is None and left == [], (saved, left))

    board = FakeBoard(blocks=600, pace=0.003)
    console = SelectedConsole()
    with tempfile.TemporaryDirectory() as folder, contextlib.redirect_stdout(console):
        vcom.run(board, Typed("ltc"), folder)
    expect("blocked console: port still read", console.blocked and board.longest_gap < 0.09,
           (console.blocked, board.longest_gap))


class Tool:
    def __init__(self, folder, args=(), encoding="utf-8"):
        self.folder = folder
        env = dict(os.environ, PYTHONIOENCODING=encoding)
        line = [*command, *args]
        self.process = subprocess.Popen(subprocess.list2cmdline(line) if batch else line, shell=batch,
                                        cwd=run_from or folder, env=env, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.output = bytearray()
        self.seen = 0
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        while True:
            chunk = self.process.stdout.read1(4096)
            if not chunk:
                return
            self.output += chunk

    def text(self):
        return bytes(self.output).decode("utf-8", "replace")

    def send(self, line):
        self.process.stdin.write(line.encode("utf-8") + b"\n")
        self.process.stdin.flush()

    def wait_for(self, pattern, timeout=15.0):
        """The first match of `pattern` in output not yet consumed, or None."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            text = self.text()
            found = re.search(pattern, text[self.seen:])
            if found:
                self.seen += found.end()
                return found
            if self.process.poll() is not None and text == self.text():
                break
            time.sleep(0.02)
        return None

    def says(self, name, line, pattern, timeout=15.0):
        self.send(line)
        found = self.wait_for(pattern, timeout)
        expect(name, found, self.text()[-300:])
        return found

    def saved(self, name, timeout=40.0):
        """Wait for a saved file; return (its path, number of data rows, output up to the path)."""
        start = self.seen
        found = self.wait_for(SAVED, timeout)
        if not found:
            expect(name + ": saved", False, self.text()[-300:])
            return "", -1, ""
        before = self.text()[start:self.seen]
        self.wait_for("> ", 5.0)
        path = os.path.join(self.folder, found.group(1).strip())
        if not os.path.exists(path):
            expect(name + ": csv next to the tool", False, path)
            return "", -1, before
        with open(path) as f:
            rows = sum(1 for _ in f) - 1
        return path, rows, before

    def finish(self, name, timeout=15.0):
        try:
            code = self.process.wait(timeout)
        except subprocess.TimeoutExpired:
            self.process.kill()
            code = "timeout"
        time.sleep(0.2)
        clean = "Traceback" not in self.text() and "Fatal" not in self.text()
        expect(name + ": exit 0", code == 0, (code, self.text()[-300:]))
        expect(name + ": no traceback", clean, self.text()[-600:])


def with_board(port_name, folder):
    tool = Tool(folder)
    expect("autodetect", tool.wait_for("已連線 " + port_name), tool.text())
    tool.says("gpio 1", "gpio 1", r"OK")
    tool.says("gpio 0", "gpio 0", r"OK")
    tool.says("not a command", "hello", "不是指令")
    tool.says("bad argument", "adc 0", re.escape(BAD))
    tool.says("dac set", "dac 0 1250", "OK")
    tool.says("dac read without a chip", "dac id", "dac: no response")

    tool.says("rate: set 800", "ltc rate 800", r"ltc: rate 800 kHz \(79\d{4} Hz\)")
    tool.says("rate: read back", "ltc rate", r"ltc: rate 800 kHz \(79\d{4} Hz\)")
    tool.says("rate: not in the list", "ltc rate 700", re.escape("ltc: use ltc [1..60] | ltc rate [400|800|1200|1600|2000] | ltc trig [-40..20]"))
    tool.says("rate: back to 400", "ltc rate 400", r"ltc: rate 400 kHz \(400000 Hz\)")
    tool.says("rate: read 400", "ltc rate", r"ltc: rate 400 kHz \(400000 Hz\)")

    tool.send("ltc 1")
    path, rows, _ = tool.saved("ltc 1")
    expect("ltc 1: 400000 rows", rows == 400000 and "_incomplete" not in path, (path, rows))

    tool.send("ltc")
    path, rows, _ = tool.saved("ltc")
    expect("ltc: 800000 rows", rows == 800000 and "_incomplete" not in path, (path, rows))
    if path:
        with open(path) as f:
            head = [f.readline(), f.readline()]
        expect("ltc: csv columns", head[0] == "index,ext_raw\n" and re.match(r"0,-?\d+\n$", head[1]), head)

    tool.send("adc 3")
    path, rows, _ = tool.saved("adc 3")
    expect("adc 3: 3 rows", rows == 3 and "_incomplete" not in path, (path, rows))
    if path:
        with open(path) as f:
            head = [f.readline(), f.readline()]
        expect("adc: csv columns", head[0] == "index,raw,mV\n" and re.match(r"0,\d+,\d+\n$", head[1]), head)

    tool.send("ltc 10")
    time.sleep(1.0)
    tool.send("adc clear")
    path, rows, said = tool.saved("stop early")
    expect("stop early: partial but normal file", 100000 <= rows < 4000000 and "_incomplete" not in path, (path, rows))
    expect("stop early: says so", "中途停止" in said, said[-200:])

    tool.send("ltc 1")
    time.sleep(0.99)
    tool.send("adc clear")
    path, rows, _ = tool.saved("clear at the end")
    expect("clear at the end: file", 0 < rows <= 400000 and "_incomplete" not in path, (path, rows))
    time.sleep(0.5)
    tool.send("ltc 1")
    path, rows, _ = tool.saved("after clear at the end")
    expect("after clear at the end: next ltc works", rows == 400000, (path, rows))

    tool.send("ltc 10")
    time.sleep(0.5)
    tool.says("typed during capture", "gpio 1", "忽略: gpio 1")
    tool.send("adc clear")
    path, rows, _ = tool.saved("after ignored input")
    expect("after ignored input: file", rows > 0, (path, rows))

    for khz in (800, 1200, 1600, 2000):
        tool.says("rate %d" % khz, "ltc rate %d" % khz, r"ltc: rate %d kHz \(\d+ Hz\)" % khz)
        tool.send("ltc 1")
        path, rows, _ = tool.saved("ltc 1 at %d kHz" % khz)
        expect("ltc 1 at %d kHz: about %d rows" % (khz, khz * 1000),
               abs(rows - khz * 1000) <= khz * 1000 * 0.01 and "_incomplete" not in path, (path, rows))
    tool.says("rate: back to 400 after the sweep", "ltc rate 400", r"ltc: rate 400 kHz \(400000 Hz\)")

    tool.send("ltc 10")
    time.sleep(1.0)
    tool.send("quit")
    found = tool.wait_for(SAVED, 40.0)
    expect("quit during capture: saved", found, tool.text()[-300:])
    tool.finish("quit during capture")

    tool = Tool(folder, [port_name])
    expect("explicit port", tool.wait_for("已連線 " + port_name), tool.text())
    tool.send("ltc 1")
    path, rows, _ = tool.saved("new run")
    expect("new run: board was left ready", rows == 400000, (path, rows))
    tool.process.stdin.close()
    tool.finish("end of input")

    tool = Tool(folder, ["COM999"])
    if batch:
        time.sleep(3.0)
        expect("bad port: window held", tool.process.poll() is None and "無法開啟" in tool.text(), tool.text())
    tool.process.stdin.close()  # the "press any key" gets end of input
    try:
        code = tool.process.wait(15)
    except subprocess.TimeoutExpired:
        tool.process.kill()
        code = 0
    time.sleep(0.2)
    expect("bad port: message", code != 0 and "無法開啟" in tool.text() and "Traceback" not in tool.text(),
           (code, tool.text()))

    tool = Tool(folder, encoding="cp1252")
    time.sleep(1.5)
    tool.send("gpio 0")
    time.sleep(1.0)
    tool.send("quit")
    tool.finish("cp1252 console")
    expect("cp1252 console: reply shown", "OK" in tool.text(), tool.text())


def main():
    offline()
    offline_commands()
    offline_choose()
    offline_fake_board()
    if len(sys.argv) > 1:
        global run_from, batch
        with tempfile.TemporaryDirectory() as folder, tempfile.TemporaryDirectory() as elsewhere:
            if len(sys.argv) > 2 and sys.argv[2].lower().endswith(".bat"):
                # as unzipped by a user: a space, brackets and Chinese in the folder name, run from inside
                copy = os.path.join(folder, "vcom 測試 (1)")
                shutil.copytree(os.path.dirname(os.path.abspath(sys.argv[2])), copy)
                command[:] = [os.path.join(copy, os.path.basename(sys.argv[2]))]
                batch = True
                run_from = elsewhere
                folder_used = copy
            elif len(sys.argv) > 2:
                command[:] = [shutil.copy(sys.argv[2], folder)]
                run_from = elsewhere
                folder_used = folder
            else:
                folder_used = folder
            with_board(sys.argv[1], folder_used)
    print("FAILED: %d" % len(failures) if failures else "ALL PASS")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
