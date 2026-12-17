# ESP32(本项目) 作为 STM32H743VIT6 的 WiFi 模块 —— 硬件连线方案

> ⚠ **历史设计（旧板，已弃用）**：本文的 `USART6(PC6/PC7)` 与 ESP32 `UART2(GPIO16/GPIO17)`
> 是 2026-10 旧板方案。**现行接线**：SPI1 主链路（PA5/PA7/PB4/PC5/PC0 ↔ GPIO18/23/19/4/21）
> + UART8 回退（PE1/PE0 ↔ GPIO22/GPIO1，921600）；以 `firmware/esp32_uplink/README.md`
> 与仓库根 `README.md` 接线表为准。

> 目标平台：**慧勤智远 STM32H743VIT6 V1.2 小系统板**（LQFP100）
> WiFi 模块：**外挂 ESP32-D0WD-V3**（4 MB Flash，实测 STA MAC `C0:49:EF:B4:3F:BC`）
> （本文为历史实测记录；串口号随主机变化，以实测 MAC 核对目标板）
> 结论所依据的数据全部来自本机实物资料与乐鑫官方文档，见文末「证据来源」。

---

## 一、先说结论

**推荐：STM32H7 侧用 `USART6`（PC6/PC7），ESP32 侧用 `UART2`（GPIO17=TX / GPIO16=RX），波特率先用 921600。**

理由：这是**唯一一组不需要牺牲调试串口、且 STM32H7 引脚本身干净的异步串口组合**（详见第三节——这块板子上几乎每一组 USART 引脚都被板载外设占了）。

代价：需要放弃板载**摄像头接口 DCMI_D0/D1**（即 PC6/PC7）。若你的项目要用摄像头，改用第六节的备选方案。

---

## 二、为什么不用 SPI / SDIO

| 方案 | 理论速率 | 本机可行性 | 判断 |
|---|---|---|---|
| **UART** | ~0.9–3 Mbps | 引脚可满足，协议简单 | ✅ **推荐** |
| SPI slave | ~10–20 MHz 时钟 | ESP32 侧只能用 VSPI(GPIO18/19/23/5)，STM32H7 侧 SPI6 缺一个可用的 MISO 脚 | ⚠️ 可行但要查更多表 |
| SDIO slave | 高 | ESP32 SDIO slave 大量使用 strapping 脚(GPIO15/14/2/4/12/13)，上电极易锁错启动模式 | ❌ 不推荐 |

**关键提醒**：本项目现有固件**不是** AT 固件。它当前只是「自己连 WiFi + 自己打日志」，对外没有任何数据通道。要做主机 MCU 的 WiFi 模块，必须再加一层通信协议（AT 命令 / 自定义二进制帧 / 透明传输）。这是软件工作，硬件连线解决不了。

---

## 三、这块 STM32H7 板子的 USART 引脚现实（查手册得出的关键约束）

板上 **PA9/PA10 = USART1，已接 CH340X**，是默认的调试下载串口。其余 USART 引脚被占用情况如下：

| 外设 | 引脚 | 板上去向 | 能否给 ESP32 |
|---|---|---|---|
| USART1 | PA9/PA10 | CH340X 调试串口 | 保留给调试 |
| USART2 | PA2/PA3 | LED0(红)/LED1(绿) | ❌ 见下方警告 |
| USART3 | PB10/PB11 | QSPI Flash 片选 / 触摸 | ❌ PB10 是 Flash CS，动了起不来 |
| USART3 | PC10/PC11 | TF 卡 SDIO | ⚠️ 需放弃 TF 卡 |
| USART3 | PD8/PD9 | FMC → LCD | ⚠️ 需放弃 LCD |
| UART4 | PB8/PB9 | 摄像头 SCCB | ⚠️ 需放弃摄像头部分功能 |
| USART6 | **PC6/PC7** | **摄像头 DCMI_D0/D1** | ✅ **推荐**（放弃摄像头） |
| UART8 | PE0/PE1 | 摄像头 DCMI_D2/D3 | 次选 |

