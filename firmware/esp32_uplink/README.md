# ESP32 上行协处理器固件（WiFi / 蓝牙 / 时间天气）

ESP32 作为 STM32H743 的无线协处理器：WiFi STA + 蓝牙 SPP + NTP / 天气，
与 STM32 之间走 SPI1（主链路）与 UART 上行帧。本目录从独立的 ESP32 工程迁入，
是可直接构建的源码子集（构建配置见 `sdkconfig.defaults`，凭据用占位符）。

---

## 一、目标硬件与环境

| 项目 | 值 |
|---|---|
| 芯片 | **ESP32-D0WD-V3**（经典 ESP32，双核 240 MHz，revision v3.1） |
| Flash | 4 MB |
| 串口 | **CH340 USB-UART 桥**（`VID_1A86` / `PID_7523`）；串口号随主机变化，烧录前按 MAC 确认 |
| 开发框架 | **ESP-IDF v6.1**（`tools/idf_env.sh` 按本机安装位置调整 IDF_PATH 与工具链路径） |
| 真机实测 MAC | `c0:49:ef:b4:3f:bc`（烧录前用 `esptool read-mac` 核对目标板） |

> ⚠ 本板是**经典 ESP32（ESP32-D0WD-V3），不是 ESP32-S3**（`CONFIG_IDF_TARGET="esp32"`）。
> ESP32 本身没有内置 USB-JTAG（那是 S2/S3 才带 USB-Serial-JTAG），板上只有 CH340 外置桥
> ⇒ **只能烧录 / 看串口日志，不能走内置 USB-JTAG 调试**（串口日志足够本工程使用）。

> ⚠ **别凭 COM 号认设备**：串口号随主机变化。烧录前先核对 MAC：
> `python -m esptool --port COMn read-mac` → 必须是目标板的 STA MAC（本机实测 `c0:49:ef:b4:3f:bc`）。

### 上行链路（→ STM32H743）：SPI 主链路 + UART 回退（v1.3 起）

本工程同时当 STM32H7 的 WiFi/时间/天气/蓝牙文件来源。现行接线（与
`docs/ESP32_LINK_PROTOCOL.md` §1 一致）：

| 口 | 脚 | 内容 |
|---|---|---|
| **SPI1 从机（主链路）** | SCK=GPIO18 / MOSI=GPIO23 / MISO=GPIO19 / CS=GPIO4 / READY=GPIO21 | 帧、命令、响应、文件块（64 B 全双工事务；v1.3 起 `status bit1` 恒 1=从机存活） |
| **帧回退口（UART0）** | TX=**GPIO1**（板标 TX/TX0）/ RX=GPIO3 | SPI 主机静默 >1 s 时帧输出**自动切回这里**；平时是日志口（`CONFIG_UPLINK_LOG_DEST_SAME=y`，`esp_log_set_vprintf` 重定向） |
| **命令口（UART2 RX 重映射）** | **GPIO22**（`CONFIG_UPLINK_CMD_RX_GPIO=22`） | 收 STM32 UART8 回退命令 `$?PING / $?WEA / $?RADIO / $?BTF...` |

- 正常态：STM32 SPI1 主机每 ~5 ms 发起 64 B 事务；STM32 发命令经 SPI，ESP32 帧/响应进出站环（4 KB）。
- 回退态：STM32 连续 1200 ms 未见 SPI 存活位 → 命令改走 UART8（PE1→GPIO22）；本板 SPI 静默 >1 s → 帧输出切回 UART0（GPIO1→STM32 PE0）。SPI 事务恢复后两端自动切回 SPI。
- 诊断/测试钩子与自动切换实现见 `main/spi_link.c` 与 `src/spi_link.c`；验收脚本 `tools/link_health_check.py`。
- ⚠ **不要把命令口配成「与帧口相同」**：UART0 的 RX(GPIO3) 被板载 CH340 的 TX 驱动着，再挂 STM32 的 TX 就是两个推挽驱动器抢同一条线。
- 旧板（USART6/PC6-PC7、GPIO16）方案见 `docs/HARDWARE-UPLINK-STM32H7.md`（历史设计，已弃用）。

波特率默认 **921600**（2026-10-09 由 115200 提速，为 `$!BD` 大块数据准备）。
⚠ **必须与 STM32 侧同时改**，只改一边 = 链路全断。

---

## 二、功能

