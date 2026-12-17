# 上行链路：NTP 校时 + 天气 → 串口送 STM32H743

> 状态：**已烧录并实测通过**（2026-10-08 起两次迭代；串口号随主机变化）
> 本文为历史实测记录，硬件以当前板为准。
> 2026-10-09 ①**重写了串口层：帧与日志分口**，修掉了"日志与帧混在同一行"的缺陷（第六节）；
> ②**新增命令通道**（STM32 → ESP32，把本板当外挂 WiFi 用）+ 天气重推 + 波特率提到 921600（第九、十节）。
> 相关文档：接线见 `docs/HARDWARE-UPLINK-STM32H7.md`

---

## 一、它现在在做什么

ESP32 连上 WiFi 后：

1. 用 **SNTP** 从 `ntp.aliyun.com` 校时（中国时区 CST-8）
2. 用 **HTTP** 拉一次天气实况（默认北京）
3. 按下面三种帧，经**帧口**送给 STM32H7（帧口/日志口是哪一组脚见第六节，Kconfig 可切换）：
   - 时间帧：**每 10 秒**一次
   - 天气帧：**每 30 分钟**拉一次接口，另外**每 60 秒把缓存的那一帧重推一次**
     （`CONFIG_UPLINK_WEATHER_REPUSH_S`，为"H7 复位后不必干等半小时"兜底，见 9.4）
   - WiFi 状态帧：连接状态变化时各发一次

4. 同时**常驻监听命令口**（第九节）：STM32 可以发 `$?PING` / `$?WEA` / `$?WGET,...`
   让本板代劳，响应从帧口发回。

实测日志（`logs/monitor-20261008-222633.log`，零 E 级错误）：

```
I (5334)  uplink: NTP 校时成功（ntp.aliyun.com）: 2026-10-08 22:26:39
I (6334)  uplink: → STM32  时间 2026-10-08 22:26:40 | $DT,1791469600,2026-10-08,22:26:40,4*28
I (6494)  uplink: HTTP status=200  content_length=-1  回调累积=4080 字节
I (6494)  uplink: 天气: 北京市  温度 20.0 C  湿度 47%  PM2.5 65  AQI 111  晴(code=0)
I (6504)  uplink: → STM32  天气帧: $WD,200,47,65,111,0,晴*EB
```

---

## 二、数据源是怎么选出来的（实测，不是照文档挑的）

### 天气

本机（与 ESP32 同一网络出口）实测结果：

| 候选 | 结果 | 判定 |
|---|---|---|
| Open-Meteo（宣称免 key） | `WinError 10054` 连接被 RST | ❌ 不可达 |
| wttr.in（免 key） | `WinError 10054` 连接被 RST | ❌ 不可达 |
| 和风天气 | HTTP 403（域名可达，缺 key） | ⚠️ 需要注册 |
| 高德天气 | `INVALID_USER_KEY` | ⚠️ 需要注册 |
| 心知天气 | HTTP 403 | ⚠️ 需要注册 |
| **sojson `t.weather.sojson.com`** | **HTTP 200，0.13 s，4080 字节** | ✅ **采用** |

选它的三个理由：

1. **免 API key** —— 你没给我 key，我不想让这一步卡住
2. **明文 HTTP** —— 省掉 TLS 约 40 KB 堆开销，对 ESP32 很实在
3. **响应快** —— 0.13 秒

代价要说清楚：这是**第三方非官方接口**，没有 SLA，字段结构哪天变了就会解析失败。
代码里的处理是：解析不出温度也解析不出天气文本时判定本次无效，10 秒后重试，不会死循环。

如果之后你要换成和风/高德（有 SLA），改动范围只有 `weather_fetch()` 里的 URL 和字段提取那一段。

### 时间

你说用阿里，就用了 `ntp.aliyun.com`，备用 `time.pool.aliyun.com`。
两个服务器需要 `CONFIG_LWIP_SNTP_MAX_SERVERS=2`（IDF 默认只有 1，已在 `sdkconfig.defaults` 改）。

