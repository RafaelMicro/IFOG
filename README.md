# LPC55S28 USB 資料擷取與控制

LPCXpresso55S28 開發板上的 bare-metal 韌體，從 NXP SDK 的 `usb_device_cdc_vcom` 範例改成。
PC 透過 USB 虛擬 COM（High Speed）下指令，可以：

- 擷取內部 ADC：每秒 1 筆，1～60 秒（`adc`）
- 擷取外部 ADC（LTC2323-16）：400 / 800 / 1200 / 1600 / 2000 kHz 可選，邊取樣邊傳，1～60 秒（`ltc`）。兩顆 ADC 各自獨立、一次只擷取一顆
- 控制外部 DAC（DAC80504）
- 控制一支 GPIO 輸出
- 開關兩路反相 PWM，頻率 1～2000 kHz 可任意設定（`pwm 123.456` 精度 1 Hz，實際一格由 6.67 ns 的 timer 決定，見下方）

目前的驗證程度見[驗證狀態](#驗證狀態與限制)，其中 **LTC2323-16 還沒有用實際晶片測過**。

## 腳位

`P17-9` 表示排針 P17 的第 9 腳。

| 功能 | 訊號 | MCU 腳 | 排針 |
|---|---|---|---|
| SPI-A（外部 ADC） | SCK | PIO1_2 | P17-9 |
| | MOSI（外部 ADC 不接） | PIO0_26 | P17-13 |
| | MISO | PIO1_3 | P17-11 |
| | SSEL1（可當 CNV） | PIO1_1 | P17-15 |
| | CNV（timer 版，與 SSEL1 二選一；**反相輸出，須經反相器**） | PIO1_27 | P17-16 |
| SPI-B（DAC） | SCK | PIO1_23 | P18-8 |
| | MOSI | PIO1_24 | P18-10 |
| | MISO | PIO1_25 | P18-6 |
| | SSEL0 | PIO1_26 | P18-18 |
| PWM1 | `pwm` 指令開關，1～2000 kHz，50 % | PIO1_10 | P18-3 |
| PWM2 | 與 PWM1 反相 | PIO1_17 | P18-19 |
| GPIO 輸出 | `gpio 1` / `gpio 0` | PIO1_28 | P17-18 |
| 電壓輸入（內部 ADC） | **0～3.3 V，不可超過** | PIO0_23 | P19-4 |

- PWM 開機後是關閉的，兩腳都是低電位（不是一高一低）。
- GPIO 輸出和 PWM 腳在 reset 期間韌體沒有驅動。需要確定的安全狀態時，請外加電阻。
- 接外部晶片前，請看[接線表](docs/wiring-ltc2323-dac80504.md)。**LTC2323-16 的數位腳是 2.5 V，必須做電平轉換。**
- 腳位設定寫在 `board_io.c`，不在 Config Tools 產生的 `bm/pin_mux.c`。

## 快速開始

### 需要的東西

- MCUXpresso SDK（開發時用 26.6.1）、Arm GNU Toolchain（14.2）、CMake、Ninja
- LinkServer（燒錄）
- Python 3 與 pyserial（`pip install pyserial`；開發時用 3.12 / 3.5）

### 編譯

在專案資料夾執行：

```
cmake --preset debug
cmake --build --preset debug
```

- 工具鏈和 SDK 的路徑寫在 `CMakePresets.json` 的隱藏 preset `mcux-env`（2026-12-23 起；以前在 `mcux_include.json`）。
  它給三樣東西：`SdkRootDirPath`（SDK，現在是兩層的 `.../mcuxpresso/mcuxsdk/mcuxsdk`）、`ARMGCC_DIR`（工具鏈資料夾）、PATH 最前面的 MCUXpresso Python 環境（`.mcux-venv-3.12/Scripts`，沒有它會 `No module named 'pykwalify'`）。
  **路徑從 Windows 使用者資料夾（`%USERPROFILE%`）算起：SDK 在 `mcuxpresso\mcuxsdk`，工具在 `.mcuxpressotools`。裝在別處，或工具版本不同（資料夾名稱會不一樣）時要改。** 少了任何一樣，Configure 的第一個錯誤是 `include could not find requested file: /cmake/extension/mcux.cmake`，後面一大串「No CMAKE_..._COMPILER」都是連鎖反應。
- VS Code 的 Task「CMake: configure」只執行 `cmake --preset debug`，不會用 `.vscode/settings.json` 裡的 `cmake.configureArgs`，所以這些一定要在 preset 裡。
- 改了 `prj.conf` 或 `CMakeLists.txt`，要重跑第一行。
- 只測過 `debug`，沒有測過 `release`。

### 燒錄

接上開發板的除錯 USB 埠（`LinkServer` 不在 PATH 時，請打它安裝資料夾的完整路徑）：

```
LinkServer flash LPC55S28 load debug/dev_cdc_vcom_bm.elf
```

### 使用

1. 另一條 USB 線接開發板的 High Speed USB 埠，PC 會多一個虛擬 COM（USB ID `1FC9:0094`）。
2. 執行：

```
python tools/vcom.py            (自動找板子)
python tools/vcom.py COM7       (指定埠號)
```

   沒指定埠號時，用 USB ID 找到唯一的板子就直接連；找不到或有多塊時，會列出序列埠讓你打編號選（Enter 重新搜尋，`q` 離開）。

3. 輸入指令，例如 `ltc rate 800`（設外部 ADC 取樣率）、`ltc 5`（外部 ADC 取 5 秒）、`adc 5`（內部 ADC 取 5 秒）。CSV 檔存在目前的資料夾（免安裝版的 `vcom.bat` 則固定存在它旁邊）。

同一個 COM 埠一次只能被一個程式開啟，用工具前先關掉 Tera Term 之類的終端機。

## USB 指令

指令要整行完全相符（小寫、單一空格），以 CR 或 LF 結束。

| 指令 | 作用 | 回應 |
|---|---|---|
| `gpio 1` / `gpio 0` | GPIO 輸出高 / 低 | `OK` |
| `pwm K` | PWM 以 K kHz 輸出，K = 1～2000，可帶最多 3 位小數（`pwm 100`、`pwm 400`、`pwm 123.456`） | **實際設定的結果**（同下一列），例如打 `pwm 401` 回 `pwm: 401069.519 Hz = 374 ticks of 6.67 ns; …` |
| `pwm 0` | PWM 關閉，兩腳低電位 | `pwm: off` |
| `pwm` | 讀目前實際的頻率、週期 tick 數，以及差一個 tick 的上下相鄰頻率（就是這個頻率下的最小一格） | `pwm: 100000.000 Hz = 1500 ticks of 6.67 ns; one tick shorter 100066.711 Hz, longer 99933.378 Hz`；關閉時 `pwm: off` |
| `adc` | 內部 ADC，每秒 1 筆，取 2 秒 | 二進位資料串流（用工具接收） |
| `adc N` | 內部 ADC，取 N 秒（N 筆），N = 1～60 | 同上 |
| `ltc` | 外部 ADC（LTC2323-16），以目前的取樣率取 2 秒 | 同上 |
| `ltc N` | 外部 ADC 取 N 秒，N = 1～60 | 同上 |
| `ltc rate K` | 設定外部 ADC 取樣率 K kHz，K = 400、800、1200、1600、2000；開機是 400 | 實際設定的結果，例如 `ltc: rate 800 kHz (797872 Hz)` |
| `ltc rate` | 讀取樣率 | `ltc: rate 800 kHz (797872 Hz)` |
| `ltc trig T` | SPI 觸發點：從 CNV 下降算起 T 個 timer tick（6.67 ns），T = -40～20，負的是在 CNV 下降之前；開機是 -15 | `OK` |
| `ltc trig` | 讀觸發點和估計的「CNV 下降到第一個 SCK」時間 | `ltc: trig -15 ticks (SCK about 46 ns after CNV falls)` |
| `adc clear` | 清除；擷取中（`adc` 或 `ltc`）則提早結束，已取樣的資料照樣送出 | `OK` |
| `dac id` | 檢查 DAC | `dac: DAC80504 id=0x....` |
| `dac C MV` | 通道 C（0～3）輸出 MV mV（0～2499） | `OK` |
| `dac C` | 讀回通道 C 的設定值 | `dac0: 1250 mV` |
| `dac reg 0xA` | 讀暫存器 | `reg 0x8 = 0x8000` |
| `dac reg 0xA 0xVVVV` | 寫暫存器 | `OK` |

- 擷取以外的時間，收到的任何字元都會原樣回送（echo），指令回應接在後面。
- 擷取中只處理 `adc clear`，其他輸入不回送也不執行。要在擷取時有 PWM，請先下 `pwm` 指令再 `adc`。
- `pwm` 後面不是上面三種寫法時（含 `pwm ` 後面沒東西、小數超過 3 位、前導零、負號、1 kHz 以下或 2000 kHz 以上），回 `pwm: use pwm <1..2000 kHz, up to 3 decimals> | pwm 0 | pwm`，PWM 維持原狀。
- **最小一格：** 週期是 150 MHz timer 的整數個 tick，一個 tick = 6.67 ns，是週期和邊緣位置的最小刻度，頻率不是等間距的：一格約為 f² / 150 MHz，1 kHz 約 0.0067 Hz、10 kHz 約 0.67 Hz、100 kHz 約 67 Hz（週期 1500 → 1499 tick 是 100.000 → 100.067 kHz）、400 kHz 約 1.07 kHz、1 MHz 約 6.7 kHz、2 MHz 約 27 kHz。`pwm K` 會取最接近的週期，所以實際頻率可能和輸入差到半格；用 `pwm` 讀回實際值。
- 範圍 1～2000 kHz：下限是因為停止時會關著中斷等最多 1.5 個週期（1 kHz 是 1.5 ms）；上限是因為停止時把腳從 timer 切回 GPIO 的寫入約 100 ns，超過約 2 MHz 就可能切到脈波。要改範圍：`board_io.h` 的 `BOARD_IO_PWM_MIN_HZ` / `BOARD_IO_PWM_MAX_HZ` 和 `app_cmd.c`、`virtual_com.c` 的說明字串。
- 兩路固定各 50 %，沒有死區；週期是奇數個 tick 時 PWM2 比 PWM1 少一個 tick。腳位是標準 slew rate，高頻的波形（邊緣、振幅）沒有量過。
- PWM 啟動時 PWM1 先出脈波（PWM2 保持低），之後兩路交替；停止時以 PWM2 的脈波結束後兩腳停在低。脈波不會被截短。
- 運轉中再下 `pwm K`（頻率沒變也一樣）會先照上面停止再重新啟動，中間兩腳短暫為低。被拒絕的 `pwm` 指令不會停止運轉中的 PWM。
- 一輪擷取結束後要先 `adc clear` 才能再 `adc` 或 `ltc`，否則回 `adc: buffer full, send adc clear`。`vcom.py` 會自動做。
  `ltc rate` 也要在沒有擷取的時候下，否則同樣回這句。
- 取樣率由 150 MHz 的 timer 除以整數得到，所以 800 kHz 和 1600 kHz 實際是 797872 Hz 和 1595745 Hz（差 0.27 %），
  其他三個剛好。串流標頭、`ltc rate` 的回應和 CSV 檔名裡的是實際值。
- `ltc rate` 後面不是這五個值時，回 `ltc: use ltc [1..60] | ltc rate [400|800|1200|1600|2000]`；
  SPI-A 時脈太慢，一個週期放不下 16 個 SCK 時回 `ltc: rate too high for the SPI-A clock`。
- 外部 ADC 的 SPI-A 時脈固定 50 MHz（`board_io.h` 的 `BOARD_IO_SPIA_BAUD_HZ`），CNV 高電位 26.7 ns（`adc_stream.c` 的 `CNV_PULSE_TICKS`）。
  兩者都還沒有用實際晶片驗證，見[接線表](docs/wiring-ltc2323-dac80504.md)的 SPI 設定。
- DAC 寫入的 `OK` 只代表資料送出了，晶片不會回確認。要確認請讀回，輸出電壓以電表為準。
- DAC 讀取沒有得到正確回應時回 `dac: no response`（晶片沒接、沒電或接錯）。
- 不允許開啟 DAC 的 CRC 模式。
- 每個 DAC frame 的收發 byte 會印在 debug UART。

## PC 端工具

| 工具 | 用法 | 說明 |
|---|---|---|
| `tools/vcom.py` | `python tools/vcom.py [COM埠]` | 互動式：打指令、自動存檔。`quit` 或 Ctrl+C 離開 |
| `tools/adc_capture.py` | `python tools/adc_capture.py COM7 out.csv [ltc\|adc]` | 只擷取一次 2 秒（預設 `ltc`） |
| `tools/adc_proto.py` | 不直接執行 | 串流格式的解析，其他工具共用 |

韌體和 `tools/` 要一起更新，資料格式不相容舊版。

### 給沒裝 Python 的電腦

```
python tools/build_portable.py            (需要網路和 pip install pyserial)
```

產生 `tools/dist/vcom-portable.zip`：python.org 官方免安裝版 Python 3.13.17（下載後核對 SHA-256，和 python.org 公布的值相同）、pyserial、`vcom.py`、`vcom.bat` 和給使用者看的 `讀我.txt`。對方解壓後雙擊 `vcom.bat`，CSV 存在 `vcom.bat` 旁邊。沒有自己編譯或打包任何執行檔。
改了 `tools/` 的程式要重新產生。給別人前建議仍讓 IT 知道。

### 打包成單一執行檔（目前不能用）

```
python tools/build_exe.py       (需要 pip install pyinstaller pyserial)
```

產生 `tools/dist/vcom.exe`（64 位元 Windows 單一檔案，對方不用裝 Python）。雙擊執行時 CSV 存在 exe 旁邊，發生錯誤時視窗會等你按 Enter。

**目前這個 exe 沒有驗證過：** 2026-12-05 在開發用電腦上，打包完立刻被 Trend Micro Apex One 隔離。要使用或散布前，請先請 IT 確認是否為誤判並處理（放行或簽章）。

### 公式

板子的 timer 是 150 MHz，一個 tick = 1 / 150 MHz = 6.67 ns。週期只能是整數個 tick，所以頻率不能每個值都調到。`讀我.txt`（免安裝版）有同樣的內容。

| 項目 | 公式 |
|---|---|
| PWM 週期 tick 數 `N`（`pwm K`，頻率 `f` = K x 1000 Hz） | `N = round(150000000 / f)` |
| PWM 實際頻率 | `150000000 / N` |
| PWM 最小一格（相鄰兩個週期的頻率差） | `150000000 / (N x (N - 1))`，約 `f² / 150000000` |
| PWM1 / PWM2 高電位 tick 數 | PWM1 = `ceil(N / 2)`，PWM2 = `floor(N / 2)`；PWM1 的 duty = `ceil(N / 2) / N` |
| 外部 ADC 週期 tick 數（`ltc rate K`） | `N = round(150000000 / (K x 1000))` |
| 外部 ADC 實際取樣率 | `150000000 / N`；`ltc N` 秒的筆數 = 實際取樣率 x N |
| `ltc_*.csv` 第 index 筆的時間 | `index / 實際取樣率`（秒） |
| `ext_raw` 換成電壓（AIN1+ 減 AIN1-） | `ext_raw x VREF / 32768`；VDD 3.3 V：VREF 2.048 V（1 LSB 62.5 µV），VDD 5 V：VREF 4.096 V（125 µV） |
| 內部 ADC 換成 mV（`adc_*.csv`） | `raw x 3300 / 4096`（假設 3.3 V 參考） |
| CNV 下降到第一個 SCK 的時間（`ltc trig T`） | 約 `146 ns + T x 6.67 ns`（146 ns 是板子上量到的 DMA 和 SPI 啟動延遲）；T = -15 約 46 ns |
| 一筆外部 ADC 取樣需要的時間 | `26.7 ns（CNV） + 上一列 + 340 ns（17 個 SCK） + 20 ns`，要不大於 `1 / 取樣率` |

例子：

| 指令 | `N` | 實際頻率 | 高 / 低（tick） |
|---|---|---|---|
| `pwm 100` | 1500 | 100000.000 Hz | 750 / 750（50.00 %） |
| `pwm 400` | 375 | 400000.000 Hz | 188 / 187（PWM1 50.13 %） |
| `pwm 401` | 374 | 401069.519 Hz | 187 / 187（50.00 %） |
| `pwm 402` | 373 | 402144.772 Hz | 187 / 186（PWM1 50.13 %） |
| `pwm 123.456` | 1215 | 123456.790 Hz | 608 / 607 |
| `ltc rate 800` | 188 | 797872 Hz | |
| `ltc rate 1600` | 94 | 1595745 Hz | |

頻率和 `N` 是板子回報的值；PWM 高電位 tick 數是由 SCT 的設定推算的，還沒有用儀器量過。用邏輯分析儀量 duty 時，取樣率要遠高於 150 MHz：取樣點和 6.67 ns 的邊緣對不齊，量到的 duty 會在約 ±0.1 % 之間跳動（例如 200 MHz 取樣量 401 / 402 kHz，是用計算模擬的結果，不是實測）。

### CSV 格式

兩種擷取存成不同的檔：`adc_<日期時間>.csv`（內部 ADC）和 `ltc_<日期時間>_<實際取樣率>kHz.csv`（外部 ADC）。

```
adc_*.csv                    ltc_*.csv
index,raw,mV                 index,ext_raw
0,2265,1824                  0,-1
```

| 欄位 | 內容 |
|---|---|
| `index` | 取樣序號。時間：`adc` = index 秒；`ltc` = index / 取樣率（取樣率在檔名裡） |
| `raw` | 內部 ADC，0～4095 |
| `mV` | `raw` 換算的電壓，假設參考電壓 3.3 V |
| `ext_raw` | 外部 ADC，-32768～32767。電壓換算見[接線表](docs/wiring-ltc2323-dac80504.md#ext_raw-換算成電壓) |

- 沒接外部 ADC 時，`ext_raw` 沒有意義（通常是 -1）。
- `ltc` 的檔案大小約每百萬筆 8 MB：400 kHz 60 秒約 0.2 GB，2000 kHz 60 秒有 1.2 億筆，約 1 GB（寫檔要幾分鐘）。
  超過 1048575 筆（400 kHz 約 2.6 秒）的擷取，Excel 開不完全部列。
- PC 停頓超過緩衝時間，板子緩衝會滿，擷取提早結束，檔名加上 `_incomplete`。緩衝約 36 K 筆：400 kHz 約 91 ms，2000 kHz 約 18 ms。
- USB 要送每筆 2 位元組：2000 kHz 是 4 MB/s，60 秒實測沒有 overrun。

## 開機訊息

debug UART（除錯 USB 埠的虛擬 COM，115200 8N1）。沒接任何外部晶片時：

```
dac: tx 04 01 0f rx ff ff ff
USB device CDC virtual com demo
```

- 第一行是開機時設定 DAC 輸出範圍所送的 frame（沒接 DAC 時收到 `ff ff ff`）。
- **開機不做自我測試**，這些訊息不代表硬體正常。要檢查 DAC 用 `dac id`；內部 ADC 用 `adc` 擷取來看，SPI-A 和外部 ADC 用 `ltc`。
- 出現 `board_io init failed` 代表板子週邊初始化失敗。

## 測試

| 指令 | 需要 | 注意 |
|---|---|---|
| `python tools/test_vcom.py` | 不需要板子 | |
| `python tools/test_vcom.py COM7` | 板子，**不接 DAC** | 會把 OUT0 設成 1.25 V；會切換 GPIO 輸出（P17-18） |
| `python tools/test_vcom.py COM7 tools/dist/vcom-portable/vcom.bat` | 板子，**不接 DAC** | 用免安裝資料夾版跑接板子的測試（也可指定 `vcom.exe`）；對輸出的影響同上一列 |
| `python tools/test_cmd.py COM7` | 板子，**不接 DAC** | 會改 DAC 輸出（OUT2 到滿刻度）；會切換 GPIO 輸出（P17-18）和 PWM（結束時關閉）；PWM 的部分就是下一列 |
| `python tools/test_pwm.py COM7` | 板子 | 只動兩支 PWM 腳，接著 DAC 也可以跑：設定、讀回實際頻率、被拒絕的指令、結束時關閉 |
| `python tools/test_stream.py COM7` | 板子 | `ltc` 擷取各種情況，最後測內部 ADC（`adc 3`、約 6 秒）。完整版會在擷取中送 `dac 0 100`（應被忽略）；接著 DAC 時請加 `--full-only` |
| `python tools/test_stream.py COM7 --loopback` | P17-13 接 P17-11，不接外部 ADC | 檢查 SPI 的資料路徑 |
| `python tools/test_stream.py COM7 --pattern` | `adc_stream.c` 的 `ADC_STREAM_TEST_PATTERN` 改 1 重新編譯 | 用流水號檢查 USB 有沒有掉資料。**測完要改回 0，重新編譯並燒錄** |

`--rate KHZ` 指定外部 ADC 取樣率（400、800、1200、1600、2000，預設 400），`--seconds S` 指定擷取長度，`--rounds N` 重複 N 次。
loopback 測試**無法**驗證 SPI mode 是否符合外部晶片。用 `--pattern --rate 2000` 可以測 USB 有沒有掉資料。

## 驗證狀態與限制

截至 2026-12-05。

**2026-12-23，PWM 改成任意頻率（已上板子；這塊板子沒有接 DAC 和 LTC2323-16）。`pwm K` 和 `ltc rate K` 設定後直接回應實際結果（不再回 `OK`）；`ltc trig T` 仍回 `OK`：** `pwm K`（1～2000 kHz，3 位小數）、`pwm`（讀回）、`tools/test_pwm.py`。
`test_pwm.py` 全過（設定、讀回、被拒絕的指令、關閉），`test_stream.py` 400 / 1600 / 2000 kHz 全過，`test_vcom.py COM埠` 全過。解析器另外用 gcc 在電腦上對 32 個輸入測過。
**沒量過的：** 腳位上的實際輸出頻率、啟動與停止的脈波、1 kHz 與 2 MHz 兩端（讀回值只證明指令與韌體算的 tick 數一致，用除錯器讀 SCT0 暫存器的驗證沒成功：gdb 連不上這版 LinkServer）。`test_cmd.py` 在這塊板子上沒跑。

**2026-12-09，LTC2323-16 與 DAC80504 都接上後：**
- LTC2323-16 的 SDO 到 MCU 約晚一個 SCK 週期（用 LA 看 CLKOUT 比 SCK 晚約一個週期），mode 3 取 16 個 clock 會讀到 B15、B15、B14…B1，少了 B0。
  現在每個取樣送 **17 個 clock**（`adc_stream.c` 的 `EXT_LEAD_BITS` = 1，設 0 回到 16 個）：先 1 個 clock 的 word，再 16 bit 的 word，後者就是 B15..B0。
  實測 AIN 接近 0 V，400 / 1200 / 2000 kHz 都讀到穩定的 ext_raw 約 -562（±14），`test_stream.py` 400 與 2000 kHz 全過。
  **還沒用已知電壓驗證過沒有 shift**（需要 DAC 輸出接 AIN1+ 掃幾個電壓看比例）。
- 這次發現 RXIGNORE（不存接收資料）在這個設定下沒有作用，所以第一個 word 的接收值仍會進 RX FIFO，由 ISR 把每個取樣的資料挑出來（每塊現在 512 個取樣）。
- `test_cmd.py` 的「no chip」案例在接了 DAC 後會失敗（預期的），而且它會寫 DAC 輸出：2026-12-09 跑過一次，我已把 OUT0～2 設回 0 mV。

**2026-12-09 較早，2026-12-08 的改動上板子（沒接外部 ADC 晶片）：**
- 通過：`test_cmd.py`、`test_vcom.py COM埠`、`test_stream.py --rate 400 / 800 / 1200 / 1600 / 2000`（完整版，含最後的內部 ADC `adc 3`）；
  當時 2000 kHz 擷取 60 秒（1.2 億筆）無 overrun（2000 kHz 曾暫時移除，同日加回）。內部 ADC `adc 3` 讀到約 2316～2329，2.00 秒。
- 沒接外部 ADC 時 `ext_raw` 全是 -1（MISO 上拉）：**SPI 時序、50 MHz、CNV 寬度、SDO 往返延遲都還沒有用真的晶片驗證。**
- 上板子才發現並修掉的兩個問題：內部 ADC 的 CTIMER1 用了會開啟 NVIC 的設定，造成韌體卡死；2 MHz 時第一週期檢查的迴圈一圈約 33 個 tick，
  計數器會跨週期而誤判（`ltc: not ready`）。
- `test_stream.py` 的 host stall 案例在這台 PC 上常常被 USB 驅動吃掉（沒有 overrun、資料也沒掉），所以改成兩種結果都算過，只要沒有無聲的缺口。

下面「在板子上確認過」是 2026-12-05 舊版韌體的結果。

**在板子上確認過：**

- USB 列舉、echo、指令
- 400 kHz 串流最長 60 秒沒有掉資料（外部 ADC 欄位用 loopback 檢查；測試的 PC 沒有額外負載）
- 內部 ADC：P19-4 輸入 1.8 V，讀到約 1815～1826 mV
- DAC80504 讀 ID 成功（`0x0417`）。之後晶片已移除
- PWM：用儀器看過，OK（2026-12-05，指令開關、啟動與停止修正後的韌體）
- `pwm` 指令：用暫時的量測版韌體（未收進專案）讀回兩支腳的電位確認開機後為低、100 / 400 kHz 反相 50 %、`pwm 0` 後為低，以及啟動、停止、切換時的脈波順序與寬度（取樣間隔 67 ns）
- GPIO 輸出：低電位量過，`gpio 1` 看過有動作
- PC 工具：腳本版和免安裝版都接板子測過（開發用電腦）

**還沒確認：**

- LTC2323-16 的全部行為：50 MHz 經電平轉換的資料（往返延遲預算只有 6 ns，很可能不行）、SPI mode、CNV 高電位寬度（26.7 ns 對規定的 25 ns）、
  CNV 抖動、2 MHz 時 CNV 下降到最後一個 SCK 的時序
- 內部 ADC 每秒 1 筆的時間準確度與數值（只看過 `adc 3` 的 3 筆）
- 內部 ADC 是 `adc` 在主迴圈輪詢取樣，USB 忙的時候可能晚一點，每筆的時間點不是精確的 1 s
- DAC80504 的寫入與實際輸出電壓
- 拔電重開後的第一次擷取
- 免安裝版在別台電腦上（含那台的防毒、解壓前的安全性警告）、實際從檔案總管雙擊
- 沒有板子或有兩塊板子時的序列埠清單（只有離線測試）
- 內部 ADC 的 0 V 與已知頻率訊號、另一台 PC、擷取中拔 USB

**已知限制：**

- 每次擷取第一列的 `ext_raw` 不可靠（距前一次轉換超過 LTC2323-16 規定的 1 ms）。
- 3.3 V 參考電壓是假設值，`mV` 欄位的準確度取決於它。
- USB ID `1FC9:0094` 是 NXP 範例用的，其他 NXP 範例板也會符合；正式產品要換掉。

## 檔案

| 路徑 | 內容 |
|---|---|
| `virtual_com.c` | 主程式、USB、指令執行 |
| `app_cmd.c` | 指令解析 |
| `board_io.c` | 腳位、PWM（SCT0，週期以 tick 計）、SPI、ADC、GPIO |
| `adc_stream.c` | 擷取串流：內部 ADC（CTIMER1，每秒 1 筆）、外部 LTC2323-16（CTIMER0 + SPI DMA，400～2000 kHz） |
| `dac80504.c` | DAC 讀寫 |
| `usb_device_descriptor.c` | USB 描述元 |
| `bm/` | SDK 的硬體初始化 |
| `tools/` | PC 端工具與測試（`build_portable.py` 產生免安裝版，`build_exe.py` 打包執行檔） |
| `docs/wiring-ltc2323-dac80504.md` | 外部晶片接線、第一次量測步驟 |

資料表：`232316fc.pdf`（LTC2323-16）、`dac80504.pdf`、`UM11126.pdf`（LPC55S2x 使用手冊）。這些是原廠文件，沒有放進 git，請到 ADI、TI、NXP 網站下載。