1. 初始化 NVS / netif / 默认事件循环 / WiFi 驱动
2. **开机扫描**周围 AP，打印 SSID / 信道 / RSSI / 加密方式，并标注目标 SSID 是否可见
3. 以 STA 模式连接 `CONFIG_ESP_WIFI_SSID`
4. 拿到 IPv4 后打印 **IP / 子网掩码 / 网关**
5. 每 30 秒打印一次 **RSSI / 信道 / 剩余堆内存 / 两个任务的最低栈余量 / 运行时长**
6. **断线自动重连**：500 ms 起指数退避，上限 8 s；默认无限重连

### 为什么开机要扫描一次

排查"连不上"最值钱的证据就是**目标 SSID 到底在不在可见列表里**：

- 不在列表 → 距离太远、信号太弱，或者 **SSID 只在 5 GHz 广播**（ESP32 仅支持 2.4 GHz）
- 在列表但握手失败 → 基本就是密码错（`reason=15`）

有了这几行日志，一次烧录就能定性，不必反复试。

### 断开原因码（串口会直接打成人话）

| reason | 含义 |
|---|---|
| 15 / 204 | 四次握手超时 —— **最常见原因就是密码错** |
| 201 | **没找到这个 SSID**（超范围 / 5 GHz-only / 拼写不符） |
| 4 / 202 | 认证失败 |
| 203 | 关联被拒（AP 连接数满 / MAC 过滤） |
| 200 | 收不到信标，信号弱或 AP 关机 |

---

## 二之二、并发设计与资源纪律

这一节是改代码前必读的部分。

### 角色划分

| 角色 | 职责 | 禁止做的事 |
|---|---|---|
| 事件回调（跑在 IDF 默认事件循环任务里） | 解析事件 → 往队列投一条 `wifi_evt_t` → 打印 | 阻塞、调耗时 API、做重连 |
| `wifi_ctrl_task`（队列**唯一**消费者） | 扫描、连接、**独占**重连次数与退避状态 | — |
| `wifi_status_task`（只读观察者） | 每 30 s 打印 RSSI / 堆 / 栈余量 | 写任何共享状态 |

### 跨任务共享的数据只有一个：事件组

`EV_CONNECTED` 位由事件回调置位/清零（唯一写者），其它任务只读。

> 初版把 `s_retry` / `s_backoff_ms` 也做成了跨任务共享变量，控制任务和状态任务
> **两头都在写** —— 这是竞态。现已收敛为单一所有者（控制任务的局部变量），
> 因此不需要任何加锁。

### 内存：任务运行期零动态分配

扫描结果用静态数组 `s_scan_recs[24]`（约 2.3 KB 静态 RAM），不用 `calloc/free`。
堆是长期运行设备的常见死因（碎片），能静态就静态。

实测：开机堆 225032 B，运行 35 s 后 224804 B —— 无泄漏。

### 栈：尺寸必须是实测出来的，不能拍脑袋

用 `uxTaskGetStackHighWaterMark()` 实测。**注意 ESP-IDF 返回的是字节**，
与上游 FreeRTOS 返回「字」不同（`task.h:1495-1510`），无需乘 4。

| 任务 | 初版分配 | 实测最低余量 | 推算峰值用量 | **最终分配** |
|---|---|---|---|---|
| `wifi_ctrl` | 4096 | 2988 B | 1108 B | **2304** |
| `wifi_status` | 3072 | 2016 B | 1056 B | **2304** |

取值规则：**峰值用量 × 2，向上取整到 256 字节边界**。
多出的约 100% 余量用于覆盖未被实测走到的错误分支（如 `connect_with_local_retry`
里的 `ESP_LOGE` 路径）。

缩小后复测（logs/monitor-20261001-021858.log）：余量 1196 B / 1248 B，
反推峰值仍是 1108 / 1056 B —— 与首轮**完全一致**，说明测量可复现。

兜底：`CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY=y`（IDF 默认已开），
真越界会 panic 并点名任务，而不是静默踩坏别的内存。

### 关于任务看门狗（TWDT）

当前两个任务**没有**订阅 TWDT，这是有意的选择：
控制任务会 `xQueueReceive(..., portMAX_DELAY)` 无限期阻塞等待事件，
订阅后必须周期性喂狗，否则 5 s 就误触发 panic。
若将来要加，应在控制任务的等待里改用带超时的
`xQueueReceive(..., pdMS_TO_TICKS(1000))` 并在每次返回后 `esp_task_wdt_reset()`。

## 三、目录结构