---

## 三、串口帧协议（STM32 侧对接看这段）

### 帧格式

```
$<TYPE>,<字段1>,<字段2>,...*<HH>\r\n
```

- `HH` = 对 `<TYPE>,<字段...>` 这一段（不含 `$`、不含 `*`）逐字节 **XOR**，2 位大写十六进制
- 结束符 `\r\n`，所以 STM32 用 **UART + DMA + IDLE 中断**，一次 IDLE 就是一帧

### 三种帧

| TYPE | 含义 | 字段 |
|---|---|---|
| `DT` | 时间 | `<unix_ts>,<YYYY-MM-DD>,<HH:MM:SS>,<wday>` |
| `WD` | 天气（默认城市） | `<temp_x10>,<rh>,<pm25>,<aqi>,<code>,<text>` |
| `WX` | 天气（逐城，`$?WEA,<城市码>` 的应答） | `<citykey>,<temp_x10>,<rh>,<pm25>,<aqi>,<code>,<text>` |
| `WF` | WiFi 状态 | `<up>,<ip>,<rssi>` |

发送时机（对端排障时先看这张表）：

| 帧 | 时机 |
|---|---|
| `DT` | 连着就每 `TIME_PERIOD_S`（默认 10 s）一帧 |
| `WD` | 每 `WEATHER_PERIOD_S`（默认 30 min）+ 缓存重推 `WEATHER_REPUSH_S` + 收到 `$?WEA` 时立刻拉 |
| `WX` | 只在收到 `$?WEA,<城市码>` 后回一帧（**一次只处理一城**，忙时回 `$!RS,WEA,0`） |
| `WF` | **连上/断开时各一帧 + 连着时每 `WIFI_PERIOD_S`(30 s) 周期重发** |

⚠ `WF` 的周期重发是 2026-10-10 补的，不是可有可无的洁癖：
它原来只在"连上 / 断开"两个**事件**时发，于是 **STM32 单独复位一次就永远收不到**
（ESP32 一直在跑、WiFi 状态没变 ⇒ 不产生事件），状态栏那个 WiFi 图标会一直停在
"未知"。实测复位后 5 分钟 `g_net_wf_pkts` 仍是 0；改成周期重发后约 40 s 就到了 2 帧。
代价 40 字节 @921600 ≈ 0.4 ms / 30 s，顺带让 RSSI（信号格数）也能跟着刷新。

字段细节：

- `unix_ts`：UTC 秒数（与 NTP 同源，方便你自己换算任意时区）
- `YYYY-MM-DD` / `HH:MM:SS`：**已按 CST-8 换算**的本地时间，可直接显示
- `wday`：ISO 8601，`1`=周一 … `7`=周日
- `temp_x10`：温度 ×10 的整数（`200` = 20.0 ℃），避免浮点和负号歧义
- `rh`：相对湿度百分比整数
- `pm25` / `aqi`：整数，`-1` 表示无数据
- `code`：天气数字码（见下表），**做图标/判断下雨请用数字码，不要比对中文**
- `text`：原始天气文本（UTF-8，可能含中文，如"晴"）

### 天气数字码

| code | 含义 | code | 含义 |
|---|---|---|---|
| 0 | 晴 | 9 | 雷阵雨 |
| 1 | 多云 / 少云 / 晴间多云 | 10 | 阵雨 |
| 2 | 阴 | 11 | 雨夹雪 |
| 3 | 小雨 | 12-15 | 小雪 / 中雪 / 大雪 / 暴雪 |
| 4 | 中雨 | 16 | 雾 |
| 5 | 大雨 | 17 | 霾 |
| 6 | 暴雨 | 18-20 | 浮尘 / 扬沙 / 沙尘暴 |
| 7-8 | 大暴雨 / 特大暴雨 | 99 | 未识别 |

### 实测样本（校验值已独立验算，全部一致）

```
$DT,1791469600,2026-10-08,22:26:40,4*28
$WD,200,47,65,111,0,晴*EB
$WF,1,192.168.1.2,-76*08
```

