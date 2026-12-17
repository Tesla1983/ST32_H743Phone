/*
 * ESP32 → STM32H743 上行帧协议（v1）
 * ============================================================================
 *
 * 帧格式（ASCII，可人读，可直接用串口助手观察）：
 *
 *     $<TYPE>,<field1>,<field2>,...*<HH>\r\n
 *
 *   - `$`      起始符
 *   - TYPE     2 字节大写字母，见下方定义
 *   - fields   逗号分隔的字段，字段内不含逗号
 *   - `*`      校验起始符
 *   - HH       2 位大写十六进制校验值
 *   - \r\n     结束符
 *
 * 校验算法（NMEA 风格 XOR）：
 *     对 "<TYPE>,<fields>" 这一段（不含 `$`，不含 `*`，不含 `\r\n`）
 *     逐字节异或，结果以 %02X 输出。
 *
 * 为什么不用二进制帧：
 *   - STM32 侧直接用 DMA + IDLE 中断收一行，然后 strtok 按逗号切分即可，
 *     不需要状态机；
 *   - 出问题时候把线接到电脑上，串口助手里一眼能看懂；
 *   - 有校验位，不会把错帧当对的用。
 * 代价是长度不固定，但这正好由 \r\n + IDLE 中断解决。
 *
 * ---------------------------------------------------------------------------
 * 帧定义
 * ---------------------------------------------------------------------------
 * DT  时间帧
 *     $DT,<unix_ts>,<YYYY-MM-DD>,<HH:MM:SS>,<wday>*HH
 *       unix_ts  1970 起的秒数（UTC，与 NTP 同源，便于 STM32 换算任意时区）
 *       YYYY-MM-DD / HH:MM:SS   已按 CST-8（中国标准时间）换算的本地时间
 *       wday     1=周一 ... 7=周日（ISO 8601）
 *
 * WD  天气帧
 *     $WD,<temp_x10>,<rh>,<pm25>,<aqi>,<code>,<text>*HH
 *       temp_x10 温度 ×10 的整数（203 表示 20.3 ℃），避免浮点、避免负号歧义
 *       rh       相对湿度百分比整数（0-100）
 *       pm25     PM2.5 整数（-1 表示无数据）
 *       aqi      AQI 整数（-1 表示无数据）
 *       code     天气数字码，见下方 weather_code_from_text() 的映射表
 *       text     原始天气文本（UTF-8，可能含中文）
 *
 * WX  逐城天气帧（2026-10-10 新增，给 STM32 天气 app 的多城市列表用）
 *     $WX,<citykey>,<temp_x10>,<rh>,<pm25>,<aqi>,<code>,<text>*HH
 *       citykey  组帧时用的城市码原样回传（如 101210101）。
 *                ⚠ **必须回传**：STM32 是「一次只问一个城市」的，靠这个字段
 *                  才能把响应对上它当初问的那一城 —— 超时/丢帧后不会错位。
 *       其余字段与 WD 完全一致（见上）。
 *
 *      为什么新开一个帧类型而不是给 WD 加字段：WD 是「默认城市」的周期推送，
 *      桌面/控制中心都按 nf>=6 的 WD 解析；塞一个可选字段进去会让老解析
 *      在字段数变化时行为不定。WX 与 WD 并存、老逻辑一行不改。
 *
 * WF  WiFi 链路状态帧
 *     $WF,<up>,<ip>,<rssi>*HH
 *       up    1=已连接 0=未连接
 *       ip    点分十进制 IPv4；未连接时为 0.0.0.0
 *       rssi  信号强度 dBm；未连接时为 0
 *
 * RD  无线电开关状态帧（2026-10-10 新增，配合 $?RADIO 命令）
 *     $RD,<wifi>,<bt>*HH
 *       wifi  1=WiFi STA 已开启（开关意图，与是否连上无关） 0=已关闭
 *       bt    1=BT 无线电已开启 0=已关闭
 *     触发：开机初始化完成后推一次；每次 $?RADIO 命令执行后推一次；$?RD 查询也推一次。
 *     STM32 设置页的 WiFi/蓝牙两个开关直接吃这一帧，作为唯一权威来源。
 *
 * LB  回环自检帧（仅出厂自检用，STM32 侧可忽略）
 *     $LB,<n>*HH
 *
 * ---------------------------------------------------------------------------
 * STM32 侧解析要点
 * ---------------------------------------------------------------------------
 *   1. UART + DMA 循环接收，开 IDLE 中断 → 一次 IDLE 即一帧（因为以 \r\n 结尾）
 *   2. 找 '$'，读到 '*' 为止；校验 '*' 后 2 位 HEX
 *   3. 按 ',' 切分字段；字段数是定长之外的（text 可能为空），按 TYPE 分别处理
 * ============================================================================
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* 帧类型（2 字节） */
#define FRM_TIME    "DT"
#define FRM_WEATH   "WD"
#define FRM_WEATH_X "WX"   /* 逐城天气（$?WEA,<城市码> 的应答） */
#define FRM_WIFI    "WF"
#define FRM_RADIO   "RD"
#define FRM_LOOP    "LB"