> ⚠️ **PA2/PA3 不要拿来当串口**：原理图上 LED0 是**红色** LED 经 1 kΩ 接到 PA2。USART TX 输出高电平时会被 LED 正向压降钳位到约 1.8–2.2 V，而 ESP32 的 VIH 最低要求 **0.75×VDD = 2.475 V**。结果就是 STM32 发出去的高电平 ESP32 可能读不到，通信间歇性失败，而且极难定位。绿光 LED 压降更高、不一定出问题，但不值得赌。

**完全空闲的 GPIO 只有**：PA5、PA7、PB15、PC0、PC1、PC2、PC3、PC5。
其中**唯一带串口复用的是 PB15（USART1_RX / UART4_CTS）**——只有接收脚、没有发送脚，所以单靠空闲脚凑不出一整组串口，必须动用某个被占引脚。

---

## 四、推荐接线表（USART6 方案）

### 4.1 信号线

| STM32H743VIT6 | 方向 | ESP32 | ESP32 GPIO | 说明 |
|---|---|---|---|---|
| PC6（推挽复用） | → | GPIO16 | UART2 **RX** | H7 的 TX 接 ESP32 的 RX |
| PC7（输入复用+上拉） | ← | GPIO17 | UART2 **TX** | H7 的 RX 接 ESP32 的 TX |
| GND | — | GND | — | **必须**共地，至少一根，尽量短 |

> 交叉相接：TX→RX、RX→TX。这是最常接错的一步。

**方向的权威依据**（不是凭 ES 编号猜的，是逐页核对表 9 的功能列表）：

| 引脚 | 数据手册原文片段 | 出处 |
|---|---|---|
| **PC6** | `PC6 I/O FT_h - HRTIM_CHA1, TIM3_CH1, TIM8_CH1, DFSDM1_CKIN3, I2S2_MCK, **USART6_TX**, ...` | DS12110 Rev 10 **p.78**，引脚 63/F10（LQFP100） |
| **PC7** | `PC7 I/O FT_h - TRGIO, HRTIM_CHA2, TIM3_CH2, TIM8_CH2, DFSDM1_DATIN3, I2S3_MCK, **USART6_RX**, ...` | DS12110 Rev 10 **p.79**，引脚 64/E10（LQFP100） |

即 **PC6 是发送脚、PC7 是接收脚**。所以：

```
   PC6  (USART6_TX)  ──────►  GPIO16  (UART2_RX)      H7 发 → ESP32 收
   PC7  (USART6_RX)  ◄──────  GPIO17  (UART2_TX)      ESP32 发 → H7 收
        GND          ═══════        GND
```

> 判断窍门：看**数据流向**而不是看"哪个脚编号小"。STM32 的 TX 是往外推数据，必须落到对面能收的口上；两边都是 TX 相接，谁也不收，表现为完全安静、一个字节都不通。

### 4.2 控制线

| STM32H743VIT6 | 方向 | ESP32 | 说明 |
|---|---|---|---|
| PA5（推挽输出） | → | EN (CHIP_PU) | 硬件复位；**串 1 kΩ**，并用 10 kΩ 上拉到 3.3 V |
| PA7（开漏输出） | → | GPIO0 | 拉低+复位 = 进下载模式（给 ESP32 在线升级用）。**只能开漏**，不能推挽 |

> 为什么不能推挽 GPIO0：GPIO0 内部已有 45 kΩ 上下拉，且它的电平在**上电瞬间被锁存**决定启动模式。用开漏 + 外部 10 kΩ 上拉，STM32 复位期间（引脚高阻）由上拉电阻可靠置高，不会误入下载模式。
> 也符合安全约束：这两根都是控制信号、串了限流电阻，不涉及大电流灌灌。

### 4.3 电源（这里最容易烧东西）