> `晴` 是 UTF-8 三个字节 `E6 99 B4`，校验时按字节参与 XOR —— 已验证一致。

---

## 四、STM32H7 侧解析参考

> 下面这段是**逻辑参考**，我没在你的 H7 工程里编译过（本机没装 CubeIDE 工程）。
> 串口与 DMA 部分要按你的 CubeMX 配置适配。

```c
/* 帧缓冲：IDLE 中断触发时已装满一帧 */
#define RX_MAX  256
static uint8_t rx_buf[RX_MAX];
static uint16_t rx_len;

/* 校验：对 '<TYPE>,<body>' 逐字节 XOR */
static uint8_t frame_xor(const char *s, size_t n)
{
    uint8_t c = 0;
    for (size_t i = 0; i < n; i++) c ^= (uint8_t)s[i];
    return c;
}

void on_uart_idle(void)          /* USART6 IDLE 中断回调里调 */
{
    char *p = (char *)rx_buf;
    rx_buf[rx_len] = '\0';

    char *dollar = strchr(p, '$');
    char *star   = strchr(p, '*');
    if (!dollar || !star || star < dollar) return;      /* 不是完整帧 */

    /* 校验 */
    unsigned claimed = 0;
    if (sscanf(star + 1, "%2X", &claimed) != 1) return;
    if (frame_xor(dollar + 1, (size_t)(star - dollar - 1)) != claimed) {
        return;                                          /* 坏帧，丢弃 */
    }

    /* 切分 */
    *star = '\0';
    char *type = dollar + 1;
    char *f[8];
    int nf = 0;
    for (char *t = strtok(type, ","); t && nf < 8; t = strtok(NULL, ",")) {
        f[nf++] = t;
    }

    if (nf >= 4 && strncmp(f[0], "DT", 2) == 0) {
        uint32_t unix_ts = strtoul(f[1], NULL, 10);
        /* f[2]=YYYY-MM-DD  f[3]=HH:MM:SS  f[4]=wday */
    } else if (nf >= 6 && strncmp(f[0], "WD", 2) == 0) {
        int temp_x10 = atoi(f[1]);   /* 200 → 20.0 ℃ */
        int rh       = atoi(f[2]);
        int pm25     = atoi(f[3]);
        int aqi      = atoi(f[4]);
        int code     = atoi(f[5]);
        /* f[6] = 天气文本(UTF-8)，可显示也可忽略 */
    } else if (nf >= 3 && strncmp(f[0], "WF", 2) == 0) {
        int up   = atoi(f[1]);
        /* f[2]=IP  f[3]=RSSI */
    }
}
```

接线（与 `HARDWARE-UPLINK-STM32H7.md` 一致）：

| STM32H7 | → | ESP32 |
|---|---|---|
| PC6（USART6_TX） | → | 帧口的 RX（默认 GPIO3） |
| PC7（USART6_RX） | ← | **帧口的 TX（默认 GPIO1）** |
| GND | ═ | GND |

> ⚠ 2026-10-09 更正：表里原来是 GPIO16/GPIO17（UART2），那是**设计意图**；
> 实测 PC7 上跑的是 console 日志流 ⇒ 线实际接在 **GPIO1**（开发板上标 "TX" 的脚）
> 而不是 GPIO17。固件已把**帧口默认改为 UART0** 来匹配这根线，
> 详见第六节。「改回 GPIO17」只需要改 Kconfig，不用改代码。

---

## 五、怎么改配置

全部在 `sdkconfig.defaults`（改完重新编译）：

