# ymgui-h743 — A phone-style prototype running YMGUI on STM32H743VIT6

> This is the English translation. The primary (Chinese) version is [`README.md`](README.md).

Porting the domestic GUI library [YMGUI](https://github.com/Yao-Mi/YMGUI) to an STM32H743VIT6 system board, running its built-in Chinese phone Shell (`project_Demo/phone_shell`): a 320×480 parallel-interface display + capacitive touch + 16 MB QSPI Flash + an external **ES8311 audio codec** + an external **ESP32 network/Bluetooth coprocessor**, bare-metal (no RTOS), built with CMake + GCC. Display, touch, TF card, QSPI and audio have been verified on real hardware; the ESP32 link is not currently functional (see "Known limitations").

Project details are in [`docs/`](docs/) (pin-header map [`docs/HEADER_PINOUT.md`](docs/HEADER_PINOUT.md), hardware drawings [`docs/hw_ref/`](docs/hw_ref/)); the development narrative is in [`docs/DEVELOPMENT_LOG.md`](docs/DEVELOPMENT_LOG.md).

---

## Hardware target board

| Part | Model / Parameters | Connection |
| --- | --- | --- |
| MCU | **STM32H743VIT6**, Cortex-M7 @ 400 MHz, 2 MB Flash / 1 MB SRAM | — |
| Display | **320×480 ST7796**, RGB565 | 8080 parallel bus via FMC (NE1, A19 as RS) |
| Touchscreen | **GT9xxx** capacitive touch | I²C (**PB11=SCL / PB14=SDA / PB12=RST / PB13=INT**, per actual measurement, not vendor docs) |
| External Flash | **W25Q128**, 16 MB | QSPI, memory-mapped XIP @ `0x9000_0000` |
| TF card slot | Micro SD (no card-detect pin) | SDMMC1 4-bit: D0–D3 = PC8–PC11, CLK = PC12, CMD = PD2 |
| VBAT | BAT54C switches VCC3.3 / VBAT_IN (no backup battery ⇒ RTC resets on power loss) | — |

> The authoritative hardware source is the local vendor package `E:\BaiduNetdiskDownload\慧勤智远 STM32H743VIT6 V1.2小系统板\` (pins/components are governed by `2. 原理图\STM32H743VIT6 V1.2_SCH.pdf`; that path is local to the author's machine).

---

## External module wiring

**ES8311 audio codec** (I²S slave, STM32 provides the clock; control over I²C, 7-bit address **0x18**)

| STM32 | Alternate | To module | Notes |
| --- | --- | --- | --- |
| PB6 / PB7 | I2C1 (AF4, open-drain) | SCL / SDA | I²C control (no external pull-up on board, relies on MCU internal ~40 kΩ; see "Known limitations") |
| PC6 | I2S2_MCK | MCLK | master clock |
| PD3 / PB9 | I2S2_CK / I2S2_WS | BCLK / LRCK | ⚠ **PB9 is shared with UART4_TX**: used as LRCK while audio is active, returned to UART4 when idle |
| PB15 / PC2 | I2S2_SDO / I2S2_SDI | DIN / DOUT | playback PB15→DIN; recording DOUT→PC2 |
| 5V / GND | — | VCC / GND | module uses external 5V; a speaker must be connected |

**ESP32 network / Bluetooth coprocessor** (STM32 itself has no wireless; WiFi/BT live on the ESP32)

- **UART4 control/uplink** (921600 8N1, no flow control): `PB9=TX→GPIO22` / `PB8=RX←GPIO1`
- **SPI1 bulk data** (STM32 master / ESP32 slave): `PA5=SCK` / `PA7=MOSI` / `PB4=MISO` / `PC5=CS(software)` / `PC0=READY←GPIO21`

The full pin-header map is in [`docs/HEADER_PINOUT.md`](docs/HEADER_PINOUT.md).

---

## Software composition

Bare-metal main loop (no RTOS): a self-built board layer (startup / two-tier heap / fault snapshot) + STM32H7 HAL/LL + FatFs + the YMGUI library + `phone_shell` (desktop / launcher / status bar / 16 apps / Chinese IME). Read-only large resources (GB2312 font 982 KB, phrase dictionary ~1.3 MB, etc.) reside in QSPI and are accessed in-place via memory mapping (XIP), with zero RAM footprint; the phrase dictionary must first be provisioned with `tools/qspi_provision.py`, otherwise the IME automatically falls back to single-character candidates.

---

## Build & flash

Dependencies: `arm-none-eabi-gcc 14.3.rel1`, `Ninja`, `CMake ≥ 3.20`, `probe-rs`, `pyserial`.

```bash
cd <repo>
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/arm-none-eabi.cmake
cmake --build build --target ymgui-bin          # produce bin / hex and print sizes

P="--probe 0416:5021:0123456789AB --chip STM32H743VITx"
probe-rs download $P build/ymgui-h743.elf
probe-rs reset    $P                            # ⚠ must reset after download, or the core stays halted
```

> The build directory must be named `build` (the linker map path is hardcoded); flashing goes over SWD (FireDAP), not via COM3.

---

## Firmware capabilities

- **Desktop Shell**: three desktop pages (swipeable launcher), recent tasks, quick pull-down panel (control center), status bar, a 3×2 folder grid on the File Manager root page, settings page (with scrolling container + scrollbar, added in this project).
- **16 apps**: Tasks · Music · Gallery · Settings · Clock · Weather · Notes · Calculator · Phone · SMS · Contacts · Recorder · Files · Gyroscope · Camera · Browser.
- **Chinese IME**: pinyin → candidates → commit (7291 single chars + 47280 phrases; the phrase dictionary resides in external Flash with a zero-RAM index, but **must be provisioned first**, otherwise it falls back to single-character candidates).
- **Time / Weather**: designed to fetch NTP time + weather via ESP32 (UART4) for the status bar and Weather app; the ESP32 firmware is currently not ready, so real values are unavailable (see "Known limitations").
- **Bluetooth file receive**: designed path is phone SPP → ESP32 → SPI1 → board TF card → gallery (the File Manager "Bluetooth receive" category has a progress bar); currently blocked by the ESP32 state.
- **Music / Recorder**: via ES8311 (I2S2 TX DMA playback / I2S2 master-receive recording).
- **Image gallery**: TF-card BMP/JPEG → RGB565 → written to W25Q128 → XIP zero-RAM display; photo scaling uses bilinear interpolation.

---

## Host self-test and UI comparison

`host_check/` provides a hardware-free host test: the same `phone_shell` sources are compiled into `phone_host.exe`, with stubs replacing the screen, touch and board-level interfaces.

```bash
bash host_check/build_host.sh                  # build the host program
host_check/build/phone_host.exe --selftest     # 203 UI assertions (currently 0 failures)
bash host_check/run_host_ui.sh                 # run home/pages/interact scripts, export 13 320×480 raw565 frames
```

The exported raw565 frames use the same format as the board's full-frame mirror, so they can be compared byte-for-byte with real-board captures. See section 10 of `docs/upstream/README.md`.

---

## Directory structure

```
src/          Firmware source (bare-metal); linker/ link scripts (DTCM/SRAM1/SRAM2/AXI partitions)
third_party/  Third-party libraries (YMGUI / FatFs / fonts / phone_shell)
tools/        Host-side Python diagnostics/acceptance scripts (SWD read/write, no recompile or reset needed)
host_check/   Host build stubs, --selftest, three UI comparison scripts and raw565 export
docs/         Design / pin-map / acceptance docs (HEADER_PINOUT.md, hw_ref/, etc.)
ci/           Firmware reference hashes + byte-by-byte comparison gate
build/        Build artifacts (must be named build, gitignored)
```

---

## Known limitations

- **ESP32 link currently unavailable**: the on-board ESP32 firmware is still in a crash loop (ESP-IDF v6.0.3 is incompatible with the ESP32 LX6). Live reads show `g_cmd_tx=0`, `g_uart_rx_bytes=0`, `g_net_rd_pkts=0`. WiFi/BT toggles, NTP time, weather and Bluetooth file receive therefore return no real values; options are ESP-IDF v5.4 or a hardware change.
- **Phrase dictionary must be provisioned**: `phrases_xip.bin` is not in the repository; without running `tools/qspi_provision.py`, the IME falls back to single-character candidates.
- **No external I2C pull-ups**: the board relies only on the MCU's internal ~40 kΩ, so ES8311 control writes can be lost naturally; the firmware has retries and bus recovery, but the real fix is external 4.7 kΩ pull-ups.
- Gallery JPEG only supports ≤320×320 (hardware JPEG has no scaling ⇒ oversized images are rejected; large images must be pre-scaled on the card).
- Playback rate is suspected to be ~1.17× fast; not yet investigated.
