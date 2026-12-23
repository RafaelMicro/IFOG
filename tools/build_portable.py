#!/usr/bin/env python3
"""Build tools/dist/vcom-portable/ and .zip: vcom.py with the official no-install Python and pyserial.

usage: python tools/build_portable.py [python-embed.zip]
Without an argument the embeddable package is downloaded from python.org (certificate checked). Either
way its SHA-256 must match the one below. Needs pyserial installed here: that copy is bundled.
Nothing is compiled or packed: the folder holds python.org's signed files and plain .py sources.
"""
import hashlib
import os
import shutil
import sys
import tempfile
import urllib.request
import zipfile
from importlib import metadata

import serial

PYTHON = "3.13.17"
PYTHON_ZIP = "python-%s-embed-amd64.zip" % PYTHON
PYTHON_URL = "https://www.python.org/ftp/python/%s/%s" % (PYTHON, PYTHON_ZIP)
PYTHON_SHA256 = "9e35319bffedab8b36ad44d8f377cb4f1733bcec257a0b6d04d94f01486ddb38"
PTH = "python313._pth"  # lists where this Python looks for modules; nothing else counts

TOOLS = os.path.dirname(os.path.abspath(__file__))
DIST = os.path.join(TOOLS, "dist")
NAME = "vcom-portable"

# Exit code 2 is "left from the port list": nothing to read, so the window may close.
BAT = """@echo off
setlocal
rem CSV files go here, however this was started ("run as administrator" starts in System32)
pushd "%~dp0"
"%~dp0python\\python.exe" -X utf8 "%~dp0app\\vcom.py" %*
set code=%errorlevel%
if not "%code%"=="0" if not "%code%"=="2" pause
exit /b %code%
"""

README = """LPC55S28 板子指令工具

需要：64 位元 Windows 10 以上。不用安裝 Python。

使用方式
1. zip 是從郵件、Teams 或網路取得的話：先確認來源，再對 zip 按右鍵 → 內容 → 勾選「解除封鎖」，
   否則每次雙擊可能都會跳安全性警告。然後把 zip 解壓縮到本機資料夾（不要在 zip 裡直接執行，也不要放在網路磁碟）。
2. 板子的 High Speed USB 接到電腦。
3. 雙擊 vcom.bat。
   - 找到唯一的板子（USB ID 1FC9:0094）就直接連線。
   - 找不到或有多塊時，會列出序列埠：輸入編號選擇，Enter 重新搜尋，q 離開。
   - 要指定埠號，在命令列執行：vcom.bat COM7
4. 輸入指令。輸入 quit 離開。

指令
  gpio 1 / gpio 0            GPIO 輸出高 / 低
  pwm K                      PWM K kHz（1~2000，可帶 3 位小數，例 pwm 123.456），回應實際設定的頻率
  pwm 0 / pwm                關閉 / 讀目前實際頻率和相鄰一格
  adc / adc N                內部 ADC，每秒 1 筆，取 2 秒 / N 秒（1~60），存成 CSV
  ltc / ltc N                外部 ADC（LTC2323-16），取 2 秒 / N 秒（1~60），存成 CSV
  ltc rate K                 外部 ADC 取樣率 K kHz：400、800、1200、1600、2000（開機 400），回應實際取樣率
  ltc rate                   讀目前的取樣率
  ltc trig T                 SPI 觸發點，T = -40~20 個 timer tick（6.67 ns），負的是在 CNV 下降之前；ltc trig 讀目前值
  adc clear                  擷取中提早結束
  dac id                     檢查 DAC
  dac C                      讀通道 C（0~3）的設定值
  dac C MV                   通道 C 輸出 MV mV（0~2499）。會真的改變輸出電壓
  dac reg 0xA [0xVVVV]       讀 / 寫 DAC 暫存器

CSV
  存在這個資料夾（和 vcom.bat 同一層），開啟時畫面上會顯示位置。
  adc_*.csv 欄位：index, raw, mV（index 就是秒）。ltc_*.csv 欄位：index, ext_raw，時間 = index / 取樣率（取樣率在檔名裡）。
  ltc 的檔案約每百萬筆 8 MB，超過 1048575 筆的擷取 Excel 開不完全部列。

公式
  板子的 timer 是 150 MHz，一個 tick = 1 / 150 MHz = 6.67 ns。週期只能是整數個 tick，所以頻率不能每個值都調到。

  PWM（pwm K，K 是 kHz，下面的 f 是 Hz）
    週期 tick 數 N = 150000000 / f，四捨五入成整數
    實際頻率 = 150000000 / N
    相鄰兩個週期的頻率差（最小一格）= 150000000 / (N x (N - 1))，約等於 f x f / 150000000
    PWM1 高電位 = N / 2 進位成整數個 tick，PWM2 高電位 = N / 2 捨去（N 是奇數時 PWM1 多 1 tick）
    PWM1 的 duty = PWM1 高電位 tick 數 / N
    例：pwm 100 -> N = 1500，100000 Hz，高低各 750 tick（50.00%%）
        pwm 400 -> N = 375，400000 Hz，PWM1 高 188 / PWM2 高 187 tick（PWM1 50.13%%）
        pwm 401 -> N = 374，實際 401069.519 Hz，高低各 187 tick（50.00%%），下一格是 402144.772 Hz
        pwm 123.456 -> N = 1215，實際 123456.790 Hz
    範圍 1 kHz（N = 150000）到 2000 kHz（N = 75）。
    頻率和 N 是板子回報的值；高電位 tick 數是由 timer 的設定推算的，還沒有用儀器量過。
    用邏輯分析儀量 duty 時，取樣率要遠高於 150 MHz，不然邊緣和取樣點對不齊，看起來 duty 會跳動（約 0.1 個百分點）。

  外部 ADC 取樣率（ltc rate K，K 是 kHz）
    N = 150000000 / (K x 1000)，四捨五入成整數
    實際取樣率 = 150000000 / N
    400、1200、2000 kHz 剛好；800 kHz -> N = 188 -> 797872 Hz；1600 kHz -> N = 94 -> 1595745 Hz
    ltc N 的筆數 = 實際取樣率 x N 秒；第 index 筆的時間 = index / 實際取樣率（秒）
    CSV 檔名裡的取樣率只到 0.1 kHz；要精確的時間請用 ltc rate 回應的 Hz。

  外部 ADC 的電壓（ltc_*.csv 的 ext_raw，有號整數 -32768 ~ 32767）
    電壓 (AIN1+ 減 AIN1-) = ext_raw x VREF / 32768
    VDD = 3.3 V 時 VREF = 2.048 V，1 LSB = 62.5 uV；VDD = 5 V 時 VREF = 4.096 V，1 LSB = 125 uV

  內部 ADC 的電壓（adc_*.csv）
    mV = raw x 3300 / 4096（假設參考電壓 3.3 V，取整數）

  SPI 觸發點（ltc trig T，T 是 tick，-40 ~ 20，負的是在 CNV 下降之前）
    CNV 下降到第一個 SCK 的時間 約等於 146 ns + T x 6.67 ns（146 ns 是板子上量到的 DMA 和 SPI 啟動延遲）
    T = -15 -> 約 46 ns
    一筆取樣要放得進一個週期：26.7 ns（CNV 高電位）+ 上面那段時間 + 340 ns（17 個 SCK，50 MHz）+ 20 ns <= 1 / 取樣率

注意
- 同一個 COM 埠一次只能被一個程式開啟，先關掉 Tera Term 之類的終端機。
- 按 Ctrl+C 離開時，視窗可能詢問「要終止批次工作嗎」，按 Y 即可。建議用 quit。
- 防毒軟體若攔截，請聯絡提供者或 IT，不要自行關閉防毒。
- 板子要燒錄對應版本的韌體。

內容
  app\\      本工具（Python 原始碼）與 pyserial（BSD-3-Clause，授權見原始碼檔頭）
  python\\   python.org 官方 Python %s 免安裝版（授權見 python\\LICENSE.txt）
""" % PYTHON


