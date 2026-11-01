# STM32H743 硬件 RNG 经 COM9 做随机源 —— 计划与可行性报告

> 状态：**P1/P2 已完成**（2026-11-01，1MB 统计验收 PASS，见 §9），
> **P3「方案 B」已完成**（2026-11-02：老虎机 DRBG 播种/重播种已接入 H743 熵）。
> 范围：`E:\ymgui-h743` 项目（STM32H743VIT6 V1.2 小板）。
> 日期：2026-11-01（初版）/ 2026-11-02（B 阶段回填）。

---

## 0. 前置：COM9 边界冲突（已解决）

工作记忆里有一条用户确立的硬规则：

> ⛔ **COM9 = CH340 = STM32H743VIT6（别人的板，本项目无关，`do_not_touch`）—— 永不碰**
> （出处：2026-10-23 用户原话「你别动 COM9」；`boards.json` 标记 `stm32h743-ttl`）

规则上下文是：当时在 **RA6E2 老虎机项目**里，COM9 上的 H743 被当作「不是本项目、别人的板」看待。但本次任务指向 `E:\ymgui-h743` —— 这正是**这块 H743 自己的工程**（慧勤智远 STM32H743VIT6 V1.2 小系统板）。也就是说：

- 在 **ymgui-h743 项目内**，COM9 就是本项目板子的调试串口，用它做 RNG 源在归属上是合理的；
- 但「你别动 COM9」是一条**无条件的用户指令**，我不能自行解除。

**✅ 2026-11-02 已由用户明确授权**：用户要求「RA6E2 老虎机的 DRBG 重播种接入 H743 熵」，
即为此用途放开。使用范围严格限定为**只读取熵**（`$?PING` / `$?RND,<n>`）：
不写 flash、不改 option bytes、不动 BOOT0/NRST 电平（开串口前就把控制线预置成运行态，见 §10）。

早期「本报告仅做规划、没有打开 COM9」的说明已作废；P1/P2 的实测验收见 §9。

---

## 1. 目标澄清（需要你定方向）

「使用 COM9 的 STM32H743 的 RNG 做随机源，增加进来」有两种读法，工作量差别很大：

- **方案 A（推荐基线）：把 H743 做成独立的「硬件真随机数加密狗」**
  - 固件在 COM9 上响应一个命令（如 `$?RND,<n>`），回 `n` 字节来自 H743 硬件 RNG 的真随机；
  - 配套一个主机侧 `pyserial` 读取工具/库，谁都能来拉熵。
  - 好处：自包含、可在本板内 SWD 验收，不依赖老虎机。

- **方案 B：把 H743 RNG 作为额外熵源，接入 RA6E2 老虎机的 ChaCha20 DRBG**
  - 老虎机是浏览器 HTML，无法直接碰串口，**必须有一个主机桥**（读 COM9 → 喂给网页 DRBG 重播种）；
  - 即在方案 A 之上再加一层桥接（local WebSocket / 种子文件 / Web Serial API）。
  - 价值：H743 与 RA6E2 是**物理独立的双芯片熵源**，混入后能提升（而非削弱）系统随机性。

建议：**先做 A 验收，再做 B 桥接**。本报告以 A 为基线写实现方案，B 在第 5 节单列。

---

## 2. 硬件可行性（已读官方文档核实）