/* ---- 协议版本 / 能力位（v1.3，2026-12-18）----
 * $?PING 响应的附加字段：$!RS,PING,1,<uptime_ms>,<proto>,<caps>
 *   proto = "1.3"（主.次）；caps 为十进制位图：
 *     bit0 = SPI 从机 status bit1 存活位 + 主机静默 1 s 自动把帧输出切回 UART0
 *     bit1 = 支持 #<seq> 命令序号前缀去重（重复 seq 只重放缓存的 $!RS，不重复执行） */
#define UPLINK_PROTO_VER  "1.3"
#define UPLINK_CAPS       3u

/* 单帧最大长度（含 $ * HEX \r\n 与结尾 NUL）。
   天气帧含 UTF-8 中文文本，是最长的一种。
   ⚠ WX 比 WD 多一个 9 位城市码 + 1 个逗号 = 10 字节，192 仍然够，不用改。 */
#define FRAME_MAX_LEN   192

/* 对一段字节做 XOR 校验 */
static inline uint8_t frame_xor8(const char *s, size_t n)
{
    uint8_t c = 0;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint8_t)s[i];
    }
    return c;
}

/*
 * 组帧：out = "$<type>,<body>*<HH>\r\n"
 * 校验覆盖 "<type>,<body>" 这一段。
 *
 * 返回写入的字节数（不含结尾 NUL）；<0 表示缓冲不足。
 * 注意：snprintf 在缓冲不足时返回「本该写入的长度」而非负值（C99），
 * 因此这里额外判断一次是否越界。
 */
static inline int frame_build(char *out, size_t cap, const char *type, const char *body)
{
    uint8_t c = 0;
    for (const char *p = type; *p != '\0'; p++) {
        c ^= (uint8_t)(*p);
    }
    c ^= (uint8_t)',';
    for (const char *p = body; *p != '\0'; p++) {
        c ^= (uint8_t)(*p);
    }

    int n = snprintf(out, cap, "$%s,%s*%02X\r\n", type, body, (unsigned)c);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}

/*
 * 天气文本 → 数字码。给 STM32 一个不依赖中文的判据
 * （做图标切换、判断是否下雨这类逻辑时用数字码，不要去比对中文）。
 *
 * 匹配顺序 = 数组顺序，**更具体的词必须排在前面**：
 * "雷阵雨" 要先于 "阵雨"，"暴雨" 要先于 "雨"。
 */
static inline int weather_code_from_text(const char *t)
{
    if (t == NULL || t[0] == '\0') {
        return 99;
    }
    static const struct { const char *w; int c; } map[] = {
        { "雷阵雨", 9  }, { "阵雨",   10 }, { "雨夹雪", 11 },
        { "特大暴雨", 8 }, { "大暴雨", 7  }, { "暴雨",   6  },
        { "大雨",   5  }, { "中雨",   4  }, { "小雨",   3  },
        { "暴雪",   15 }, { "大雪",   14 }, { "中雪",   13 }, { "小雪", 12 },
        { "沙尘暴", 20 }, { "扬沙",   19 }, { "浮尘",   18 },
        { "霾",     17 }, { "雾",     16 },
        { "晴间多云", 1 }, { "少云",   1  }, { "多云",   1  },
        { "晴",     0  }, { "阴",     2  },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strstr(t, map[i].w) != NULL) {
            return map[i].c;
        }
    }
    return 99;   /* 未识别 */
}