| 配置项 | 默认 | 说明 |
|---|---|---|
| `CONFIG_UPLINK_CITY_CODE` | `"101010100"`（北京） | 城市码 |
| `CONFIG_UPLINK_TIME_INTERVAL_S` | `10` | 时间帧间隔 |
| `CONFIG_UPLINK_WEATHER_INTERVAL_S` | `1800` | 天气拉取间隔（请求接口） |
| `CONFIG_UPLINK_WEATHER_REPUSH_S` | `60` | 缓存天气的**重推**间隔（不请求接口，只重发；0 = 不重推） |
| `CONFIG_UPLINK_UART_BAUD` | `921600` | 波特率（帧口与日志口同速率）。⚠ 必须与 STM32 侧同时改 |
| `CONFIG_UPLINK_CMD_PORT` | `OTHER` | 命令从哪个口的 RX 进（现行 `CONFIG_UPLINK_CMD_RX_GPIO=22`，UART2 RX→GPIO22；⚠ 别选 `SAME`，见 9.3） |
| `CONFIG_UPLINK_FRAME_PORT` | `UART0` | **帧**从哪一组脚发出去（另一口自动留给日志） |
| `CONFIG_UPLINK_LOG_DEST` | `OTHER` | 日志落点：`OTHER`=帧口之外的另一口 / `NONE`=不占串口 / `UART0` / `UART2` |
| `CONFIG_UPLINK_FRAME_LEADING_CRLF` | `y` | 每帧前补 `\r\n`，保证帧独占一行 |
| `CONFIG_UPLINK_FRAME_MIRROR` | `n` | 帧是否同时往另一口也发一份 |
| `CONFIG_UPLINK_NTP_SERVER` | `ntp.aliyun.com` | NTP 主服务器 |

常用城市码：上海 `101020100`、广州 `101280101`、深圳 `101280601`、
杭州 `101210101`、成都 `101270101`、西安 `101110101`。

**改城市码要重新编译烧录**（它编进固件里了）。

---

## 六、帧与日志分口（2026-10-09 重写的部分）

### 6.1 故障现象：STM32 一直在读 ESP32 的日志

不是"日志和帧碰巧挤在一起"，而是**STM32 收到的整条流就是 ESP32 的 console 日志**。
板上 `g_uart_line`（STM32 把收到的最后一行原样保存下来）实测：

```
I (62151214) uplink: → STM32  时间 2026-10-09 16:03:02 | $DT,1791532982,2026-10-09,16:03:02,5*24
I (62165694) wifi_sta: [状态] 已连接  ssid=ChinaNet-RdU7  ch=4  rssi=-78 dBm  堆=209704 B  栈余量 ...
```

第二行**完全不含 `$`**，是纯日志 ⇒ 铁证：PC7 上跑的是 console 日志流，不是帧流。
界面上的时间之所以一直是对的，是因为 uplink 的日志把整帧打了出来
（`ESP_LOGI("... | %s", frame)`），而 STM32 侧解析器有"取最后一个 `$`"的兜底，
于是**从日志行里把帧抠了出来**。这是靠巧合工作：日志级别一调低，时间立刻断流。

同时这也说明：**STM32 的 PC7 实际接的是开发板上标 "TX" 的那只脚
（ESP32 的 console TX = GPIO1），而不是 GPIO17**。

### 6.2 修法

| 层 | 改动 |
|---|---|
| 日志内容 | 三条"→ STM32"日志**不再打印整帧原文**，只描述字段（杜绝日志里出现 `$`） |
| 日志出口 | `uplink_uart.c` 用 `esp_log_set_vprintf()` **硬性接管**所有 ESP_LOG 输出，送到日志口 |
| 帧出口 | 帧只往帧口写；每帧前面补一个 `\r\n`，保证帧永远独占一行 |
| 时机 | `uplink_uart_init()` 提到 `app_main` 的**第一行**（早于 `nvs_flash_init()`） |

### 6.3 端口分配（Kconfig 可切换，不改代码）

| 口 | Kconfig | 默认 | 脚 |
|---|---|---|---|
| 帧口 | `CONFIG_UPLINK_FRAME_PORT` | **UART0** | GPIO1(TX) / GPIO3(RX) |
| 日志口 | `CONFIG_UPLINK_LOG_DEST` | 现行 `SAME`（日志走 UART0/GPIO1；SPI 回退时与帧共用 UART0） | GPIO1(TX) / GPIO3(RX) |