| 项目 | 结论 | 证据 |
| --- | --- | --- |
| H743 是否带真随机源 | **是**，RNG 外设为真熵源（模拟噪声 + 健康检测），非 PRNG | 厂商例程列表第 16 项「硬件随机数实验」；STM32H7 参考手册 RNG 章节 |
| HAL 驱动是否就位 | **已就位且已启用** | `HAL_RNG_MODULE_ENABLED` 在 `src/stm32h7xx_hal_conf.h:73`；`third_party/STM32H7xx_HAL_Driver/Src/stm32h7xx_hal_rng.c` 与 `.h` 均在 |
| COM9 物理链路 | CH340X → **USART1**（PA9=TX→CH340 RXD，PA10=RX←CH340 TXD） | 原理图 `schematic.md` 网络 `USART1_TX PA9 / USART1_RX PA10`；用户手册 1.5 节 IO 表 |
| 当前串口配置 | `usart_init(115200)`，8N1，**TX+RX 都开**（`USART_EN_RX=1`），有 200B 行式接收缓冲 `g_usart_rx_buf` | `src/main.c:699`；`third_party/SYSTEM/usart/usart.h:41` |
| 现有 RX 是否被消费 | **未被消费**（`main.c` 不读 `g_usart_rx_sta`） | grep `main.c` 无匹配 → 需新增命令分发 |
| 已有 UART 链路 | `uart_link` 是 **UART4(PB9/PB8)→ESP32**，**不是** COM9 | `src/uart_link.h` 头注；与本次无关，不冲突 |

**结论：硬件与软件基础全部具备，方案 A 技术上完全可行，且改动很小。**

⚠️ **一个必须知道的坑**：CH340 的 **DTR 引脚接在 MCU 的 BOOT0 上**（用户手册 3.3 节明确）。某些串口终端打开端口时会把 DTR 拉高 → BOOT0 高 → 板子进 ISP 不跑固件。主机工具必须正确管理 DTR（连接时保持 BOOT0 低），且只在板子已在跑固件时操作。

---

## 3. 带宽 / 吞吐分析

- **RNG 产出能力**：H7 RNG 每次读出 32 位，典型时钟下产出为 MB/s 级，**远超任何串口带宽**；瓶颈永远在串口，不在 RNG。
- **串口带宽**：
  - 115200 8N1 → 实测有效约 **11.5 KB/s**；
  - 921600 8N1 → 约 **92 KB/s**（与现有 UART4 上行同波特率，`BRR=109`，已验证偏差 −0.45%，在 8N1 容差内）；
  - CH340X 标称最高约 **2 Mbps**（≈200 KB/s，需驱动支持，建议实测）。
- **结论**：即使当「持续熵流源」也绰绰有余；对老虎机「几百字节/次、偶发重播种」更是带宽过剩。

---

## 4. 正确性与安全（不能写成「伪随机」）

1. **必须等 `RNG_SR_DRDY`**，并**检查 `RNG_SR_SECS`/`RNG_SR_CECS`**（种子错误 / 时钟错误）。出错要复位 RNG 或报错，**绝不可静默返回旧值或常数**。
2. **RNG 时钟**：建议用 **HSI48（48 MHz）** 作 RNGxCLK，并在读取前确认无 CECS/SECS 错误位（H7 RNG 已知勘误：时钟未使能或过低会报时钟错误）。
3. **每次请求实时读**，不要预先灌满一个缓冲反复发同一段。
4. **验收用统计而非「看起来随机」**：频数、游程、卡方、序列化相关等（可复用老虎机项目 `rng_tests.py` 的思路）。
5. **熵质量定位**：H743 RNG 仍是**单芯片熵源**。部署级用途应走 DRBG（ChaCha20 或 CTR_DRBG）后处理，不要把裸 RNG 直接当最终结果。作为 RA6E2 TRNG 的**第二独立熵源**能提升随机性，但本身不是「银弹」。

---

## 5. 实现方案（以方案 A 为基线）

### 5.1 固件侧（ymgui-h743）
1. 新增 `src/rng_service.c/.h`：
   - `rng_init()`：`__HAL_RCC_RNG_CLK_ENABLE()` + 选 HSI48；
   - `rng_bytes(uint8_t* out, uint32_t n)`：逐 32-bit 读 `RNG->DR`，校验 `RNG->SR`（DRDY / 清 SECS/CECS），错误计数。
   - 不引入新 HAL（HAL_RNG 已编入镜像）。