- ESP32 需要**独立 3.3 V，≥ 500 mA**（乐鑫硬件设计指南明确要求）。
- ❗**两边不要同时供电**：如果 ESP32 开发板插着 USB（串口那根线），就**不要再**从 STM32 板给它供 3.3 V。两个 3.3 V 电源并联会打架，轻则电流倒灌，重则烧 LDO 或 USB 口。
- 校验阶段最省事的做法：**ESP32 板继续走 USB 供电，只连 GND + 两根串口线**，暂时不接 3.3 V。
- 去耦：ESP32 侧 VDD3P3 加 10 µF + 0.1 µF，贴近引脚；电感额定电流 ≥ 500 mA。
- 电平兼容，无需电平转换：两侧都是 3.3 V，STM32H7 的 VOH(min)≈2.9 V > ESP32 的 VIH(min)=2.475 V；ESP32 的 VOH(min)=2.64 V > STM32H7 的 VIH(min)=2.31 V。

---

## 五、ESP32 侧必须避开的坑（照 datasheet，不是经验）

| GPIO | 状态 | 后果 / 处理 |
|---|---|---|
| GPIO6–11 | Flash/PSRAM 占用 | **绝对不能连**。UART1 的默认脚全在这里，所以本项目不能用 UART1 |
| GPIO12 (MTDI) | strapping，内部下拉 | **禁止上拉**。拉高会把 VDD_SDIO 配成 1.8 V，而本芯片内置的是 3.3 V Flash，会**起不来甚至损坏** |
| GPIO0 | strapping，内部上拉 | 保持 10 kΩ 上拉；**不要挂大电容**（电容会让它 enter 下载模式） |
| GPIO2 | strapping，内部下拉 | 悬空或下拉即可，不要外加强上拉 |
| GPIO15 (MTDO) | strapping，内部上拉 | 拉低可静默 ROM 启动日志；本方案用 UART2 不受影响，可不管 |
| GPIO5 | strapping，内部上拉 | 若后续改 SPI 方案，它当 CS，上电不能被拉低 |

**为什么选 UART2 而不是 UART0**：UART0（GPIO1/GPIO3）在开发板上接着 CH340，你要留着看日志；而且 ESP32 上电时 ROM bootloader 会在 UART0 吐一串波特率 74880 的乱码，主机侧解析会受害。UART2 干净。

**硬件流控怎么办**：UART2 默认的 CTS/RTS 是 GPIO8/GPIO7——**落在 flash 区，用不了**。若 921600 出现丢字节，把 CTS/RTS 重映射到 GPIO26/GPIO27（任意非 flash、非 strapping 脚），或在应用层做帧校验+重传。前者更省事。

---

## 六、备选方案（按你要保留的板载外设选）

| 若要保留 | 改用的 STM32H7 串口 | 代价 |
|---|---|---|
| 摄像头 | USART3 @ **PD8/PD9** | 放弃 FMC-LCD |
| LCD | UART8 @ **PE0/PE1** | 放弃摄像头 DCMI_D2/D3 |
| 摄像头 + LCD | USART1 @ **PB15(RX) + PB14(TX)** | USART1 与 CH340 冲突：TX 会同时被 CH340 收到，RX 只能二选一 → 失去板上调试串口，改用 SWO/ITM 打印 |
| TF 卡 | USART3 @ PC10/PC11 | 放弃 TF 卡 |

USART1 那一行是最后的兜底手段，不建议首选。

---

## 七、上电与复位时序

- **tSTBL ≥ 50 µs**：3.3 V 稳定后 EN(CHIP_PU) 才能拉高。
- **tRST ≥ 50 µs**：拉低 EN 复位时，低电平至少保持 50 µs。
- EN 推荐 RC 延时：**10 kΩ + 1 µF**；有 STM32 可控时不依赖 RC。
- strapping 读取在 EN 变高后保留 ≥ 3 ms，所以 STM32GPIO 在 EN 拉高后至少 3 ms 内别去动 GPIO0（本方案用开漏上拉，天然满足）。
- 上电顺序：**先给两边上电（或 ESP32 先起来）→ STM32 释放 GPIO0 为高 → 拉低 EN ≥ 50 µs → 放手 → 等 ESP32 就绪**。

