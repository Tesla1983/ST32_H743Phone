#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
rng_health.py — 拉取大量 H743 硬件 RNG 数据做统计验收。

测试项：
  1) 单比特频数（monobit）：1 的个数应 ≈ 总比特数/2，z 分数 |z|<3.3 通过。
  2) 字节分布卡方：256 个字节值出现频数 χ²，df=255，0.01 临界≈310.5，通过则 χ²<310.5。
  3) 相邻字节串行相关：r 应接近 0（|r|<0.01 通过）。

用法：
    python rng_health.py                  # 默认拉 1,000,000 字节
    python rng_health.py --bytes 2000000  # 拉 2MB
    python rng_health.py --port COM9
"""
import sys
import os
import math
import argparse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import h743_rng as rngmod


def pull(total, chunk=1024):
    rng = rngmod.H743RNG()
    try:
        data = bytearray()
        pulled = 0
        while pulled < total:
            n = min(chunk, total - pulled, rngmod.REQ_CAP)
            data.extend(rng.read(n))
            pulled += n
            if (pulled // chunk) % 20 == 0:
                sys.stderr.write("\r已拉取 %d / %d 字节" % (pulled, total))
                sys.stderr.flush()
        sys.stderr.write("\n")
        return bytes(data)
    finally:
        rng.close()


def monobit(b):
    ones = 0
    for byte in b:
        ones += bin(byte).count("1")
    n = len(b) * 8
    s = ones - (n - ones)
    z = s / math.sqrt(n)
    return ones, n, z


def byte_chisq(b):
    n = len(b)
    exp = n / 256.0
    cnt = [0] * 256
    for byte in b:
        cnt[byte] += 1
    chi = sum((c - exp) ** 2 / exp for c in cnt)
    return chi


def serial_corr(b):
    n = len(b) - 1
    if n <= 0:
        return 0.0
    mean = 127.5
    var = (256.0 * 256.0 - 1.0) / 12.0
    sxy = 0.0
    sxx = 0.0
    for i in range(n):
        d = b[i] - mean
        sxx += d * d
        sxy += d * (b[i + 1] - mean)
    if sxx == 0:
        return 0.0
    return sxy / sxx


def main():
    ap = argparse.ArgumentParser(description="H743 硬件 RNG 统计验收")
    ap.add_argument("--bytes", type=int, default=1_000_000)
    ap.add_argument("--port", default=None)
    args = ap.parse_args()

    data = pull(args.bytes)
    ones, n, z = monobit(data)
    chi = byte_chisq(data)
    r = serial_corr(data)

    print("=== H743 硬件 RNG 统计验收 ===")
    print("样本量 : %d 字节 (%d bits)" % (len(data), len(data) * 8))
    print("单比特频数 : 1的个数=%d / %d, 比例=%.5f, z=%.3f  (|z|<3.3 通过)" % (ones, n, ones / n, z))
    print("字节分布卡方 : χ²=%.2f, df=255, 临界(0.01)=310.5, 临界(0.05)=293.2 -> %s"
          % (chi, "PASS" if chi < 310.5 else "FAIL"))
    print("相邻字节串行相关 : r=%.5f  (接近0通过)" % r)

    ok = (abs(z) < 3.3) and (chi < 310.5) and (abs(r) < 0.01)
    print("总判定 : %s" % ("PASS" if ok else "FAIL"))
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