```
esp32-com8/
├── CMakeLists.txt          顶层工程（含 MINIMAL_BUILD）
├── sdkconfig.defaults      默认配置（WiFi 凭据写在这里）
├── main/
│   ├── CMakeLists.txt
│   ├── Kconfig.projbuild   menuconfig 菜单定义
│   └── wifi_sta.c          全部业务代码
├── tools/
│   ├── idf_env.sh          构建/烧录用的环境变量（本机环境被沙箱裁剪，必须显式设置）
│   ├── build.sh            编译
│   ├── flash.sh            烧录
│   ├── monitor.py          抓串口日志（带超时，适合自动化）
│   └── cmd_check.py        命令通道验收（**用 PC 冒充 STM32**，零 GPIO 风险）
└── .gitignore
```

---

## 四、构建与烧录

> ⚠️ **本机的 shell 子进程环境被沙箱裁剪**：直接 `source export.sh` 或
> 用 PowerShell 的 IDF 激活脚本都会因**子进程 PATH 被剥离**而失败
> （症状：cmake 报 `xtensa-esp32-elf-gcc is not full path and was not found in the PATH`）。
> 因此本工程统一走 `tools/*.sh`，用 Bash 显式 `export` 出完整环境。
> 实测：Bash 中 `export` 的变量能正确传给子进程，PowerShell 里 `$env:PATH` 的改动传不过去。

```bash
# 编译
bash tools/build.sh

# 烧录（串口按实际选择，见 tools/flash.sh）
bash tools/flash.sh

# 抓 20 秒串口日志
python tools/monitor.py --seconds 20
```

---

## 五、配置项（menuconfig 或 sdkconfig.defaults）

| 配置 | 默认值 | 说明 |
|---|---|---|
| `CONFIG_ESP_WIFI_SSID` | `ChinaNet-XXXX`（占位，见本地配置） | 目标 AP |
| `CONFIG_ESP_WIFI_PASSWORD` | `<本地 sdkconfig 提供>` | 密码 |
| `CONFIG_ESP_MAXIMUM_RETRY` | `0` | 0 = 无限重连 |
| `CONFIG_ESP_WIFI_AUTH_WPA2_PSK` | `y` | 可接受的最低加密等级 |
| `CONFIG_ESP_WIFI_SCAN_ON_BOOT` | `y` | 开机先扫描一次 |
| `CONFIG_ESP_WIFI_STATUS_INTERVAL_S` | `30` | 状态打印间隔（秒） |
| `CONFIG_ESP_WIFI_SOFTAP_SUPPORT` | `n` | 只做 STA，裁剪体积 |
| `CONFIG_UPLINK_GEOIP_ENABLE` | `y` | 按公网 IP 归属地自动选天气城市（失败回退 `CONFIG_UPLINK_CITY_CODE`） |
| `CONFIG_UPLINK_GEOIP_URL` | `ip-api.com`（HTTP，zh-CN） | 归属地查询接口；需返回 JSON 的 `status`/`city` 字段 |
| `CONFIG_UPLINK_GEOIP_TIMEOUT_MS` | `5000` | 开机只查一次，超时后立即走回退 |

改配置**请改 `sdkconfig.defaults`**，不要改 `sdkconfig`——后者是生成物，
重跑 CMake 会被覆盖。

> 🔒 `sdkconfig.defaults` 已用占位符，**不含真实凭据**（真实值只在本地 `sdkconfig`，
> 已被 gitignore；或自建私有的 `sdkconfig.defaults.local` 并加入 `.gitignore`）。
> 若要推到公开仓库，确认 `git grep` 搜不到明文密码即可。

---

## 六、API 证据（对照 ESP-IDF 源码逐条核实）

写代码前对每个 API 回源核对了签名，**没有凭记忆写调用**：

| 调用 | 出处（ESP-IDF 源码相对路径） |
|---|---|
| `esp_wifi_connect(void)` | `components/esp_wifi/include/esp_wifi.h:471` |
| `esp_wifi_sta_get_ap_info(wifi_ap_record_t *)` | `esp_wifi.h:669` |
| `esp_wifi_set_config(wifi_interface_t, wifi_config_t *)` | `esp_wifi.h:1028`（**非 const**） |
| `esp_wifi_init(const wifi_init_config_t *)` | `esp_wifi.h:364` |
| `esp_wifi_set_mode` / `esp_wifi_start` | `esp_wifi.h:392` / `:421` |
| `esp_wifi_get_mac(wifi_interface_t, uint8_t[6])` | `esp_wifi.h:907` |
| `esp_wifi_scan_start(const wifi_scan_config_t *, bool)` | `esp_wifi.h:533` |
| `esp_wifi_scan_get_ap_num(uint16_t *)` | `esp_wifi.h:600` |
| `esp_wifi_scan_get_ap_records(uint16_t *, wifi_ap_record_t *)` | `esp_wifi.h:618` |
| `esp_netif_get_ip_info(esp_netif_t *, esp_netif_ip_info_t *)` | `components/esp_netif/include/esp_netif.h:403` |
| `esp_netif_create_default_wifi_sta(void)` | `components/esp_wifi/include/esp_wifi_default.h:95` |
| `esp_event_handler_instance_register(base, id, fn, arg, instance)` | `components/esp_event/include/esp_event.h:245` |
| `esp_chip_info(esp_chip_info_t *)` | `components/esp_hw_support/include/esp_chip_info.h:60` |
| `esp_get_idf_version(void)` | `components/esp_common/include/esp_idf_version.h:48` |
| `esp_get_free_heap_size(void)` → `uint32_t` | `components/esp_system/include/esp_system.h:95` |
| `esp_timer_get_time(void)` → `int64_t` | `components/esp_timer/include/esp_timer.h:223` |