---

## 八、STM32H7 侧固件要点（连线定下来之后的下一步）

1. CubeMX 里把 **PC6 设为 USART6_TX、PC7 设为 USART6_RX**，AF 编号由 CubeMX 自动生成（各脚 AF 号见 DS12110 Table 12 Port C）。
2. **用 DMA + IDLE 中断接收**，别用轮询也别用单字节中断。ESP32 吐出来的帧长度不定，IDLE 线空闲中断正好判定一帧结束。
3. 使能 I/O compensation cell（H7 特有，CubeMX 里有开关），保证 IO 时序。
4. 波特率：先跑 **115200** 把链路打通，再提到 **921600**；ESP32 UART 时钟源是 80 MHz APB，常用到 3–5 Mbps，别一上来就追极限。

## 九、ESP32 侧固件要改什么

1. `uart_set_pin(UART_NUM_2, 17, 16, RTS, CTS)` 或者用 menuconfig 改 console；**保持 UART0 给 CH340 打印日志**。
2. 加一个接收任务，把 UART2 收到的字节喂给命令解析器（或透传任务）。
3. 现在的 `wifi_ctrl_task` / `wifi_status_task` 架构和队列可以复用，但**要新增一个串口任务**，同样遵守本项目的三条纪律：回调不阻塞、任务内零动态分配、栈用 `uxTaskGetStackHighWaterMark()` 实测后定尺寸。

## 十、联调验证顺序（别一次全接）

1. 只连 GND + 两根串口线，ESP32 走 USB 供电。
2. STM32 发 `AT\r\n`（或你的自定义握手帧），ESP32 回 `OK`。
3. 确认双向都对得上，再接 EN。
4. 最后接 GPIO0，测试进下载模式。
5. 全部通过后再考虑把 3.3 V 供电也迁过来（并断开 USB）。

---

## 证据来源（本机实物资料，非凭记忆）

| 事实 | 出处 |
|---|---|
| PA9/PA10 接 CH340X；板载 IO 分配表；LED0=红 PA2、LED1=绿 PA3 | 慧勤智远《STM32H743VIT6 Core Board V1.2 用户手册》表 1.1 |
| 具备 USART/UART 复用的全部引脚清单 | ST **DS12110** Rev 10（STM32H743xI 数据手册）Table 9 Pin/ball definition 解析结果 |
| ESP32 strapping 脚：GPIO0/2/5/MTDI(12)/MTDO(15) 及各自内部上下拉 | ESP32 Series Datasheet §Boot Configurations |
| MTDI 拉高 → VDD_SDIO=1.8 V；模块内置 3.3 V flash 故 MTDI 不可为 1 | ESP32-WROOM-32E/UE 数据手册 §4 注 3 |
| 单电源 3.3 V / ≥ 500 mA；VDD3P3 加 10 µF+0.1 µF；EN RC=10 kΩ+1 µF | 乐鑫《ESP32 硬件设计指南》Power Supply / Chip Power-up and Reset Timing |
| tSTBL≥50 µs、tRST≥50 µs、strapping 保持≥3 ms；GPIO0 禁挂大电容 | 同上 Strapping Pins / Chip Power-up and Reset Timing |
| PC6 = USART6_TX、PC7 = USART6_RX（LQFP100 第 63/64 脚） | ST **DS12110** Rev 10 Table 9 Pin/ball definition，p.78 / p.79 |
| UART0/1/2 默认引脚（U2TXD=17、U2RXD=16、U2CTS=8、U2RTS=7） | ESP-IDF `components/soc/esp32/include/soc/uart_pins.h:24-25` |
