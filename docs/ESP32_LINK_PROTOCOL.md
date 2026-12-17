# STM32H743 ↔ ESP32 链路协议参考（v1.3，2026-12-18）

> 用途：把两侧**已实现并实测过**的线上协议固化成一份可版本化的参考。
>
> ⚠ 边界说明：
> - ESP32 固件源码在本仓库 [`firmware/esp32_uplink/`](../firmware/esp32_uplink/)（ESP-IDF）；
>   本文件描述双方线上字节约定。
> - 无线链路（WiFi/BT/NTP 时间天气/归属地选城/蓝牙收文件）已在新板实板联调通过。
> - 真源仍在两侧源码：STM32 侧见 `src/spi_link.h`、`src/uart_link.h`、`src/bt_recv.h`，
>   ESP32 侧见 `firmware/esp32_uplink/main/`；改动任何字段必须两侧同步并升版本号。

## 1. 物理层与传输

| 链路 | 用途 | 引脚（STM32 ↔ ESP32） | 参数 |
|---|---|---|---|
| **SPI1**（主链路） | 时间/天气推送、命令与响应、SPP 收文件 | PA5↔GPIO18(SCK)、PA7↔GPIO23(MOSI)、PB4↔GPIO19(MISO)、PC5↔GPIO4(CS，软件)、PC0↔GPIO21(READY) | 模式 0，全双工，**固定 64 字节事务**；默认 `/64` ≈ 1.56 MHz；主循环约 5 ms 一拍，`g_spi_burst`（默认 8）连跑多笔；v1.3 起从机 `status bit1` 恒 1=存活位 |
| **UART8**（回退通道） | 同上（SPI 降级/未接管时；v1.3 自动切换，见 §1.2） | PE1(TX)↔GPIO22(RX)、PE0(RX)↔GPIO1(U0TXD/TX0，板标 TX) | 921600 8N1 无流控；单行上限 200 字节（2026-12-17 由 UART4/PB9-PB8 迁来，PB9 专归 I2S2_WS） |
| 注意 | 串口引脚与 I2S2 无冲突 | — | UART8 在 PE1/PE0（摄像头 DCMI_D3/D2，未插即空闲），PB9 专归 I2S2_WS(LRCK)；旧板按 PB9/PB8 接的串口线在本固件下不通（SPI1 主链路不受影响） |

### 1.1 SPI 64 字节事务格式

```
Master TX（STM32 → ESP32）
  [0]      op: 0x00 无命令 / 0x01 有命令字节
  [1..2]   cmd_len（LE uint16）
  [3..3+len-1] 命令字节（一条 $?... 文本命令的片段，可跨多个事务）
  [rest]   0x00

Slave TX（ESP32 → STM32）
  [0]      status: bit0 = 出站队列非空；bit1 = 从机固件在线（v1.3 起恒 1）
  [1..2]   data_len（LE uint16）
  [3..3+len-1] 数据字节（$DT/$WD/... 字节流片段，喂入 uart_link_feed 统一解析）
  [rest]   0xFF（填充，以 data_len 为准）
```

- 从机全双工流水线特性：事务 T 里从机回的 `data_len/数据` 反映 T-1 结束时的队列状态；
  主机发出的命令字节在 T 内被从机接收、T 结束后才处理 ⇒ 命令往返约 1~2 个事务。
- `READY`（PC0）仅为加速提示（从机出站队列非空时拉高），主机不依赖它也能轮询工作。

### 1.2 链路健康、自动回退与恢复（v1.3，2026-12-18）

| 侧 | 判据 | 行为 |
|---|---|---|
| STM32 | 每次 SPI 事务读 `status bit1`（存活位） | 连续 **1200 ms** 未见存活位（或 HAL 传输失败）→ **降级**：`spi_link_active()=0`，命令改走 UART8 阻塞发送；SPI 命令环里未发出的字节丢弃（`g_spi_cmd_drop`）；降级期间每 **100 ms** 发一笔探测 |
| STM32 | 降级期连续 **3** 笔事务收到存活位 | **恢复**：`g_spi_healthy=1`，命令重新走 SPI |
| ESP32 | SPI 从机任务 **1000 ms** 未收到主机事务 | 帧输出自动切回 **UART0（GPIO1）**；UART0 平时是日志口（`CONFIG_UPLINK_LOG_DEST_SAME`） |
| ESP32 | 再次收到任意 SPI 事务 | 帧输出切回 SPI 出站环（事务内收到的命令的响应立即走 SPI） |

