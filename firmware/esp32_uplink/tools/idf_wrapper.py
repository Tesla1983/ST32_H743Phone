#!/usr/bin/env python3
r"""
以正确的环境调用真正的 idf.py —— 本机环境专用的小包装器。

为什么需要它
============================================================================
本机的 shell 沙箱会向**每一个子进程**回注 MSYSTEM=MINGW64。实测：
  - `unset MSYSTEM`        → 子进程里它又回来了
  - `env -u MSYSTEM`       → 子进程里它又回来了
  - `export MSYSTEM=`      → 子进程里是 ''，但 `'MSYSTEM' in os.environ` 依然为 True

而 ESP-IDF v6.0.3 的 tools/idf.py 结尾是这样写的：

    if __name__ == '__main__':
        try:
            if 'MSYSTEM' in os.environ:
                print_warning('MSys/Mingw is no longer supported. ...')
            elif os.name == 'posix' and not _valid_unicode_config():
                ...
            else:
                main()          # <-- main() 只在这个 else 分支里被调用
        except FatalError as e:
            ...

也就是说：只要环境里存在 MSYSTEM 这个**键**（哪怕是空串），
idf.py 就只打印一行警告、**永远不会调用 main()**，
然后以退出码 0 静默结束 —— build / flash 全都静默失效，极难察觉。

本包装器在导入 idf.py 之前把 MSYSTEM 从 os.environ 中删掉，
使流程能正常走到 main()。不修改 ESP-IDF 安装目录里的任何文件。

用法（等价于 idf.py 的参数）：
    python tools/idf_wrapper.py build
    python tools/idf_wrapper.py -p COM8 flash
"""

import os
import runpy
import sys

IDF_PY = r"E:\esp\.espressif\v6.1\esp-idf\tools\idf.py"


def main() -> int:
    if not os.path.isfile(IDF_PY):
        sys.stderr.write(f"找不到 idf.py: {IDF_PY}\n")
        return 1

    # 关键一步：把会让 idf.py 走进"只警告不干活"分支的变量摘掉
    os.environ.pop("MSYSTEM", None)
    os.environ.pop("MSYS", None)

    # 直接 `python idf.py` 时，解释器会把脚本所在目录放到 sys.path[0]，
    # idf.py 正是靠这一点去 import 同目录的 python_version_checker / idf_tools 等模块。
    # runpy.run_path() 不会做这件事，所以必须手动补上。
    sys.path.insert(0, os.path.dirname(IDF_PY))

    # idf.py 以 argv 解析子命令，这里保持原样转发
    sys.argv = ["idf.py"] + sys.argv[1:]

    runpy.run_path(IDF_PY, run_name="__main__")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