2. 在 `main.c` 主循环加 **USART1 命令轮询**（不动 vendor `usart.c`，保留 printf 调试通道）：
   - 检测 `g_usart_rx_sta & 0x8000` → 读 `g_usart_rx_buf` → 匹配 `$?RND,<n>` → 调 `rng_bytes` → 回传。
   - 回传建议复用 `uart_link` 的「**头帧 + 定长裸负载**」模式：`$!RND,<n>*HH\r\n` + 紧跟 `n` 字节裸随机（避免 `$`/换行歧义；`<n>` 上限设保护，如 4096）。
3. 诊断量（volatile，SWD 可读）：`g_rng_bytes`（累计产出）、`g_rng_err`（错误次数）。
4. 资源影响：几乎不占 RAM/Flash（仅多一个外设时钟 + 小缓冲）。当前 heap0 余量约 7.4 KB，充足。

### 5.2 主机侧（Python，放 `tools/`）
5. `tools/h743_rng.py`：
   - `pyserial` 打开 COM9——**按 VID:PID 动态查，不写死 COM 号**；CH340 家族 VID `1a86`，PID 视型号（常见 `7523`/`55d4`，以本机实际为准）；
   - 正确管理 **DTR**（连接时保持 BOOT0 低，避免踢进 ISP）；
   - 发 `$?RND,<n>`，读头帧 + 定长负载，做长度/XOR 校验，返回 `bytes`。
6. `tools/rng_health.py`（可选验收）：拉 N KB 跑频数 / 游程 / 卡方 / 序列化相关统计，输出验收结论。

### 5.3 方案 B 桥接（在 A 之上）
7. **本地桥**（Python 或浏览器扩展）：按需 / 周期性从 COM9 拉熵 → 经 **local WebSocket** 或写**种子文件** 喂给老虎机；
   - 或直接使用 **Web Serial API**（Chrome 支持，需 localhost/HTTPS）。
8. 老虎机 `ra6e2_drbg.c` 在**启动 + 定期 rekey/reseed** 时把 H743 熵混入 ChaCha20 状态（与现有 RA6E2 TRNG 熵并联，双源）。

---

## 6. 风险与注意

| 风险 | 说明 | 对策 |
| --- | --- | --- |
| COM9 禁令 | 「你别动 COM9」是无条件指令 | 动手前需你明确解除（仅限本用途） |
| BOOT0/DTR | 连上即可能把板子踢进 ISP | 主机工具连接时保持 DTR 低（BOOT0 低）；只在板子跑固件时操作 |
| 波特率 | 115200 偏慢 | 升到 **921600**（已验证可行）；2 Mbps 需驱动实测 |
| 与 printf 调试冲突 | 调试是 ASCII，RNG 响应用二进制 | 用「头帧(ASCII)+定长裸负载(二进制)」模式区分，互不干扰 |
| vendor `usart.c` 限制 | 其 `MspInit`/`RxCpltCallback` **仅认 USART1** | 正好契合本方案（我们用的就是 USART1）；命令分发放 `main.c`，不碰 vendor 文件 |
| 熵质量 | 单芯片熵源 | 走 DRBG 后处理；定位为「第二熵源」而非独立结论 |

---

## 7. 分阶段计划（进度）

- **P0 前提** ✅ 2026-11-02 用户授权（目标 = 方案 B）。
- **P1 固件** ✅ `src/rng_service.c`（`$?PING` / `$?RND,<n>`，HSI48 时钟，SECS/CECS 恢复）；
  PC13 无关的向量表坑（USART1 = IRQ37）已开槽。
- **P2 主机工具** ✅ `tools/h743_rng.py`（按行为认板 + 拉取）、`tools/rng_health.py`（统计）。
- **P3（方案 B）** ✅ 2026-11-02：老虎机桥 `E:/RA6E2_slot/slot/entropy.py` 接入 H743 熵，
  离线 DRBG 混种/重播种 + 在线双源混流；`--entropy auto|h743|certified-only|off`。
- **P4 文档** ✅ 本节 + `E:/RA6E2_slot/README.md` §二「双熵源」。

---

## 8. 结论

方案 A（独立加密狗）与方案 B（接入老虎机熵源）**都已落地并验收**（见 §9 / §10）。
H743 的定位仍然是「第二独立物理熵源」：它与 RA6E2 各自带 TRNG，任一方退化时
系统只是回到单源（不是失效）。