- 诊断量（STM32 侧，SWD 直读）：`g_spi_healthy / g_spi_miss_n / g_spi_alive_tx_n / g_spi_degrade_n / g_spi_recover_n / g_spi_degrade_ms / g_spi_last_alive_ms / g_spi_cmd_drop`；链路版本/序号：`g_net_proto_major/minor/caps/bad/seen`、`g_cmd_seq_en`、`g_cmd_seq`、`g_net_esp_uptime_ms`。
- 测试钩子：SWD 写 `g_spi_sim_dead=1` 模拟对端失联（不跑 SPI 事务并立即降级）；写 0 恢复探测。验收脚本 `tools/link_health_check.py`。
- 兼容：旧 ESP32 固件不置 `bit1` ⇒ 新 STM32 会判其失联并走 UART8（若接入）；旧 STM32 忽略 `bit1`/多余字段，可与新 ESP32 共存（`$?PING` 追加字段、`#seq` 前缀均在 `$` 前/末尾，旧解析器容忍）。

## 2. 文本帧格式（NMEA 风格）

```
$<BODY>*HH\r\n
HH = 对 <BODY> 逐字节 XOR，2 位大写十六进制（不含 '$' 与 '*'）
```

### 2.1 对端 → 本板（推送 / 响应）

| 帧 | 字段 | 周期/触发 | 含义 |
|---|---|---|---|
| `$DT` | `<unix_ts>,<YYYY-MM-DD>,<HH:MM:SS>,<wday>` | 每 10 s | 时间（已按 CST-8 换算；wday 1=周一…7=周日） |
| `$WD` | `<temp_x10>,<rh>,<pm25>,<aqi>,<code>,<text>[,<city>][,<high>,<low>]` | 每 30 min | 默认城市天气；`temp_x10`=温度×10 整数；`city` 为 v1.1 追加（UTF-8）；`high/low` 为 v1.2 追加的今日最高/最低温×10（-999=无），旧 STM32 忽略多出的字段 |
| `$WX` | `<citykey>,<temp_x10>,<rh>,<pm25>,<aqi>,<code>,<text>` | `$?WEA,<城市码>` 应答 | 逐城天气，`citykey` 原样回传用于对号入座 |
| `$WF` | `<up>,<ip>,<rssi>` | 变化时 | WiFi 状态 |
| `$RD` | `<wifi>,<bt>` | 开机 / `$?RADIO` 执行后 / `$?RD` | 无线电开关意图（1=开 0=关），**不是“已连上”** |
| `$BT` | `<state>,<name>,<size>,<recv>` | 会话每次推进 | 文件会话状态：0 IDLE / 1 WAIT / 2 RECV / 3 DONE / 4 ERROR |
| `$!RS` | `<CMD>,<rc>[,<附加>]` | 命令响应 | 单行响应；`PING` 的附加段为 `<uptime_ms>,<proto>,<caps>`（v1.3；如 `$!RS,PING,1,123456,1.3,3`）；`caps`：bit0=存活位+自动回退，bit1=`#seq` 去重。旧 STM32 只取前 3 字段 |
| `$!BD` | `<id>,<len>,<crc16>` | 大数据头帧 | 随后紧跟 `len` 字节**裸负载**（二进制模式，不参与行重组）；CRC16-CCITT-FALSE |

### 2.1.1 `$WD` 城市与高低温字段（v1.1 / v1.2 追加，2026-12-17）

ESP32 开机连上 WiFi 后可查询公网出口 IP 归属地，把内置映射表匹配到的 sojson 城市码作为默认城市拉天气；`$WD` 末尾随之追加该城市的 UTF-8 名称。例如：

