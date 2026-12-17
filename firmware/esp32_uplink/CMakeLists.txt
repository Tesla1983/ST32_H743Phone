# ESP32 WiFi Station —— 顶层工程文件
#
# 目标芯片 : ESP32 (ESP32-D0WD-V3)
# 框架     : ESP-IDF v6.0.3
#
# 下面两行顺序固定，不可调换（ESP-IDF 工程模板要求）

cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# 只编译 main 及其依赖，缩小固件体积
idf_build_set_property(MINIMAL_BUILD ON)

project(esp32_com8_wifi)
