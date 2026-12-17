# ESP-IDF v6.0.3 环境变量 —— 供 source 使用
#
# 为什么不用官方 export.sh / export.ps1？
# ----------------------------------------------------------------------------
# 本机的 shell 子进程环境被沙箱裁剪：直接 source 官方导出脚本，或走 PowerShell 的
# IDF 激活脚本，都会出现「父会话 PATH 正确、子进程 PATH 被剥离」，症状是 cmake 报：
#   The CMAKE_C_COMPILER: xtensa-esp32-elf-gcc
#   is not a full path and was not found in the PATH.
# 而 Bash 里 `export` 的变量能正确传给子进程，所以这里统一显式 export。
#
# 用法：  source tools/idf_env.sh

export IDF_PATH='E:\esp\.espressif\v6.1\esp-idf'
export IDF_TOOLS_PATH='C:\Espressif\tools'
export ESP_ROM_ELF_DIR='C:\Espressif\tools\esp-rom-elfs\20241011'
export IDF_PYTHON_ENV_PATH='C:\Espressif\tools\python\v6.1\venv'

# 官方格式是「主.次」（v6.0.3 → "6.0"），见 tools/idf_tools.py 的 get_idf_version()
# 与 tools/activate.py。"6.0" 与 EIM 生成的激活脚本取值一致。
# 缺了它，组件管理器会在 Version.coerce(None) 上抛 TypeError。
export ESP_IDF_VERSION='6.1'

# ⚠️⚠️ 必须让 MSYSTEM 不在子进程环境里，否则 idf.py 会「静默空转」 ⚠️⚠️
# ESP-IDF v6.0.3 的 tools/idf.py 结尾：
#
#     if __name__ == '__main__':
#         try:
#             if 'MSYSTEM' in os.environ:
#                 print_warning('MSys/Mingw is no longer supported. ...')
#             elif os.name == 'posix' and not _valid_unicode_config():
#                 ...
#             else:
#                 main()          # <-- main() 只在这个 else 分支里被调用
#         except FatalError as e:
#             ...
#
# 只要环境里存在 MSYSTEM 这个**键**（哪怕是空串），就只打印警告、永不调用 main()，
# 然后以退出码 0 静默结束 —— build/flash 全部静默失效。
#
# 而且本机沙箱会向每个子进程**回注** MSYSTEM=MINGW64：
#   `unset MSYSTEM` 与 `env -u MSYSTEM` 都无效，`export MSYSTEM=` 也无效
#   （空串仍然是「键存在」，判断照样命中第一个分支）。
# 所以这里不靠环境变量，改用 tools/idf_wrapper.py —— 它在导入 idf.py 之前
# 直接从 os.environ 里把该键删掉。**所有 idf.py 调用都必须经由这个包装器。**

# 完备工具链 PATH（cmake / ninja / ccache / 交叉编译器 / IDF 自带 python）
export PATH="/c/Espressif/tools/ccache/4.12.1/ccache-4.12.1-windows-x86_64:/c/Espressif/tools/cmake/4.0.3/bin:/c/Espressif/tools/esp32ulp-elf/2.38_20240113/esp32ulp-elf/bin:/c/Espressif/tools/idf-exe/1.0.3:/c/Espressif/tools/xtensa-esp-elf/esp-15.2.0_20251204/xtensa-esp-elf/bin:/c/Espressif/tools/ninja/1.12.1:/c/Espressif/tools/python/v6.1/venv/Scripts:$PATH"

# 常用路径（POSIX 形式，供 bash 调用；MSYS 会自动转成 Windows 形式传给子进程）
export IDF_PY_UNIX='/c/Espressif/tools/python/v6.1/venv/Scripts/python.exe'
export IDFPY_UNIX='/e/esp/.espressif/v6.1/esp-idf/tools/idf.py'
# 用本脚本自身的位置推导包装器路径，避免依赖当前工作目录
export IDF_WRAPPER_UNIX="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/idf_wrapper.py"

# 统一入口：等价于 idf.py，但会绕开上面的 MSYSTEM 陷阱
idf() {
    "$IDF_PY_UNIX" "$IDF_WRAPPER_UNIX" "$@"
}