默认把帧放在 UART0，是因为**实测 PC7 就接在 GPIO1 上**——选它等于不用改线就能立刻干净。

以后若把 STM32 的线改到 GPIO17，把帧口改成 UART2、日志口改成 UART0 即可，代码一行不动。

### 6.4 修完的实测（STM32 侧 `g_uart_line`）

```
$DT,1791533908,2026-10-09,16:18:28,5*25     ← 39 字节，纯帧
$WD,259,43,76,105,17,霾*D2                   ← 天气帧（含中文，XOR 按字节参与）
```

稳定期 30 s 增量：`FE +0  NE +0  ORE +0  PE +0  XOR 失败 +0  坏帧 +0  $DT +4`。
（改动前同样窗口里塞的是 100~148 字节的日志行。）

### 6.5 唯一残留：上电 ~0.5 s 的 IDF banner

`app_main` 之前 IDF 自己会打几行（`app_init` / `efuse_init` / `heap_init` / `spi_flash`），
这段在重定向生效之前，仍会落到 GPIO1。加上 ROM bootloader 以 74880 波特吐的那串乱码，
STM32 侧表现为若干个帧错误（累计 FE≈271 / NE≈397）。

**无害**：这些行不含 `$`，STM32 按坏帧丢弃；稳定期增量实测为 0。
代价是 STM32 的 `g_uart_err_fe/ne` 不是 0——**不要用它们当链路健康判据**，
要看增量（`tools/uart_check.py` 判的是 rx_bytes 与 dt_pkts 在不在涨）。

---

## 七、踩到并解决的两个坑

### 1. `esp_http_client_perform()` 之后 `read()` 读不到数据

第一版按"perform 完再 `esp_http_client_read()` 循环读"写，实测**读到 0 字节**
（日志刷 `响应体为空`），但状态码明明是 200。

翻官方 `esp_http_client_example.c` 才发现：v6 的正确姿势是在 **`HTTP_EVENT_ON_DATA`
事件回调里累积**到 `user_data`。改掉之后立刻拿到 4080 字节。

顺带一个佐证：`content_length = -1`（chunked 编码，没有 Content-Length），
这种情况下"按 content_length 读固定长度"的写法本来就不成立。

### 2. `LWIP_SNTP_STARTUP_DELAY` 默认开着，会让首次校时等 1~5 分钟

IDF 为了遵守 RFC 4330（减轻 NTP 服务器瞬时压力），默认把**首次**请求随机推迟 1~5 分钟。
这个默认值下，开机后好几分钟都拿不到时间，15 秒的同步等待必然超时——
看起来就像"NTP 坏了"。已在 `sdkconfig.defaults` 里关掉。

---

## 八、已知限制（说清楚，别到时候踩）

1. **帧口的电平输出已经间接实测**（2026-10-09）：STM32 侧 `g_uart_line`
   原样收到了完整且校验正确的帧，说明当前帧口（UART0/GPIO1）的
   引脚、波特率、电平都对。
   另一口（GPIO17/GPIO16）的波形仍未单独测过（手上没有逻辑分析仪 / 第二路 USB-TTL）。
   要验证：把 `CONFIG_UPLINK_LOOPBACK_SELFCHECK` 打开并**把帧口的 TX/RX 两脚短接**，
   复位看是否出现「回环自检通过」。（两脚同芯片同电源、3.3 V 逻辑，短接无灌电流风险。）

2. **天气源是第三方非官方接口**，无 SLA。字段变了会解析失败（表现为日志刷
   「解析结果为空」，10 秒重试一次，不会死）。

3. **固件变大了**：694 KB → **891 KB**，app 分区 1 MB 只余 **15%**。
   再往上加功能（比如 MQTT、OTA）会放不下，到时候要调分区表或砍掉 SoftAP 之外的东西。

4. **HTTP 请求期间 esp_http_client 内部会 malloc/free** —— 那是 IDF 组件行为，
   不是本任务代码引入的；任务自己的缓冲（6 KB 响应 + 解析结果）是静态的。