def fetch(path):
    print("downloading", PYTHON_URL)
    with urllib.request.urlopen(PYTHON_URL, timeout=180) as response, open(path, "wb") as out:
        shutil.copyfileobj(response, out)


def write(path, text, encoding):
    with open(path, "w", encoding=encoding, newline="\r\n") as f:
        f.write(text)


def main():
    folder = os.path.join(DIST, NAME)
    with tempfile.TemporaryDirectory() as work:
        if len(sys.argv) > 1:
            python_zip = sys.argv[1]
        else:
            python_zip = os.path.join(work, PYTHON_ZIP)
            fetch(python_zip)
        with open(python_zip, "rb") as f:
            digest = hashlib.sha256(f.read()).hexdigest()
        if digest != PYTHON_SHA256:
            print("%s: SHA-256 is %s, expected %s. Not used." % (python_zip, digest, PYTHON_SHA256))
            return 1

        if os.path.exists(folder):
            shutil.rmtree(folder)
        app = os.path.join(folder, "app")
        os.makedirs(app)
        with zipfile.ZipFile(python_zip) as z:
            z.extractall(os.path.join(folder, "python"))

    for name in ("vcom.py", "adc_proto.py"):
        shutil.copy(os.path.join(TOOLS, name), app)
    shutil.copytree(os.path.dirname(serial.__file__), os.path.join(app, "serial"),
                    ignore=shutil.ignore_patterns("__pycache__"))
    write(os.path.join(app, "pyserial-METADATA.txt"), metadata.distribution("pyserial").read_text("METADATA"), "utf-8")
    with open(os.path.join(folder, "python", PTH), "a", encoding="ascii", newline="\r\n") as f:
        f.write("../app\n")
    write(os.path.join(folder, "vcom.bat"), BAT, "ascii")
    write(os.path.join(folder, "讀我.txt"), README, "utf-8-sig")  # the mark lets old Notepad read it

    archive = shutil.make_archive(os.path.join(DIST, NAME), "zip", DIST, NAME)
    print("built", folder)
    print("built %s (%.1f MB), pyserial %s" % (archive, os.path.getsize(archive) / 1e6, serial.__version__))
    return 0


if __name__ == "__main__":
    sys.exit(main())
