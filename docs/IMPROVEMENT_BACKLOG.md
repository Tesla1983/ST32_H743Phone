# 改进清单（源自 2026-12-16 外部评审 + 仓库核实）

> 口径：只列经代码/仓库核实**值得做**的项；评审里“补蜂窝/浏览器/相机真实功能”“立即上 RTOS”
> 等不采纳（原因见文末）。状态随推进更新。

## P0 — 低成本、直接补短板（本轮实施）

| # | 项 | 动作 | 状态 |
|---|---|---|---|
| P0-1 | **宿主自检纳入 CI** | `host_check/ci_check_host.sh` 一键：构建宿主 → `--selftest` 全过 → 三套 UI 脚本 13 张 raw565 两遍逐字节一致；`build_host.sh`/`run_host_ui.sh` 改为按脚本定位仓库（Windows Git Bash 与 Linux CI 通用）；`.github/workflows/firmware-build.yml` 新增 `host-check` job | ✅ 已实施 |
| P0-2 | **16 App「真实 / 界面演示」矩阵** | `README.md` / `README_EN.md` 在“固件能力”下加表，明确每个 App 的数据来源与硬件依赖；同时去掉 README 里厂商原理图的本机盘符路径 | ✅ 已实施 |
| P0-3 | **LICENSE 拆分第三方许可** | `LICENSE.md` 明确：项目原创部分 CC-BY-SA-4.0；YMGUI（Apache-2.0）、STM32H7 HAL/LL、CMSIS（Apache-2.0）、FatFs（ChaN）、BSP/SYSTEM 厂商示例、DejaVu 字模各自保留原许可并列出位置 | ✅ 已实施 |
| P0-4 | **清源码残留旧板 I2C 结论** | `src/es8311.h`、`src/es8311.c`、`phone_shell/apps/{files,recorder}.c` 的“无外部上拉 / 内部 ~40 kΩ / 根治 4.7 kΩ”等旧板注释删除；严格同线数替换，固件二进制哈希不变 | ✅ 已实施（闸门 2/2 PASS） |
| P0-5 | **ESP32 链路协议参考文档** | 新增 `docs/ESP32_LINK_PROTOCOL.md`：SPI1 64B 事务格式、UART4 回退帧、命令/响应表、`$!BD` 二进制模式、BT 文件会话 2 KB 块 + CRC16 + 重传、超时/重试参数、版本兼容规则 | ✅ 已实施（文档） |

## P1 — 单独立项（需专门迭代 + 上板验证）

| # | 项 | 范围与验收 | 状态 |
|---|---|---|---|
| P1-1 | **`img_store_poll` / QSPI 擦写分片化** | 把 BMP/JPEG 导入、删除的阻塞流程改为可恢复状态机，每拍只做有限工作；保留 XIP 映射不变式；验收含导入耗时上限、动画/触摸/音频/网络并发不卡死、既有图片验收脚本回归。设计与里程碑见 `docs/IMG_IMPORT_TIME_SLICING_PLAN.md` | 📝 设计完成，实现待立项 |
| P1-2 | **ESP32 固件独立仓库 + 协议版本号** | 新板 ESP32 接上后：对端固件公开为独立仓库；`$?PING` 响应带回协议版本；两侧按 `docs/ESP32_LINK_PROTOCOL.md` 的兼容规则维护 | ⏸ 等新板 ESP32 接上 |
| P1-3 | **硬件资料归档** | 原理图/模块接线图的允许公开版本 + 硬件版本说明放入 `docs/hw_ref/`；README 引用改为仓库内文档（本机盘符路径已去） | ⏸ 待提供可分发资料 |

## 不采纳 / 暂缓（附理由）

| 建议 | 判断 |
|---|---|
| 引入 FreeRTOS / 立即大改调度 | 评审自身也未要求；先做 P1-1 协作式分片即可覆盖主要阻塞点 |
| 补蜂窝通信、网页引擎、真实相机/陀螺仪 | 属硬件与新项目，不是当前阶段改进；已在 README 矩阵中标注为界面演示 |
| 立刻拆分 `audio_out.c`/`es8311.c` 等百 KB 模块 | 等 P0-1 CI 守护到位后，随功能改动渐进拆，避免无测试保护的大重构 |
| 把项目改名/重定位为“多媒体终端” | README 已按“裸机手机原型/主体功能已上板实测”+真实/演示矩阵表述，无需改名 |

## 本轮验证记录（2026-12-16）

- `bash host_check/ci_check_host.sh` → rc=0：`phone_shell selftest: OK`；13/13 raw565、尺寸 307200、两遍逐字节一致。
- 板级重建 `cmake --build build --target ymgui-bin` → `python3 ci/check_firmware_hash.py build ci/firmware_reference.sha256` **2/2 PASS**（bin `be50b3d4…` / elf `fa664058…`，与参考一致；本轮仅改注释/脚本/文档）。
- CI：`firmware-build`（固件构建+哈希闸门）与 `host-check`（宿主自检+UI 确定性）两个 job。
