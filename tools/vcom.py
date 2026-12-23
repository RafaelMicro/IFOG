#!/usr/bin/env python3
"""Type commands to the board and save ADC captures as CSV.

usage: python tools/vcom.py [port]      e.g. python tools/vcom.py COM7
       vcom.bat [port]                  the same without an installed Python, see tools/build_portable.py
       vcom.exe [port]                  the same as one file, see tools/build_exe.py
Without a port, the only one with the board's USB ID is used; if there is none or more than one,
the ports are listed to pick from. The script needs pyserial; vcom.bat and vcom.exe bring their own.

Commands:  gpio 1 | gpio 0 | pwm <1-2000 kHz, up to 3 decimals> | pwm 0 | pwm | adc [1-60] | ltc [1-60] | adc clear
           ltc rate [400|800|1200|1600|2000] | dac <0-3> [mV] | dac id | dac reg 0x<addr> [0x<value>] | quit
adc captures the internal ADC, one sample a second; ltc the LTC2323-16 at the rate set with "ltc rate" (kHz).
While capturing, only "adc clear" (stop and keep the data) and "quit" are used; Ctrl+C is "quit".
CSV files are saved in the current folder; vcom.bat and vcom.exe save them next to themselves.
"""
import argparse
import datetime
import os
import queue
import signal
import sys
import threading
import time
import traceback

import serial
from serial.tools import list_ports

from adc_proto import SRC_LTC, Reader, StreamError, write_csv

USB_ID = (0x1FC9, 0x0094)  # usb_device_descriptor.h
EXCEL_ROWS = 1048575  # data rows below the title row
QUIT_WORDS = ("quit", "exit")
HELP = ("指令: gpio 1 | gpio 0 | adc clear | quit\n"
        "      pwm <1-2000 kHz，可帶 3 位小數，例 pwm 123.456> | pwm 0 (關) | pwm (讀實際頻率和最小一格)\n"
        "      adc [1-60]  內部 ADC，每秒 1 筆，取 N 秒\n"
        "      ltc [1-60]  外部 LTC2323-16，取 N 秒；取樣率先用 ltc rate 400|800|1200|1600|2000 (kHz) 設定，\n"
        "                  ltc rate 不加數字是查目前的值\n"
        "      ltc trig [-40..20]  SPI 觸發點（timer tick，6.67 ns；負的是在 CNV 下降之前），決定 CNV 下降到第一個 SCK 的時間\n"
        "      dac <0-3> [0-2499 mV] | dac id | dac reg 0x<位址> [0x<值>]")
CAPTURE_WORDS = ("adc", "ltc")


def is_capture(line):
    """Whether the line asks for a capture, whose reply is a stream (or an error line instead)."""
    word = line.split(" ", 1)[0]
    return (word in CAPTURE_WORDS and line != "adc clear" and not line.startswith(("ltc rate", "ltc trig")))


# Printing has its own thread: a console window that is being selected (or paused) blocks every write,
# and the port must be read meanwhile or the board's buffer overruns.
_output = queue.Queue()
_printer = None


def _print_queued():
    while True:
        text, end = _output.get()
        try:
            print(text, end=end, flush=True)
        except (OSError, ValueError):
            pass  # nowhere left to print to
        finally:
            _output.task_done()


def say(text="", end="\n"):
    global _printer
    if _printer is None:
        _printer = threading.Thread(target=_print_queued, daemon=True)
        _printer.start()
    _output.put((text, end))


def flush_output():
    """Wait until everything said so far is on the screen."""
    _output.join()


def pick_port(ports):
    """The device name of the only port with the board's USB ID, else None."""
    found = [p.device for p in ports if (p.vid, p.pid) == USB_ID]
    return found[0] if len(found) == 1 else None


def ask(prompt):
    """One typed line, or None at end of input or Ctrl+C."""
    say(prompt, end="")
    flush_output()
    try:
        return input()
    except (EOFError, KeyboardInterrupt):
        say()
        return None


def choose_port(scan, ask):
    """The board's port: found by its USB ID, else picked from a list. None to give up.

    scan() returns the ports there are now; ask(prompt) returns a typed line or None.
    """
    while True:
        ports = scan()
        name = pick_port(ports)
        if name:
            say("找到板子 %s" % name)
            return name
        say("找不到唯一的板子 (USB ID %04X:%04X)，目前的序列埠:" % USB_ID)
        numbers = {}
        for number, p in enumerate(ports, 1):
            numbers[str(number)] = p.device
            say("  %d) %s  %s%s" % (number, p.device, p.description,
                                    "  [%04X:%04X]" % (p.vid, p.pid) if p.vid else ""))
        if not ports:
            say("  (沒有)")
        typed = ask("輸入編號，Enter 重新搜尋，q 離開: ")
        if typed is None or typed.strip().lower() in ("q",) + QUIT_WORDS:
            return None
        typed = typed.strip()
        if typed in numbers:
            return numbers[typed]
        if typed:
            say("沒有這個編號: %s" % typed)