### 已核实的关键事实（避免踩坑）

1. **`esp_wifi_set_auto_reconnect()` 在 ESP-IDF 中不存在** —— 全组件头文件搜索无结果。
   所以自动重连必须自己实现：监听 `WIFI_EVENT_STA_DISCONNECTED` → 重新 `esp_wifi_connect()`。
2. `wifi_event_sta_disconnected_t` 的字段是
   `{ssid[32], ssid_len, bssid[6], reason, rssi}`，`reason` 是 `uint8_t`。
3. `ip_event_got_ip_t` 的字段是 `{esp_netif, ip_info, ip_changed}`（**注意多了一个 `ip_changed`**）。
4. `wifi_scan_threshold_t.authmode` 的语义：*"混合模式取两者中更强的那个"* ——
   所以 `WPA2_PSK` 门槛会同时接受上报为 `WPA_WPA2_PSK` 的 AP。家用路由器通用。
5. `esp_wifi_scan_get_ap_records()` 调用后驱动内部结果即被释放，
   **每个 AP 的信息必须在拿到后立刻用掉**。
6. `IDF_VERSION_MAJOR/MINOR/PATCH = 6/0/3`（`tools/cmake/version.cmake`）。

---

## 七、验证记录（都做了，不是「写了就算」）

### 1. 正常路径

| 项 | 结果 |
|---|---|
| 扫描 | 发现 29 个 AP，目标 `ChinaNet-RdU7` 在列表内（ch=4 / RSSI ≈ -86 dBm / WPA2-PSK） |
| 连接 | 成功，IP **192.168.1.6**，掩码 255.255.255.0，网关 192.168.1.1 |
| 周期上报 | t=5 s 与 t=35 s 各一次，间隔正确 |
| 可复现性 | 5 次独立启动全部连上同一 IP（logs/monitor-*.log） |

### 2. 故障注入：错误密码（验证重连 + 退避 + 原因码）

首次烧录「一次就连上」意味着重连分支根本没被执行过，所以故意把密码改错烧一版。
**重构前后各做了一次**，两次结果一致：

| 尝试 | 退避 | 实测发生时刻（重构后） |
|---|---|---|
| 1 | 500 ms | t = 6889 ms |
| 2 | 1000 ms | t = 12829 ms |
| 3 | 2000 ms | t = 19269 ms |
| 4 | 4000 ms | t = 26739 ms |

每次断开都正确报出 `reason=15 | 4WAY_HANDSHAKE_TIMEOUT`（四次握手超时 → 密码错），
说明原因码解码器经实测校准，不是照文档猜的。恢复正确密码后重新烧录，连上同一 IP。

证据：`logs/monitor-20261001-005734.log`（重构前）、
`logs/monitor-20261001-022147.log`（重构后）。

### 3. 栈水位实测

见上一节的表格。缩小栈后复测，反推峰值与首轮完全一致（1108 / 1056 B）。

### 4. 编译卫生

`idf.py build` 退出码 0，**零 warning**。

---

## 八、已知限制

- **信号偏弱**：RSSI 常年 -78 ~ -89 dBm，位于该 AP 覆盖边缘。
  日后掉线应优先排查距离与遮挡，而不是改固件。
- **无内置 USB-JTAG 调试**：该板是 CH340 外置 USB-UART 桥，只能靠串口日志。
- **WiFi 密码明文**存在 `sdkconfig.defaults`，这是本工程的已知属性；
  公开仓库前需迁移到不入库的本地文件。
- **重连上限默认为无限**（`CONFIG_ESP_MAXIMUM_RETRY=0`）。
  若目标 AP 永久消失，设备会持续以 8 s 间隔重试，这是有意设计（家用场景 AP 会回来）。