5. **默认城市是北京**，你要是在别的地方，改 `CONFIG_UPLINK_CITY_CODE` 重新烧。

---

## 九、命令通道（STM32H743 → ESP32）：把这块板当「外挂 WiFi」（2026-10-09 新增）

到这里为止，本工程一直是**单向**的：ESP32 定时推，H7 被动收。
单向带来两个实际问题：

1. **H7 复位一次，屏幕上的天气就要干等最多 30 分钟** —— 因为 30 分钟的计时在
   本工程这边，不受对端复位影响；
2. H7 想主动取任何网络数据（下图片、拉固件）都做不到 —— 它没有 TCP/IP 栈，
   也没有 JSON 解析器。

命令通道把方向反过来，H7 相当于有了一个可以用一句话使唤的网络协处理器。

### 9.1 协议（与上行帧同一套 NMEA 风格，靠前缀区分方向）

| 方向 | 形态 |
|---|---|
| STM32 → ESP32 | `$?<CMD>[,<参数1>,<参数2>]*HH\r\n` |
| ESP32 → STM32 | `$!RS,<CMD>,<rc>[,<附加>]*HH\r\n`（单行响应） |
| ESP32 → STM32 | `$!BD,<id>,<len>,<crc16>*HH\r\n` + **紧跟 len 字节裸负载** |

用 `$?` / `$!` 区分方向，既有 `$DT/$WD/$WF` 的推送解析**一行都不用改**。

| 命令 | 响应 | 说明 |
|---|---|---|
| `$?PING` | `$!RS,PING,1,<uptime_ms>` | 握手 |
| `$?WEA` | `$!RS,WEA,1` → 随后推 `$WD` | 立刻拉一次**默认城市**天气；WiFi 未连时回 `-1` |
| `$?WEA,<城市码>` | `$!RS,WEA,1` → 随后推 `$WX,<城市码>,...` | 拉**指定城市**天气；忙（上一城还没取完）回 `0` |
| `$?WGET,<id>,<url>` | 成功 `$!BD,...` + 负载；失败 `$!RS,WGET,0` | 通用 HTTP 通道 |

`rc` 约定：`>0` 成功/已受理、`0` 失败、`<0` 无法受理（未联网、参数坏）。

**逐城天气（2026-10-10 新增，给 STM32 天气 app 的多城列表用）**

```
$?WEA,101210101        → $!RS,WEA,1*..
                       → $WX,101210101,214,69,31,42,0,晴*..   （随后推送）
```

- 应答帧是 **`$WX` 而不是 `$WD`**。理由：`$WD` 是**默认城市**的周期推送，
  STM32 的桌面与控制中心都按它显示；逐城结果若也挤进 `$WD`，
  那些界面会把杭州当成默认城市显示 —— 那是骗人。两者并存，老解析一行不改。
- `citykey` **原样回传**，让 STM32 能对号入座。没有它的话，某一城超时后
  后续帧会被记到错的城市上，而且看不出错。
- ⚠ **一次只能问一城**：对端的"待取城市"是**一个槽位的邮箱**（不是队列，
  因为 STM32 本来就是发一帧等一帧）。上一个还没被消费时再发会回 `$!RS,WEA,0`，
  **而不是把上一个城市码悄悄覆盖掉** —— 回 1 会让对端傻等一个永远不来的 `$WX`。
- 常用城市码：北京 `101010100`、上海 `101020100`、**杭州 `101210101`**、
  广州 `101280101`、深圳 `101280601`、**成都 `101270101`**。
  （STM32 侧就用了杭州/上海/成都这三个，均已实测 HTTP 200。）

### 9.2 为什么大数据要「头帧 + 定长裸负载」

对端单行上限只有 **200 字节**（`UART_LINK_LINE_MAX`），而 HTTP 响应随手几 KB
（天气接口就 3.5 KB）。所以分两截：

- **头帧**仍是普通 ASCII 行，带 XOR 校验 ⇒ 长度与 CRC 因此可信；
- 之后紧跟**恰好 `len` 字节**裸数据，用 **CRC-16/CCITT-FALSE**（poly 0x1021、
  初值 0xFFFF、无反射、无末异或）独立校验。