```text
$WD,-39,29,3,20,0,晴,北京市*HH
```

- 对旧 STM32 固件：解析循环只取前 6 个字段，多出的 `city` 被忽略，行为与旧版一致（已核对 `src/uart_link.c` 的 `nf >= 6` 判据与 `char* f[16]` 容量）。
- 对 STM32 固件（2026-12-17 起）：`parse_frame()` 把第 7 个负载字段收进 `g_net_city[24]`，`BoardNet_WeatherText()` 在有城市名时加前缀，第一页显示“柳州市 小雨 / 5℃”；旧帧没有该字段时 `g_net_city` 清空，不显示前缀。
- 归属地查询失败、城市不在映射表、接口限流等情况一律回退 `CONFIG_UPLINK_CITY_CODE`，`$WD` 仍带回退城市名。
- v1.2 再追加第 8 / 9 个负载字段 `high` / `low`（今日最高/最低温×10，-999=无数据）。sojson `forecast[0].high/low` 形如「高温 9℃」「低温 6℃」，ESP32 跳过中文取首个数字；STM32 收到后存 `g_net_high_x10/low_x10`，天气卡片显示「高 9°  低 6°」。旧帧缺这两段时保持 -999 → 卡片显示「--」。
- STM32 桌面天气卡片（276×104）一次性通过 `BoardNet_HomeWeather()` 取结构化快照（城市/温度/状态/高低温/更新时间），UI 层不直接读 `g_net_*`。
- 这些追加字段只影响显示，不改变天气数值/图标语义；协议主版本仍为 v1，追加字段按 §4 的兼容规则处理。

### 2.2 本板 → 对端（命令，`$?<CMD>[,args]` 形式发送）

| 命令 | 响应 | 说明 |
|---|---|---|
| `$?PING` | `$!RS,PING,1,<uptime_ms>,<proto>,<caps>` | 握手 / 版本协商（v1.3 追加后 2 字段；`proto=1.3`, `caps=3`） |
| `$?WEA` | `$!RS,WEA,1` / `-1` | 请求默认城市天气（随后推 `$WD`） |
| `$?WEA,<城市码>` | `$!RS,WEA,1`（随后推 `$WX`）/ `0` 忙 | **一次只能问一城**（对端单槽位），本板串行发问 |
| `$?RADIO,<WIFI\|BT>,<ON\|OFF>` | `$!RS,RADIO,<rc>` 后推 `$RD` | 无线电开关 |
| `$?RD` | 推 `$RD` | 查询当前无线电开关状态 |
| `$?WGET,<id>,<url>` | `$!RS,WGET,<rc>`，成功则 `$!BD` + 裸负载 | 通用 HTTP 通道 |
| `$?BTF,OPEN` | `$!RS,BTF,1`（受理）；随后 `$BT` 推进 | 开启蓝牙收文件会话 |
| `$?BTF,TEST,<w>,<h>` | 同 OPEN | 对端合成测试 BMP，走同一管道，不依赖手机 |
| `$?BTF,GET,<seq>` | 2 KB 数据块（`$!BD` 头帧 + 负载） | 按期望序号拉块；序号与块头不符即重拉 |
| `$?BTF,ABORT` | `$!RS,BTF,0` | 中止会话；对端 IDLE 时幂等 |

**v1.3 命令序号去重**：对端报 `proto>=1.3` 后，STM32 在命令前加 `#<seq>` 前缀（如 `#12$?PING*HH\r\n`，位于 `$` 之前、不参与 XOR 校验；旧解析器天然忽略 `$` 前内容）。

- 每条**逻辑命令**分配新序号；超时重试 / 链路切换重发**复用同一序号**（STM32 已覆写：开机握手、逐城天气、`$?RADIO`、`$?BTF` 的 OPEN/TEST/ABORT；`GET` 每次用新序号——对端按序号可重发同一块）。
- 对端收到与上一条相同的 `seq`：若上一条带序号命令缓存了 `$!RS` 响应（OPEN/TEST/WEA/RADIO/ABORT/PING 等）→ **只原样重放该 `$!RS`，不重复执行**；无 `$!RS` 缓存的重复（如 `?RD` 只有 `$RD` 广播）→ 放行重执行（幂等）。
- 降级时 SPI 命令环里**未发出**的字节会被清掉（`g_spi_cmd_drop`）；重试状态机会用同一序号经 UART8 重发，因此即使某条命令已在切换瞬间执行，也不会被执行两次。