def csv_folder():
    """Where captures are saved. The executable unpacks itself elsewhere, so it must not use __file__."""
    if getattr(sys, "frozen", False):
        return os.path.dirname(sys.executable)
    return os.getcwd()


def hold_window(read_line):
    """A double clicked executable's window closes with the program: wait, so that an error can be read."""
    if getattr(sys, "frozen", False) and sys.stdin is not None and sys.stdin.isatty():
        say("按 Enter 關閉")
        flush_output()
        try:
            read_line()
        except (EOFError, KeyboardInterrupt):
            pass


def save_capture(header, samples, complete, directory):
    """Write the samples to a new file in `directory`. Returns its path, or None if it cannot be written."""
    ltc = header["src"] == SRC_LTC
    # The rate in the name is the real one: 800 kHz and 1.6 MHz are not whole ticks of the board's timer.
    stem = datetime.datetime.now().strftime(("ltc_%%Y%%m%%d_%%H%%M%%S_%.1fkHz" % (header["rate"] / 1000))
                                            if ltc else "adc_%Y%m%d_%H%M%S")
    stem += "" if complete else "_incomplete"
    path = os.path.join(directory, stem + ".csv")
    number = 2
    while os.path.exists(path):
        path = os.path.join(directory, "%s_%d.csv" % (stem, number))
        number += 1

    def progress(rows):
        if rows < len(samples):
            say("\r寫檔中 %d%%" % (100 * rows // len(samples)), end="")

    try:
        write_csv(path, header, samples, progress)
    except OSError as error:
        say("\n存檔失敗: %s" % error)
        return None

    say("\r已存檔: %s" % os.path.basename(path))
    say("%d 筆，取樣率 %d Hz" % (len(samples), header["rate"]), end="")
    if samples and ltc:
        say("，ext_raw 最小 %d / 最大 %d" % (min(samples), max(samples)), end="")
    elif samples:
        mean = sum(samples) / len(samples)
        say("，raw 最小 %d / 最大 %d / 平均 %.1f（%.0f mV）"
            % (min(samples), max(samples), mean, mean * header["vref_mv"] / 4096), end="")
    say()
    if len(samples) > EXCEL_ROWS:
        say("注意: 超過 Excel 的列數上限 (%d)，Excel 只能開到前面一部分。" % EXCEL_ROWS)
    return path


class Session:
    def __init__(self, port, lines, directory):
        self.port = port
        self.lines = lines  # typed lines; None means no more input
        self.directory = directory
        self.reader = Reader(port)
        self.quit = False

    def next_line(self):
        while True:
            try:
                return self.lines.get(timeout=0.1)  # a timeout keeps Ctrl+C working on Windows
            except queue.Empty:
                pass

    def sync(self):
        """Bring the board to idle. Returns what came back for "adc clear"."""
        self.port.write(b"\r")
        self.reader.drain()
        self.port.write(b"adc clear\r")
        return self.reader.drain()

    def show(self, data, sent):
        """Print the board's reply, without the echo of what was sent."""
        if data.startswith(sent):
            data = data[len(sent) :]
        say(data.decode("utf-8", "replace").strip() or "(不是指令，板子只回傳原字串)")

    def command(self, line):
        sent = line.encode("utf-8", "replace") + b"\r"
        self.port.write(sent)
        if is_capture(line):
            self.capture(sent)
        else:
            self.show(self.reader.drain(), sent)

    def capture(self, sent):
        """`sent` asked for a capture. Read it, leave the board idle, then save."""
        stopping = [False]
        shown = [time.monotonic()]

        def stop():
            if not stopping[0]:
                stopping[0] = True
                self.port.write(b"adc clear\r")

        def on_block(received):
            while True:
                try:
                    typed = self.lines.get_nowait()
                except queue.Empty:
                    break
                word = None if typed is None else typed.strip()
                if word is None or word in QUIT_WORDS:
                    self.quit = True
                    stop()
                elif typed == "adc clear":
                    stop()
                elif word:
                    say("\n擷取中，忽略: %s（只能打 adc clear 或 quit）" % typed)
            now = time.monotonic()
            if now - shown[0] >= 0.5:
                shown[0] = now
                header = self.reader.header
                say("\r擷取中 %.1f / %.0f 秒" % (received / header["rate"], header["count"] / header["rate"]), end="")

        self.reader.header = self.reader.data = None
        try:
            first = self.reader.until(b"\r\n")
            if b"ADC1 " in first or b"ADC2 " in first:
                say("板子的韌體是舊版（資料格式不同），請燒錄新版韌體。")
                self.sync()
                return
            if b"ADC3 " not in first:  # refused: an error reply instead of a stream
                self.show(first + self.reader.drain(), sent)
                return
            self.reader.buf[:0] = first
            header, samples, end = self.reader.stream(on_block)
        except (StreamError, ValueError, KeyError) as error:
            say("\n擷取中斷: 收到的資料不完整或逾時 (%s)" % str(error)[:100])
            try:
                self.sync()
            finally:
                self.salvage()
            return
        except serial.SerialException:
            say()
            self.salvage()
            raise
        self.sync()  # before writing, which can take long or fail
        say()

        complete = True
        if end["overrun"]:
            complete = False
            say("資料不完整: 板子緩衝區滿了（電腦讀取太慢），只有前 %d 筆。" % len(samples))
        elif len(samples) != end["sent"]:
            complete = False
            say("資料不完整: 板子送出 %d 筆，電腦只收到 %d 筆。" % (end["sent"], len(samples)))
        elif end["aborted"]:
            say("已中途停止。")
        elif len(samples) != header["count"]:
            complete = False
            say("資料不完整: 應有 %d 筆，只有 %d 筆。" % (header["count"], len(samples)))
        save_capture(header, samples, complete, self.directory)

    def salvage(self):
        """The stream broke: keep what arrived whole before that, marked incomplete."""
        header, samples = self.reader.header, self.reader.data
        if header and samples:
            say("資料不完整: 只保留中斷前的 %d 筆。" % len(samples))
            save_capture(header, samples, False, self.directory)
        else:
            say("這次沒有存檔。")


def run(port, lines, directory):
    """Serve typed lines until "quit" or end of input. Returns the exit code."""
    session = Session(port, lines, directory)
    try:
        if b"OK\r\n" not in session.sync():
            say("%s 沒有照板子的方式回應，請確認埠號是不是板子的 USB 虛擬 COM。" % getattr(port, "port", ""))
            return 1
        say("已連線 %s" % getattr(port, "port", ""))
        say(HELP)
        say("CSV 存在: %s" % directory)
        while not session.quit:
            say("> ", end="")
            line = session.next_line()
            if line is None or line.strip() in QUIT_WORDS:
                break
            if line.strip():
                session.command(line)
        say()
        return 0
    except StreamError as error:
        say("\n板子沒有照預期回應: %s" % error)
        return 1
    except serial.SerialException as error:
        say("\n序列埠中斷（USB 被拔掉了？）: %s" % error)
        return 1
    finally:
        flush_output()


def read_keyboard(lines):
    try:
        for line in sys.stdin:
            lines.put(line.rstrip("\r\n"))
    except (OSError, UnicodeDecodeError):
        pass
    lines.put(None)


def main():
    parser = argparse.ArgumentParser(description="Type commands to the board and save ADC captures.")
    parser.add_argument("port", nargs="?", help="e.g. COM7; found by USB ID when left out")
    args = parser.parse_args()
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(errors="replace")  # a console without Chinese characters must not crash

    name = args.port or choose_port(lambda: sorted(list_ports.comports()), ask)
    if name is None:
        return 2
    try:
        port = serial.Serial(name, 115200, timeout=0.02, write_timeout=3)
    except serial.SerialException as error:
        say("無法開啟 %s（不存在，或被其他程式開著？）: %s" % (name, error))
        hold_window(input)
        return 1

    with port:
        if hasattr(port, "set_buffer_size"):  # Windows
            port.set_buffer_size(rx_size=262144)
        lines = queue.SimpleQueue()
        threading.Thread(target=read_keyboard, args=(lines,), daemon=True).start()
        signal.signal(signal.SIGINT, lambda *unused: lines.put("quit"))
        code = run(port, lines, csv_folder())
    if code != 0:
        while not lines.empty():  # typed before the error was shown
            lines.get()
        hold_window(lines.get)  # the keyboard thread owns stdin by now
    return code


if __name__ == "__main__":
    try:
        code = main()
    except KeyboardInterrupt:
        code = 2
    except Exception:
        flush_output()
        traceback.print_exc()
        hold_window(input)
        code = 1
    flush_output()
    sys.exit(code)
