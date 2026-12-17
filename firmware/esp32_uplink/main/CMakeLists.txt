# main 组件
#
# PRIV_REQUIRES：只在 .c 内部使用、不暴露在公共头文件里的组件依赖。
#   esp_wifi / esp_event / esp_netif / nvs_flash / esp_timer / esp_common —— 原有
#   esp_http_client                                                      —— 天气拉取
#   esp_driver_uart                                                      —— UART2 上行
#
# 说明：esp_netif_sntp 属于 esp_netif 组件（其 CMakeLists 中已含
#       lwip/esp_netif_sntp.c），故无需单独列出。

idf_component_register(
    SRCS "wifi_sta.c"
         "uplink_uart.c"
         "uplink_cmd.c"
         "time_weather.c"
         # VSPI(SPI3_HOST) 从机 —— 配合 STM32 SPI1 主的链路自检（2026-10-10）。
         # 独立于 UART 上行链路：业务帧仍走 UART，这里只是实测 SPI 通路与可达速率。
         "spi_link.c"
         # 蓝牙无线电运行时开关（P1）：仅开/关 BT，不含 SPP 收文件。
         "bt_radio.c"
         # 蓝牙文件接收（P3，2026-10-10）：SPP 服务端 + 文件接收会话。
         #   bt_spp.c  —— 经典蓝牙 SPP Server：手机连上来发字节流
         #   bt_file.c —— 把字节流组织成"STM32 可按序号分块拉取"的会话（含重传缓存）
         "bt_spp.c"
         "bt_file.c"
    INCLUDE_DIRS "."
    # esp_driver_spi —— driver/spi_slave.h（spi_slave_initialize/queue_trans/get_trans_result）
    # bt —— 经典蓝牙（SPP 接收文件 + 运行时 BT 无线电开关，2026-10-10 P0）。
    #   ⚠ 工程开 MINIMAL_BUILD，必须显式依赖 bt 它才进构建、其 Kconfig 才加载、
    #      sdkconfig(.defaults) 里的 CONFIG_BT_* 才不是 "unknown" 而被丢弃。
    PRIV_REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_timer esp_common
                  esp_http_client esp_driver_uart esp_driver_gpio esp_driver_spi bt
)
