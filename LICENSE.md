# 许可说明 / License

## 本项目原创部分

本仓库中**项目自身原创的代码与文档**（`src/`、`tools/`、`host_check/`、`ci/`、
`docs/`、`README.md`、`README_EN.md` 等）采用 **CC-BY-SA-4.0**（Creative Commons
Attribution-ShareAlike 4.0 International）许可：允许复制、修改、再分发，需署名并以相同
许可共享衍生作品。

## 第三方组件（不适用上述 CC-BY-SA-4.0，各自保留原许可）

| 组件 | 仓库位置 | 许可 | 说明 |
|---|---|---|---|
| **YMGUI**（国产 GUI 库，含 `project_Demo/phone_shell` 基础代码） | `third_party/YMGUI/` | **Apache-2.0** | 全文见 `third_party/YMGUI/LICENSE`；`extern_lib/` 下附带的演示/外部库（如 FFmpeg）按其各自的 LICENSE 文件执行 |
| **STM32H7xx HAL / LL Driver** | `third_party/STM32H7xx_HAL_Driver/` | STMicroelectronics 许可（BSD-3-Clause 风格） | 各源文件头注明 "licensed under terms that can be found in the LICENSE file / provided AS-IS" |
| **CMSIS**（Arm Cortex-M 头文件） | `third_party/CMSIS/` | **Apache-2.0** | 源文件头带 `SPDX-License-Identifier: Apache-2.0`（Arm Limited） |
| **FatFs R0.14b** | `third_party/FatFs/source/` | **FatFs License**（ChaN） | 条款见 `ff.c` 文件头（保留版权声明即可自由使用/修改/分发） |
| **BSP / SYSTEM 厂商示例代码** | `third_party/BSP/`、`third_party/SYSTEM/` | 随厂商资料提供 | 标注 Waiken-Smart 慧勤智远；使用与再分发请遵循原厂条款 |
| **bitmap 字模**（phone_shell 字形） | `third_party/YMGUI/project_Demo/phone_shell/assets/` | Bitstream Vera / DejaVu 字体许可 | 全文见 `assets/FONT_LICENSE.txt` |

## 未包含在仓库中的配套件

- **ESP32 网络/蓝牙协处理器固件**：源码在本仓库 `firmware/esp32_uplink/`（ESP-IDF v6.1，构建说明见该目录 README；协议见 `docs/ESP32_LINK_PROTOCOL.md`）；预编译镜像与真实 WiFi 凭据不入库。
- **厂商原理图 PDF**：不在本仓库内（接线结论以 `docs/HEADER_PINOUT.md` 与 README 实测表为准）。

> 再分发本仓库时，请同时保留 `third_party/YMGUI/LICENSE`、`assets/FONT_LICENSE.txt`
> 及各第三方源文件头中的版权与许可声明。
