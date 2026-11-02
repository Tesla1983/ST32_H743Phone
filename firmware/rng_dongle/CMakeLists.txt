# ===========================================================================
# RNG 最小固件（rng_dongle）—— 独立 CMake 工程，与 GUI 固件共用同一套源码/工具链
#
# 用法（在 ymgui-h743 根目录执行）：
#   cmake -S firmware/rng_dongle -B build-dongle -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/arm-none-eabi.cmake
#   cmake --build build-dongle
#
# 产物：build-dongle/rng_dongle.bin（约 30 KB）+ .elf/.map
#
# 设计取舍：
#   · 直接复用 ${ROOT}/src/rng_service.c 与 ${ROOT}/src/startup_gcc.s，
#     协议与中断向量表不另写一份，避免"两份固件协议悄悄漂移"；
#   · 用自己的 stm32h743_dongle.ld（主脚本里的 EXTERN(GUI ISR) 会链接失败）；
#   · 用本目录 include/ 下的 SYSTEM/usart/usart.h 垫片顶掉 vendor 头，
#     从而不必编 vendor 的 usart.c（HAL 句柄 + printf 重定向 + 200 B 缓冲）；
#   · 不链接任何 HAL .c：rng_service.c 只用 HAL 的**宏**（__HAL_RCC_*），
#     不用 HAL 函数，所以 HAL 只出现在头文件搜索路径里。
# ===========================================================================

cmake_minimum_required(VERSION 3.20)
project(rng_dongle C ASM)

get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(TP "${ROOT}/third_party")

add_compile_options(-O2 -Wall -Wno-unused-parameter)
add_compile_definitions(USE_HAL_DRIVER STM32H743xx)

include_directories(
	${CMAKE_CURRENT_SOURCE_DIR}/include      # 垫片优先：SYSTEM/usart/usart.h
	${ROOT}/src                              # rng_service.h / stm32h7xx_hal_conf.h
	${TP}/CMSIS/Device/ST/STM32H7xx/Include
	${TP}/CMSIS/Include
	${TP}/STM32H7xx_HAL_Driver/Inc
)

add_executable(rng_dongle.elf
	src/main_dongle.c
	${ROOT}/src/rng_service.c
	${ROOT}/src/startup_gcc.s
	${TP}/CMSIS/Device/ST/STM32H7xx/Source/Templates/system_stm32h7xx.c
)

set(DONGLE_LD "${CMAKE_CURRENT_SOURCE_DIR}/stm32h743_dongle.ld")

target_link_options(rng_dongle.elf PRIVATE
	-T${DONGLE_LD}
	-Wl,--gc-sections
	-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/rng_dongle.map
	-Wl,--print-memory-usage
	--specs=nano.specs
	--specs=nosys.specs
)

# 改链接脚本必须触发重链（与主工程同一个坑，见根 CMakeLists 的注释）
set_target_properties(rng_dongle.elf PROPERTIES LINK_DEPENDS ${DONGLE_LD})

add_custom_command(TARGET rng_dongle.elf POST_BUILD
	COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:rng_dongle.elf>
	        ${CMAKE_CURRENT_BINARY_DIR}/rng_dongle.bin
	COMMAND ${CMAKE_SIZE} $<TARGET_FILE:rng_dongle.elf>
	COMMENT "生成 rng_dongle.bin"
)