## 3. 蓝牙文件会话（`$?BTF` + `$!BD`）

- 方向：手机 SPP → ESP32 →（SPI 从机出站队列 4 KB）→ STM32 按序号拉取 → TF 卡 → `img_store` 导入图库。
- 块大小 **2 KB**（一块 = 约 35 笔 64B SPI 事务）；`GET,<seq>` 带期望序号；CRC 不过则重拉同一序号，对端保留“最后发出块”的副本重发（代价：双方各 2 KB RAM）。
- 校验：**CRC-16/CCITT-FALSE**，poly `0x1021`，init `0xFFFF`，无反射、无末异或（与对端 `crc16_ccitt()` 逐位一致）。
- 关键参数（STM32 侧，见 `src/bt_recv.c`）：`OPEN` 等受理 4 s × 3 次；`GET` 无应答重发；`ABORT` 连发 3 遍（一次性命令无重发兜底，靠重复 + 对端幂等 + OPEN 自愈）；判定“块到了”必须用收齐标志（`g_cmd_bd_done` / `g_cmd_bd_last_ok`），不能用头帧计数。
- 会话收尾：文件落盘后排队 `img_store` 导入；导入结果看 `g_bt_imp_final`（0=真进相册）。

## 4. 版本与兼容规则（建议，随对端公开时落地）

| 项 | 约定 |
|---|---|
| 协议版本 | `v1` = 主版本；`v1.1`（`$WD` city）、`v1.2`（`$WD` high/low）、`v1.3`（PING proto/caps、SPI 存活位、`#seq` 去重）为向后兼容增量；破坏性变化必须升 `v2` |
| 版本协商 | **已实施（v1.3）**：`$?PING` → `$!RS,PING,1,<uptime>,<proto "M.m">,<caps>`；STM32 存 `g_net_proto_major/minor/caps`，主版本≠1 置 `g_net_proto_bad=1`（明确报告）；`proto<1.3` 自动退回旧命令格式（不发 `#seq`） |
| 兼容变更 | 只允许在既有帧**末尾追加**字段（接收方按字段数容忍缺省）；不得改变已有字段顺序/单位/时区换算 |
| 命令编号 | 命令名即 ID（字符串）；新增命令用新名字，不复用旧名 |
| 响应码 | `$!RS` 的 `rc`：1=受理/成功，0=忙/拒绝，负值=失败；不改变既有取值含义 |
| CRC | 文本帧保持 XOR `HH`；`$!BD` 负载保持 CRC16-CCITT-FALSE；两者算法若变必须升版本 |
| 超时/重试 | 表见 §3 与源码常量；链路健康/回退常量：STM32 `SPI_LINK_TIMEOUT_MS=1200` / `SPI_LINK_PROBE_MS=100` / `SPI_LINK_RECOVER_N=3`；ESP32 SPI 静默回退 1000 ms |
| 命令去重 | **已实施（v1.3）**：`#<seq>` 前缀 + 对端缓存 `$!RS` 重放（见 §2.2） |

## 5. 相关源码位置

- `src/spi_link.h` / `src/spi_link.c` — SPI1 主链路、64B 事务、命令环
- `src/uart_link.h` / `src/uart_link.c` — 帧解析、命令发送、`$!BD` 二进制模式、CRC16
- `src/bt_recv.h` / `src/bt_recv.c` — 文件会话状态机与重传
- `firmware/esp32_uplink/main/spi_link.c` — ESP32 SPI 从机（存活位、静默自动切回 UART0）
- `firmware/esp32_uplink/main/uplink_cmd.c` — 命令解析/响应、`#seq` 去重、PING 版本字段
- `docs/ESP32_RADIO_BT_FILE_PLAN.md` — 当时的可行性与实施计划（历史方案文档）
