# CH340 一键下载电路极性实测复盘（2026-11-01）

> 背景：H743 RNG 固件烧录后 PING 一直无响应，排查数小时后定位到**两个叠加的坑**。
> 本文记录**实测钉死的极性**与 pyserial 的 API 陷阱，供后续工具脚本直接引用。

---

## 1. 结论先行：实测极性（与原理图反推相反！）

CH340 一键下载电路（DTR→BOOT0、RTS→NRST，经反相管）：

| pyserial 状态 | 实测效果 |
| --- | --- |
| `dtr=True`  | **BOOT0 低 = 正常固件运行态**（实测：此态回 `$!PONG`）|
| `dtr=False` | 芯片停在 bootloader / 无响应（实测：PING 无应答）|
| `rts=True`  | NRST 低 = **复位** |
| `rts=False` | NRST 高 = 运行 |

**重要**：早期 `flash_cube.py` 注释里"`dtr=True`→BOOT0 高(bootloader)"是从原理图反推的，
**实测恰好相反**。所有早期工具用 `dtr=False` 探测 → 芯片一直停在 bootloader → PING 永远无响应。

> ⚠️ 注意：这块板用户曾手动短接 BOOT0→3.3V 进 DFU。若 BOOT0 仍短接在高电平，
> 无论 DTR 怎么设芯片都会进 bootloader。**验收前先确认 P2-5(BOOT0) 没有短接 3.3V。**

## 2. pyserial `read_until` 的 API 陷阱

```python
ser.read_until(b"\r\n", 2.0)   # ❌ 第二参是 size(最大读入字节数)，不是超时！
                               # 只会读 2 字节，永远匹配不到 $!PONG（收到 b'NG' 就是这个原因）
ser.read_until(b"\r\n")        # ✅ 只给 expected，靠构造时 timeout 参数控制等待
```

早期 `h743_rng.py` 全用 `read_until(b"\r\n", 2.0)` → 每次只读 2 字节 → 永远判定"未找到"。

## 3. 另一个大坑：`probe-rs download` 烧录后不自动运行

`probe-rs download`（含 `--verify`）烧录成功后**不会让内核运行新固件**（无 `--run` 选项，
会停在复位/停滞态）。之前 `g_loop_count=0`、PING 无响应的部分原因即在此：
烧录后从未真正运行过固件。`probe-rs reset` 默认带 **reset-catch**（halt 在复位向量），
也不等于"运行"。真正让内核自由跑的办法：

```bash
# 用 gdb 服务器 + continue（异步）放行内核
probe-rs gdb --chip STM32H743VITx --probe 0416:5021 build/ymgui-h743.elf &
arm-none-eabi-gdb -batch \
  -ex "target extended-remote localhost:1337" \
  -ex "monitor reset halt" \
  -ex "continue &" \
  -ex "shell sleep 30" \
  -ex "interrupt" \
  build/ymgui-h743.elf
```

但对本板，**用 CH340 一键下载舞步（`dtr=True` + `rts` 脉冲释放）即可让芯片从 flash 冷启动**，
不需要 SWD。

## 4. 已验证的完整验收路径

```bash
PY=/c/Users/Administrator/AppData/Local/Programs/Python/Python312/python.exe
# 端到端：PING 识别 + 拉 64 字节真随机（hex）
"$PY" tools/h743_rng.py 64 --hex
# 统计验收：拉 1,000,000 字节做 单比特/卡方/串行相关 三项检验
"$PY" tools/rng_health.py --bytes 1000000
```

工具脚本（`h743_rng.py`）内的正确逻辑：
1. 打开串口（默认 `dtr=True, rts=True` → 会复位芯片 + BOOT0 低）；
2. 显式 `dtr=True`（保持 BOOT0 低）+ `rts=False`（释放复位）；
3. **等 ~25s**（固件含 QSPI 字库校验，启动期间不响应命令）；
4. `read_until(b"\r\n")`（不带 size！）匹配 `$!PONG`。

## 5. 历史教训汇总（别再重复）

- ❌ 原理图反推极性就动手 → 实测钉死极性后再写工具；
- ❌ `read_until` 第二参当超时用 → 查 pyserial 文档：那是 size；
- ❌ `probe-rs download` 后以为固件在跑 → 烧录后需显式复位放行（CH340 舞步即可）；
- ❌ `probe-rs reset` 后以为内核在跑 → 默认 reset-catch，需 continue；
- ❌ 用 SWD 读 RAM 变量判断"固件是否运行" → `probe-rs read` 本身会 halt 内核，
  读数可能是停滞态残留；`g_boot_magic` 是 RAM 变量，复位不清零，**不可作为运行证据**。