对端在头帧之后**按长度收**，字节不再参与行重组 ⇒ 负载里含 `$`、CR、LF 都不会乱。
⚠ 对端侧这个"二进制模式"带 **4 s 超时**：负载少来几个字节时宁可丢这一块，
也不能把后续的推送帧也当成负载吞掉（那会永久错位）。

### 9.3 命令从哪个口进（`CONFIG_UPLINK_CMD_PORT`）

默认 **`OTHER` = 帧口之外的另一个口的 RX，即 UART2 / GPIO16（开发板上标 RX2）**。

⚠⚠ **不要选「与帧口相同」当帧口是 UART0**：UART0 的 RX(GPIO3) 已经被**板载 CH340 的 TX**
驱动着（就是 USB 那个桥）。再挂上 STM32 的 TX，就是两个推挽驱动器驱动同一条线 ——
一方拉低一方拉高会形成直通电流，两边器件都受不必要的应力，PC 端还会收到乱码。

### 9.4 天气重推（`CONFIG_UPLINK_WEATHER_REPUSH_S`，默认 60 s）

每 60 s 把**上一次取到的天气**重发一次（不重新请求接口，只是重发缓存的那一帧）。
这是「H7 复位后要干等 30 分钟」的**免接线兜底**：实测对端复位后 **39 s** 内就能拿到 `$WD`。

`$?WEA`（按需）与重推（兜底）不冲突，两条路径可以同时开着。
接好命令线之后可以把本项调大或设为 0。

### 9.5 波特率提到 921600

为 `$!BD` 大块数据准备：2 KB 从 178 ms 降到 22 ms。
**两侧必须同时改**（本工程 `sdkconfig` 的 `CONFIG_UPLINK_UART_BAUD=921600`
↔ STM32 侧 `src/main.c` 的 `uart_link_init(921600u)`），只改一边 = 链路全断。
误差账：本工程 80 MHz APB + 小数分频（<0.02%），对端 PCLK2=100 MHz 整数分频
BRR=109 ⇒ 917 431（−0.45%）⇒ 合计约 0.46%，远在 8N1/16 倍采样容差内。
实测对端：`baud=921600`、70 s 稳定期 `FE/NE/ORE/PE` 增量**全 0**。

---

## 十、怎么验收命令通道：**用 PC 冒充 STM32**

命令方向是 STM32 → ESP32。要验收本来得先把 STM32 的 TX 接到本板 RX 上；
但**接线状态未知时去驱动一根不知道接了什么的引脚是不该做的事**。

换个思路：把命令口**临时**切成 `CONFIG_UPLINK_CMD_PORT_SAME`（= UART0），
此时 PC 的串口正经 CH340 驱动着 UART0 的 RX(GPIO3) —— **单一驱动源，零风险**。
PC 直接往串口敲 `$?PING`，就能把本侧实现完整验一遍，包括最麻烦的 `$!BD`。

```bash
# 1) 临时切命令口：改 sdkconfig（⚠ 改 defaults 不生效，见下）
#    CONFIG_UPLINK_CMD_PORT_SAME=y
bash tools/build.sh && bash tools/flash.sh <串口>
# 2) 跑验收
python tools/cmd_check.py --port <串口>
# 3) 验完必须改回 CONFIG_UPLINK_CMD_PORT_OTHER 并重烧（SAME 只是验收态）
```

⚠ 脚本里有个坑：**刚烧完就发命令必然丢** —— 此时 `app_main` 还没跑到
`uplink_uart_init()`。所以脚本会先**预热 5 s**，PING 再重试 3 次。

实测结果（2026-10-09）：

```
① $?PING   → $!RS,PING,1,4786*20
② $?WEA    → $!RS,WEA,1*42 → 随后 $WD,259,43,76,105,17,霾*D2
③ $?WGET   → $!BD,1,2048,DF73*32 + 2048 字节负载
             CRC 一致，且与 PC 抓的同一 URL 逐字节相同（PC 侧总长 4106，按设计截断）
```

