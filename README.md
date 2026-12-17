# ymgui-h743 —— YMGUI 在 STM32H743VIT6 上的手机原型

> 本仓库以**中文版 README 为主**（GitHub 首页默认展示）。English version: [README_EN.md](README_EN.md)。

将国产 GUI 库 [YMGUI](https://github.com/Yao-Mi/YMGUI) 移植到一块 STM32H743VIT6 小系统板，运行其自带的中文手机 Shell（`project_Demo/phone_shell`）：320×480 并口屏 + 电容触摸 + 16 MB QSPI Flash + 外挂 **ES8311 音频编解码器** + 外挂 **ESP32 网络/蓝牙协处理器**，裸机（无 RTOS），CMake + GCC 构建，主体功能已上板实测。

项目详情见 [`docs/`](docs/)（排针对照 `docs/HEADER_PINOUT.md`、硬件图 `docs/hw_ref/`、改进清单 `docs/IMPROVEMENT_BACKLOG.md`、ESP32 链路协议 `docs/ESP32_LINK_PROTOCOL.md`）；开发过程叙事见 [`docs/DEVELOPMENT_LOG.md`](docs/DEVELOPMENT_LOG.md)。

---

## 硬件目标板

| 部件 | 型号 / 参数 | 接法 |
| --- | --- | --- |
| MCU | **STM32H743VIT6**，Cortex-M7 @ 400 MHz，2 MB Flash / 1 MB SRAM | — |
| 显示屏 | **320×480 ST7796**，RGB565 | 8080 并口经 FMC（NE1，A19 作 RS） |
| 触摸屏 | **GT9xxx** 电容触摸 | I²C（**PB11=SCL / PB14=SDA / PB12=RST / PB13=INT**，按实测，非厂商文档） |
| 外部 Flash | **W25Q128**，16 MB | QSPI，memory-mapped XIP @ `0x9000_0000` |
| TF 卡槽 | Micro SD（无卡检测脚） | SDMMC1 4-bit：D0–D3 = PC8–PC11、CLK = PC12、CMD = PD2 |
| VBAT | BAT54C 切换 VCC3.3 / VBAT_IN（无后备电池 ⇒ 断电 RTC 归零） | — |

> 硬件参考为厂商资料包「慧勤智远 STM32H743VIT6 V1.2 小系统板」（原理图 PDF 未随仓库分发；本仓库的接线结论以上方实测表与 [`docs/HEADER_PINOUT.md`](docs/HEADER_PINOUT.md) 为准）。

---

## 外挂模块接线

**ES8311 音频编解码器**（I²S 从机，STM32 出时钟；控制走 I²C，7 位地址 **0x18**）

| STM32 | 复用 | 接模块 | 说明 |
| --- | --- | --- | --- |
| PB6 / PB7 | I2C1 (AF4, 开漏) | SCL / SDA | I²C 控制 |
| PC6 | I2S2_MCK | MCLK | 主时钟 |
| PD3 / PB9 | I2S2_CK / I2S2_WS | BCLK / LRCK | PB9 专用于 LRCK（ESP32 串口已迁 UART8，不再复用） |
| PB15 / PC2 | I2S2_SDO / I2S2_SDI | DIN / DOUT | 放音 PB15→DIN；录音 DOUT→PC2 |
| 5V / GND | — | VCC / GND | 模块外接 5V，必插喇叭 |

**ESP32 网络 / 蓝牙协处理器**（STM32 本身无无线，WiFi/蓝牙都在 ESP32 上）

| STM32 | 复用 | 接 ESP32 | 说明 |
| --- | --- | --- | --- |
| PE1 / PE0 | UART8_TX / UART8_RX | GPIO22 / GPIO1（板标 TX/TX0，U0TXD） | 控制 / 上行链路（回退通道），921600 8N1，无流控；2026-12-17 由 PB9/PB8 迁来（PB9 专归 ES8311 LRCK） |
| PA5 / PA7 / PB4 | SPI1_SCK / SPI1_MOSI / SPI1_MISO | GPIO18 / GPIO23 / GPIO19 | 批量数据，STM32 主 / ESP32 从（SCK / MOSI / MISO） |
| PC5 | GPIO（软件 CS） | GPIO4 | 片选 CS，软件控制 |
| PC0 | GPIO（输入） | GPIO21（READY） | ESP32 就绪指示 |
| GND | — | GND | 模块供电 3.3V，与 STM32 共地 |

完整排针对照见 [`docs/HEADER_PINOUT.md`](docs/HEADER_PINOUT.md)。

对端 ESP32 固件源码在本仓库 [`firmware/esp32_uplink/`](firmware/esp32_uplink/)（ESP-IDF：WiFi STA / 蓝牙 SPP / NTP 时间天气 / 归属地选城 / 无线电开关 / 蓝牙收文件）；链路协议见 [`docs/ESP32_LINK_PROTOCOL.md`](docs/ESP32_LINK_PROTOCOL.md)。

---

## 软件构成

裸机主循环（无 RTOS）：自建 board 层（启动 / 双档堆 / 故障快照）+ STM32H7 HAL/LL + FatFs + YMGUI 库 + `phone_shell`（桌面 / 启动器 / 状态栏 / 16 应用 / 中文输入法）。只读大资源（GB2312 字模 982 KB、词组词典 1.3 MB 等）常驻 QSPI，memory-mapped 就地访问（XIP），零 RAM 占用；词组词典需先用 `tools/qspi_provision.py` 灌库，未灌则自动退回单字候选。

---

## 构建与烧录

依赖：`arm-none-eabi-gcc 14.3.rel1`、`Ninja`、`CMake ≥ 3.20`、`probe-rs`、`pyserial`。

```bash
cd <repo>
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/arm-none-eabi.cmake
cmake --build build --target ymgui-bin          # 生成 bin / hex 并打印尺寸

P="--probe 0416:5021:0123456789AB --chip STM32H743VITx"
probe-rs download $P build/ymgui-h743.elf
probe-rs reset    $P                            # ⚠ download 后必须 reset，否则内核 halt 不跑
```

> 构建目录必须叫 `build`（链接脚本 map 路径写死）；烧录走 SWD（FireDAP），不经 COM3。

---

## 固件能力

- **桌面 Shell**：三页桌面（滑动切换的启动器）、最近任务、快捷下拉面板（控制中心）、状态栏、文件管理根页 3×2 文件夹网格、设置页（含滚动容器 + 滚动条，本工程新增）。
- **16 个应用**：任务 · 音乐 · 相册 · 设置 · 时钟 · 天气 · 笔记 · 计算器 · 电话 · 聊天 · 联系人 · 录音 · 文件 · 陀螺仪 · 相机 · 浏览器。各应用的真实硬件能力与界面演示区分见下表：

| 应用 | 类型 | 数据与硬件 |
|---|---|---|
| 音乐 | 真实 | 读 TF 卡 `/YMGUI/MUSIC` 的 WAV，经 ES8311 / I2S2 播放（播放、暂停、进度、切歌） |
| 录音 | 真实 | ES8311 采集 → 保存 WAV 到 TF 卡，可回放试听 |
| 相册 | 真实 | TF 卡 BMP/JPEG/笔记图片导入 W25Q128，XIP 显示，双线性缩放 |
| 文件 | 真实 | TF 卡目录浏览 / 选择 / 排序 / 删除；「蓝牙接收」会话依赖 ESP32 链路 |
| 笔记 | 真实 | 正文保存 / 读取 TF 卡 `/YMGUI/NOTE/*.txt` |
| 设置 | 真实 | 亮度 / 主题 / 半透明等配置持久化；WiFi、蓝牙开关经 ESP32 `$RD` 回流（依赖 ESP32 链路） |
| 天气 | 真实（依赖 ESP32） | 多城市天气，经 ESP32 链路（SPI1，回退 UART8）获取 |
| 时钟 | 真实 | 秒表计时（系统 tick 驱动） |
| 计算器 | 真实 | 本地四则运算 |
| 任务 | 真实 | 任务文本 / 勾选 / 新增持久化到 TF 卡 `/YMGUI/DATA/TASKS.TXT`（最多 5 条） |
| 联系人 | 真实 | 新增 / 编辑 / 删除 / 搜索，持久化到 TF 卡 `/YMGUI/DATA/CONTACTS.TXT`（最多 8 条，默认 4 条） |
| 电话 | 界面演示 | 模拟拨号，不拨出电话（无蜂窝模块） |
| 聊天 | 真实（本机） | 按会话对象保存聊天记录到 TF 卡 `/YMGUI/DATA/CHAT_<号码>.TXT`，可回看历史；**不发送短信、不联网** |
| 陀螺仪 | 界面演示 | 拖动模拟姿态，未接传感器 |
| 相机 | 界面演示 | 模拟取景框，未调用摄像头 |
| 浏览器 | 界面演示 | 演示页面，不加载网页 |
- **中文输入法**：拼音 → 候选 → 上屏（单字 7291 + 词组 47280；词组词典常驻外部 Flash、零 RAM 索引，但**需先灌库**，否则退回单字）。
- **时间 / 天气**：经 ESP32 链路取 NTP 时间 + 天气，状态栏与天气 App 显示。
- **蓝牙收文件**：手机 SPP → ESP32 → SPI1 → 本板 TF 卡 → 图库（文件管理器「蓝牙接收」分类带进度条）。
- **音乐 / 录音**：走 ES8311（I2S2 TX DMA 放音 / I2S2 主收录音）。
- **图片库**：TF 卡 BMP/JPEG → RGB565 → 灌 W25Q128 → XIP 零 RAM 显示；相册缩放为双线性。

---

## 宿主自测与 UI 对拍

`host_check/` 提供一套无需硬件的宿主测试：把同一份 `phone_shell` 源码编译为 `phone_host.exe`，用桩替代屏幕/触摸/板级接口。

```bash
bash host_check/build_host.sh                  # 构建宿主程序
host_check/build/phone_host.exe --selftest     # 全部界面自检断言（当前 0 失败）
bash host_check/run_host_ui.sh                 # 跑 home/pages/interact 三套脚本，导出 13 张 320×480 raw565
bash host_check/ci_check_host.sh               # CI 闸门：--selftest + 两遍 UI 输出逐字节确定性校验
```

导出的 raw565 与板端整帧镜像格式一致，可与真机抓屏逐字节比对。详见 `docs/upstream/README.md` 第十节。

CI（GitHub Actions）共 3 个 job：**STM32 构建 + 固件哈希闸门**、**宿主自检与 UI 确定性**、**ESP32 上行固件构建**（`firmware/esp32_uplink/`，`espressif/idf:v6.1` 容器，占位 WiFi 凭据即可编）。

---

## 目录结构

```
src/          固件源码（裸机）；linker/ 链接脚本（DTCM/SRAM1/SRAM2/AXI 分区）
third_party/  第三方库（YMGUI / FatFs / 字体 / phone_shell）
tools/        主机侧 Python 诊断/验收脚本（SWD 读写，无需重编译或复位）
host_check/    宿主构建桩、--selftest、三套 UI 对拍脚本与 raw565 导出
firmware/esp32_uplink/  ESP32 协处理器固件源码（ESP-IDF：WiFi / 蓝牙 SPP / NTP / 天气）
docs/          设计 / 排针对照 / 验收文档（HEADER_PINOUT.md、hw_ref/ 等）
ci/            固件参考哈希 + 逐字节比对闸门
build/         构建产物（须叫 build，gitignore）
```

---

## 已知限制

- **词组词典需灌库**：`phrases_xip.bin` 不在仓库中；未执行 `tools/qspi_provision.py` 时输入法自动退回单字候选。
- 相册 JPEG 仅支持 ≤320×320（硬件 JPEG 无缩放 ⇒ 超尺寸拒收，大图需先卡上预缩）。
