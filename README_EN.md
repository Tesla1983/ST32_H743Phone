# ymgui-h743 — A phone-style prototype running YMGUI on STM32H743VIT6

> This is the English translation. The primary (Chinese) version is [`README.md`](README.md).

Porting the domestic GUI library [YMGUI](https://github.com/Yao-Mi/YMGUI) to an STM32H743VIT6 system board, running its built-in Chinese phone Shell (`project_Demo/phone_shell`): a 320×480 parallel-interface display + capacitive touch + 16 MB QSPI Flash + an external **ES8311 audio codec** + an external **ESP32 network/Bluetooth coprocessor**, bare-metal (no RTOS), built with CMake + GCC. Main functions have been verified on real hardware.

Project details are in [`docs/`](docs/) (pin-header map [`docs/HEADER_PINOUT.md`](docs/HEADER_PINOUT.md), hardware drawings [`docs/hw_ref/`](docs/hw_ref/), improvement backlog [`docs/IMPROVEMENT_BACKLOG.md`](docs/IMPROVEMENT_BACKLOG.md), ESP32 link protocol [`docs/ESP32_LINK_PROTOCOL.md`](docs/ESP32_LINK_PROTOCOL.md)); the development narrative is in [`docs/DEVELOPMENT_LOG.md`](docs/DEVELOPMENT_LOG.md).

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

> The hardware reference is the vendor package "慧勤智远 STM32H743VIT6 V1.2 小系统板" (the schematic PDF is not redistributed with this repository; wiring conclusions in this repo follow the measured tables above and [`docs/HEADER_PINOUT.md`](docs/HEADER_PINOUT.md)).

---

## External module wiring

**ES8311 audio codec** (I²S slave, STM32 provides the clock; control over I²C, 7-bit address **0x18**)

| STM32 | Alternate | To module | Notes |
| --- | --- | --- | --- |
| PB6 / PB7 | I2C1 (AF4, open-drain) | SCL / SDA | I²C control |
| PC6 | I2S2_MCK | MCLK | master clock |
| PD3 / PB9 | I2S2_CK / I2S2_WS | BCLK / LRCK | PB9 is dedicated to LRCK (the ESP32 UART moved to UART8, no sharing) |
| PB15 / PC2 | I2S2_SDO / I2S2_SDI | DIN / DOUT | playback PB15→DIN; recording DOUT→PC2 |
| 5V / GND | — | VCC / GND | module uses external 5V; a speaker must be connected |

**ESP32 network / Bluetooth coprocessor** (STM32 itself has no wireless; WiFi/BT live on the ESP32)

| STM32 | Alternate | To ESP32 | Notes |
| --- | --- | --- | --- |
| PE1 / PE0 | UART8_TX / UART8_RX | GPIO22 / GPIO1 (labeled TX/TX0, U0TXD) | Control/uplink (fallback channel), 921600 8N1, no flow control; moved from PB9/PB8 on 2026-12-17 (PB9 now dedicated to ES8311 LRCK) |
| PA5 / PA7 / PB4 | SPI1_SCK / SPI1_MOSI / SPI1_MISO | GPIO18 / GPIO23 / GPIO19 | Bulk data, STM32 master / ESP32 slave (SCK / MOSI / MISO) |
| PC5 | GPIO (software CS) | GPIO4 | Chip select (CS), software-controlled |
| PC0 | GPIO (input) | GPIO21 (READY) | ESP32 ready indicator |
| GND | — | GND | module powered at 3.3V, common ground with STM32 |

The full pin-header map is in [`docs/HEADER_PINOUT.md`](docs/HEADER_PINOUT.md).

The ESP32-side firmware source is in this repository under [`firmware/esp32_uplink/`](firmware/esp32_uplink/) (ESP-IDF: WiFi STA / Bluetooth SPP / NTP time & weather / GeoIP city / radio switches / Bluetooth file receive); the link protocol is documented in [`docs/ESP32_LINK_PROTOCOL.md`](docs/ESP32_LINK_PROTOCOL.md).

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
- **16 apps**: Tasks · Music · Gallery · Settings · Clock · Weather · Notes · Calculator · Phone · Chat · Contacts · Recorder · Files · Gyroscope · Camera · Browser. Real hardware capability vs. UI demo is distinguished below:

| App | Kind | Data & hardware |
|---|---|---|
| Music | Real | Reads WAV files in TF card `/YMGUI/MUSIC`, plays through ES8311 / I2S2 (play, pause, seek, next) |
| Recorder | Real | Captures via ES8311 → saves WAV to the TF card; playback preview |
| Gallery | Real | TF-card BMP/JPEG/note images imported to W25Q128, displayed via XIP, bilinear scaling |
| Files | Real | TF-card directory browse / select / sort / delete; "Bluetooth receive" session relies on the ESP32 link |
| Notes | Real | Saves / reads text in TF card `/YMGUI/NOTE/*.txt` |
| Settings | Real | Brightness / theme / translucency persisted; WiFi & BT switches follow ESP32 `$RD` feedback (relies on ESP32 link) |
| Weather | Real (needs ESP32) | Multi-city weather fetched via the ESP32 link (SPI1, UART8 fallback) |
| Clock | Real | Stopwatch timing driven by the system tick |
| Calculator | Real | Local four-function arithmetic |
| Tasks | Real | Task text / checked state / added items persisted in TF card `/YMGUI/DATA/TASKS.TXT` (up to 5) |
| Contacts | Real | Add / edit / delete / search persisted in TF card `/YMGUI/DATA/CONTACTS.TXT` (up to 8, 4 defaults) |
| Phone | UI demo | Simulated dialing, no call is placed (no cellular module) |
| Chat | Real (local) | Per-peer conversation history saved in TF card `/YMGUI/DATA/CHAT_<number>.TXT`, history reloadable; **does not send SMS or use a network** |
| Gyroscope | UI demo | Simulated attitude by dragging, no sensor attached |
| Camera | UI demo | Mock viewfinder, camera not used |
| Browser | UI demo | Demo page, web pages are not loaded |
- **Chinese IME**: pinyin → candidates → commit (7291 single chars + 47280 phrases; the phrase dictionary resides in external Flash with a zero-RAM index, but **must be provisioned first**, otherwise it falls back to single-character candidates).
- **Time / Weather**: NTP time + weather fetched via the ESP32 link, shown in the status bar and the Weather app.
- **Bluetooth file receive**: phone SPP → ESP32 → SPI1 → board TF card → gallery (the File Manager "Bluetooth receive" category has a progress bar).
- **Music / Recorder**: via ES8311 (I2S2 TX DMA playback / I2S2 master-receive recording).
- **Image gallery**: TF-card BMP/JPEG → RGB565 → written to W25Q128 → XIP zero-RAM display; photo scaling uses bilinear interpolation.

---

## Host self-test and UI comparison

`host_check/` provides a hardware-free host test: the same `phone_shell` sources are compiled into `phone_host.exe`, with stubs replacing the screen, touch and board-level interfaces.

```bash
bash host_check/build_host.sh                  # build the host program
host_check/build/phone_host.exe --selftest     # all UI self-test assertions (currently 0 failures)
bash host_check/run_host_ui.sh                 # run home/pages/interact scripts, export 13 320×480 raw565 frames
bash host_check/ci_check_host.sh               # CI gate: --selftest + byte-identical determinism over two UI runs
```

The exported raw565 frames use the same format as the board's full-frame mirror, so they can be compared byte-for-byte with real-board captures. See section 10 of `docs/upstream/README.md`.

CI (GitHub Actions) has 3 jobs: **STM32 build + firmware hash gate**, **host selftest & UI determinism**, and **ESP32 uplink firmware build** (`firmware/esp32_uplink/`, `espressif/idf:v6.1` container; placeholder WiFi credentials suffice).

---

## Directory structure

```
src/          Firmware source (bare-metal); linker/ link scripts (DTCM/SRAM1/SRAM2/AXI partitions)
third_party/  Third-party libraries (YMGUI / FatFs / fonts / phone_shell)
tools/        Host-side Python diagnostics/acceptance scripts (SWD read/write, no recompile or reset needed)
host_check/   Host build stubs, --selftest, three UI comparison scripts and raw565 export
firmware/esp32_uplink/  ESP32 coprocessor firmware source (ESP-IDF: WiFi / Bluetooth SPP / NTP / weather)
docs/         Design / pin-map / acceptance docs (HEADER_PINOUT.md, hw_ref/, etc.)
ci/           Firmware reference hashes + byte-by-byte comparison gate
build/        Build artifacts (must be named build, gitignored)
```

---

## Known limitations

- **Phrase dictionary must be provisioned**: `phrases_xip.bin` is not in the repository; without running `tools/qspi_provision.py`, the IME falls back to single-character candidates.
- Gallery JPEG only supports ≤320×320 (hardware JPEG has no scaling ⇒ oversized images are rejected; large images must be pre-scaled on the card).