⚠ 另一侧的现实：命令方向的**线还没接**（STM32 侧实测 `g_cmd_tx=3 / g_cmd_rx=0`，
且用"切输入+下拉被动读电平"确认没有东西在驱动 PC6）。
⇒ 需补一根 **PC6 → GPIO16（板上 RX2）**。接好后无需改任何代码。

---

## 十一、⚠ `sdkconfig.defaults` 不会合入已存在的 `sdkconfig`（2026-10-09 踩到）

改配置时踩了一个坑：在 `sdkconfig.defaults` 里写了
`CONFIG_UPLINK_CMD_PORT_SAME=y`，重新 `bash tools/build.sh` 之后，
`sdkconfig` 里**仍然是 `CONFIG_UPLINK_CMD_PORT_OTHER=y`**（Kconfig 的 default 生效），
固件按 OTHER 编译 ⇒ 命令口配错、PC 发的命令收不到。

⇒ 对**已存在**的 `sdkconfig`：必须**直接改 `sdkconfig`**（或删掉它重新生成）。
`sdkconfig.defaults` 只在首次生成 `sdkconfig` 时起作用。

（本文件此前写的"改配置只改 sdkconfig.defaults"因此不完整，已在上文更正。）

---

## 十二、按公网 IP 归属地自动选择天气城市（2026-12-17）

**目标**：默认天气跟随设备所在城市，不再固定北京；STM32 第一页天气后续可显示“城市 + 天气 + 温度”。

### 12.1 边界

- 设备日志里的 `192.168.1.5` 是**内网 IP**，无法反推位置；用的是访问互联网时的**公网出口 IP**。
- 归属地只到**城市级**，NAT / VPN / 运营商出口可能定位到别的城市；这是设计内可接受的误差。
- 不上传 GPS / 精确位置，只让第三方接口看到公网 IP；超时或失败一律回退 `CONFIG_UPLINK_CITY_CODE`。

### 12.2 实现路径

```text
WiFi 已连接
  → uplink_task 调 geoip_resolve_once()（每次启动只一次，超时 5 s）
  → HTTP GET ip-api.com（JSON，lang=zh-CN）取 city（如「广州市」）
  → strstr 匹配内置 s_city_map[] → sojson 城市码（如 101280101）
  → weather_fetch(s_city_code) → $WD 末尾追加城市名
```

- **单任务、零共享状态**：查询与天气拉取都在 `uplink_task`，复用 `s_resp[]`；HTTP 客户端每次 `cleanup()`。
- **映射表**：42 个城市（含广西全区），代码均在 2026-12-17 用 sojson 逐个请求验证（`cityInfo.city` 与键一致）；未收录城市回退配置码，不猜码。
- **任务时序**：查询放在 `send_wifi_frame(true)` 之后、NTP 校时之前；失败只打 WARN，不阻塞主流程。
- **配置**：`CONFIG_UPLINK_GEOIP_ENABLE` / `_URL` / `_TIMEOUT_MS`，见 README §五与 `main/Kconfig.projbuild`。

### 12.3 对端兼容

`$WD` 从 6 字段扩为 7 字段（末尾追加 UTF-8 城市名）。旧 STM32 的解析器只要求 `nf >= 6`，会忽略第 7 字段，因此**旧固件无需同步升级**；后续 STM32 读第 7 字段即可给第一页天气加城市前缀。详见上游仓库 `docs/ESP32_LINK_PROTOCOL.md` §2.1.1。

### 12.4 验收要点

1. 串口日志：`公网 IP 归属地: <城市> → 天气城市 <码>`；若本机出口在映射表外，应有明确的“回退城市码”WARN。
2. STM32 侧：`g_net_bad_pkts` 不增加（多出的 `$WD` 字段不判坏帧），`g_net_wd_pkts` 正常增长。
3. 关掉 ESP32 或让接口超时：天气回退到配置城市码，仍能收到 `$WD`。