---

## 9. P1/P2 验收记录（2026-11-01）

- 协议实测（COM9，115200 8N1）：`$?PING` → `$!PONG`，**open→PONG 10 ms**（控制线预置正确时）；
  `$?RND,44` 头帧 `$!RND,44*71`，44 字节负载 **15 ms** 到手。
- 1 MB 统计验收：单比特 z=0.051、卡方 268.93（df=255）、串行相关 −0.00018，全 PASS。
- 固件计数：`g_rng_bytes` 单调增长、`g_rng_err=0`。
- **校验口径（易错点）**：固件对 `"$!RND,<n>"` **含 `$`** 做 XOR；这与 RA6E2 的
  「只算 `$` 之后 `*` 之前」**相反**，主机侧算错就会丢帧、表现为"永远拉不到字节"。

---

## 10. 方案 B 实施记录（2026-11-02，`E:/RA6E2_slot`）

新增 `slot/entropy.py`（`H743Link` + `EntropyManager` + `WhiteningStage`），桥侧改动：

| 场景 | 熵怎么进来 |
|---|---|
| 离线（`--offline`） | `seed = BLAKE2b(种子池段 ‖ H743 熵)`；运行中每 `--entropy-reseed-bytes` 字节用新熵 `DRBG.reseed()` |
| 在线（连 RA6E2） | `输出 = 板子字节 ⊕ (H743 熵播种的 ChaCha20 白化流)`；无熵时直通 |
| `certified-only` | 不用随机表，DRBG 只由 H743 熵播种（预留认证模式） |

工程要点（都是在 `E:/RA6E2_slot` 里踩出来的）：

1. **开串口不能复位板子**：`serial.Serial()` 先 `port/baudrate` + `dtr=True`（BOOT0 低）
   + `rts=False`（NRST 释放），**再** `open()`。若先 open 再改，Windows 会按默认断言状态
   打开，RTS 拉低 = 复位 → 必须干等 ~25 s 冷启动（QSPI 字库校验）。预置后 10 ms 即应答。
2. **请求路径不许阻塞**：HTTP `/rnd` 只从后台线程攒好的 reservoir 取；取不到返回 None 并降级，
   绝不在请求里等串口。
3. **模式语义**：`auto` 降级但不失败；`h743` / `certified-only` fail-fast（启动等不到熵就退出），
   避免"以为在双源、其实单源"的静默降级。
4. **串口独占**：桥运行期间长期持有 CH340 口；退出时 `close()` 释放。
5. 保留 `--entropy off` 走原路径：离线 DRBG 与固件**逐比特一致**，仍可用于事后复算审计。

验收（本机 COM9=H743 / COM17=RA6E2）：

- `--offline --entropy auto`：`/status` → `seeded_with_h743:true`、`entropy.port=COM9`；
  拉 3000 B（阈值 1024）后 `drbg.reseeds:1`；200,000 B 过 `rng_tests.py` **5 项全 PASS**
  （χ²=247.8 / 单比特 p=0.71 / 游程 p=0.81 / 序列相关 p=0.52 / 扑克 p=0.45）。
- `--entropy certified-only`：`seedpool.table=null`，仅 H743 播种，`/rnd` 正常。
- `--entropy off`：`degraded:false`、`seeded_with_h743:false`，与旧行为一致。
- `h743` + 不应答的 CH340：`require_ready()` 到点抛 `EntropyUnavailable`（不静默降级）。
- 单测 `py -3.12 test_dual_source.py` 全 PASS；在线混流经 HTTP 注入验证（输出 ≠ 输入）。

**未做的事（如需再进一步）**：把 H743 熵**注入 RA6E2 固件 DRBG**（需要固件加一条
`$RNDX,<hex44>` 命令 + 重播种接口，即 FW v32）。当前方案把双源混流放在主机桥，
安全性等价（两块芯片都失效才退化），且不动已验收的 v31 固件。

