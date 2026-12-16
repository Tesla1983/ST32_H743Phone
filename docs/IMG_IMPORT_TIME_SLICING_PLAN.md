# `img_store_poll` 分片化设计（P1-1 立项文档）

> 目标：解决主循环被图库导入 / QSPI 擦写阻塞数秒的问题（`src/main.c` 注释自认
> “当前 img_store_poll 是阻塞式一次性跑完（几秒），主循环卡在里面”）。
> 本文档只给设计与验收方案；**实现另起迭代，必须上板验证**。

## 1. 现状与阻塞点

| 路径 | 位置 | 阻塞来源 | 量级 |
|---|---|---|---|
| BMP 导入 `import_bmp()` | `src/img_store.c` | 逐块 `f_lseek/f_read` + 每 4 KB 块一次 `qspi_write()`（擦 4 KB 扇区约 45 ms + 写） | 数百 KB 图 ⇒ 数秒 |
| JPEG 导入 `import_jpeg()` | `src/img_store.c` | HAL JPEG 分块解码 + 攒 4 KB 块 `qspi_write()` | 同上 |
| 删除 `img_store_delete()` | `src/img_store.c` | 循环擦 QSPI 扇区 | 数十~数百 ms/张 |
| 去重 `find_duplicate_of()` | `src/img_store.c` | XIP 读哈希/比较（CPU 密集，无擦写） | 与图片大小相关 |

`img_store_poll()` 在 `main.c` 中位于渲染/触摸之前的同一拍里跑完整个动作；
`g_img_busy=1` 期间触摸与渲染被跳过（原因：退出 XIP 映射后取字模/读词典会 BusFault）。

## 2. 目标与非目标

**目标**
- 导入/删除改成**可恢复状态机**：`img_store_poll()` 每次只推进有限工作量，尽快返回主循环；
- 保持现有正确性不变式（XIP/indirect 模式切换、CRC/去重、槽位/索引格式、返回码 `g_img_rc` 兼容）；
- 量化指标：主循环单拍最长阻塞（`g_tick_ms_max`）显著下降；导入总耗时允许略增（换响应性）。

**非目标**
- 不引入 RTOS / 多任务；
- 不改图片格式、索引结构、QSPI 命令序列；
- 不把 JPEG 硬解码改为软件解码。

## 3. 关键约束（设计必须遵守）

1. **XIP 不变式**：`qspi_write()` 前需 `qspi_exit_mmap()`，写后必须 `qspi_enter_mmap()` 才能再读 XIP（索引、字模、词典都在 XIP 上）。indirect 模式下任何 XIP 读都会 Precision BusFault（已有实测）。
2. **渲染依赖 XIP**：只要本拍内退出了映射，就不能同时渲染中文界面。
   两种可选策略：
   - **策略 A（每切片恢复映射）**：每拍只写一个块/一次擦除，切片末尾 `qspi_enter_mmap()`；之后 GUI/触摸可正常跑，下一拍再 `exit_mmap` 继续。代价是模式切换与索引重读次数增加（需要实测每次切换开销）。
   - **策略 B（按阶段让出，保持 UI 冻结但系统不卡死）**：导入期间保持 `g_img_busy=1`、跳过渲染/触摸（与现状相同），但每拍结束返回主循环，让音频、串口/SPI、网络、按键扫描继续跑；UI 上显示“导入中”。
     风险最小，但不能消除“界面冻结”，只消除“整机卡死”。
3. **文件句柄**：状态机跨拍持有 `s_fil`（`FIL`），期间其它模块不得复用同一静态 `FIL`（`import_*` 已要求独立 FIL，需检查全仓调用点）。
4. **索引 XIP 副本**：当前把索引扇区拷进 `s_blk` 后在 RAM 扫描；分片后 `s_blk` 会被输出块复用，需在状态结构里保留独立的索引副本或改为“退出映射前一次性完成索引操作”。
5. **诊断兼容**：`g_img_step/g_img_busy/g_img_out_bytes/g_img_qdiag[]/g_img_rc` 等已有验收脚本依赖，语义需保持（或新增字段而非改名）。

## 4. 状态机骨架（建议）

```c
typedef enum {
    IMP_IDLE = 0, IMP_MOUNT, IMP_OPEN, IMP_HDR, IMP_PARSE,
    IMP_ALLOC,          /* 退出映射前读取索引 */
    IMP_MAP_BACK,       /* 每切片末尾 qspi_enter_mmap()（策略 A） */
    IMP_BLOCK_PREP,     /* 读源行 → s_blk 填 RGB565 一块 */
    IMP_BLOCK_WRITE,    /* 一次 qspi_write（4 KB 块，含擦除） */
    IMP_NEXT_BLOCK,
    IMP_INDEX_WRITE,
    IMP_DEDUP,
    IMP_CLOSE, IMP_DONE, IMP_ERROR
} imp_phase_t;

static struct {
    imp_phase_t phase;
    int kind;                 /* 0=BMP 1=JPEG */
    FIL fil;                  /* 独立文件对象 */
    uint32_t k, blk, row_i;   /* 进度游标 */
    /* BMP 解析结果（src_w/h/bpp/topdown/scale/offbits/nblk/row_bytes...） */
    /* 索引/槽位（slot, slot_off, used, out_len, out_w, out_h...） */
    uint32_t budget_cyc;      /* 每次 poll 的时间预算（DWT，可在运行期 SWD 调整） */
} s_imp;
```

- `img_store_poll()`：若 phase 为 `IMP_IDLE` 则保持现有 SWD 触发协议；否则按 `budget_cyc`
  循环推进小步骤（例如每拍最多做 1 个 `qspi_write`，或 N 行 `f_read` 转换），预算耗尽即返回。
- 错误路径统一落到 `IMP_ERROR`：`enter_mmap` 兜底（与现状相同）+ `f_close` + 写 `g_img_rc`。
- 删除路径可独立做第二期：`img_store_delete` 按“一次擦一个扇区”分片，用 `g_img_del_req` 驱动。

## 5. 分阶段里程碑与验收

| 阶段 | 内容 | 验收 |
|---|---|---|
| M0 | 现状基线测量：导入 400 KB 级 BMP/JPEG、删除 1 张，记录 `g_tick_ms_max`、总耗时、UI 响应 | 记录进 `docs/DEVELOPMENT_LOG.md` |
| M1 | 策略 B：把 BMP 导入改为跨拍状态机（每拍 1 个 `qspi_write`），保持 UI 冻结但主循环返回 | 导入结果与旧路径**逐字节相同**（`g_img_consumed`/槽位/像素对比）；`g_tick_ms_max` 从数千 ms 降到约一个块（~50 ms 级）；`img_check.py`/`files_check.py` 回归通过 |
| M2 | JPEG 导入同样分片（解码块 + 写块拆分） | 相册 JPEG 用例回归；RAM 增量 ≤ 1 KB |
| M3 | 策略 A：每切片末尾恢复 `enter_mmap`，让触摸/渲染在导入期间可继续（重点实测模式切换开销与 XIP 稳定性） | 100 次切换无 BusFault；导入期间 UI 可滚动；单拍 ≤ 预算 |
| M4 | 删除路径分片 | 删除大图不再造成秒级卡顿；空洞复用/去重回归 |
| M5 | 拍耗时预算/统计暴露（`g_img_poll_max_ms` 等）并纳入验收脚本 | 新诊断量可被 `tools/` 脚本读取 |

## 6. 风险与回退

- **XIP 读引发的 BusFault**：任何 `exit_mmap` 之后、`enter_mmap` 之前的代码路径禁止读 XIP
  （包括编译器可能生成的常量表/字符串——当前文件同模式已规避；新代码需复核）。
- **跨拍状态暴露给 OS 侧中断**：音频/网络路径若访问 XIP（如状态文字/字体），在策略 A 下
  需确保它们只在 `mmap` 恢复后的拍内运行（主循环顺序天然满足；中断回调不得读 XIP）。
- **回退开关**：保留编译期/运行期回退（如 `g_img_slice_en=0` 走旧阻塞实现），板端异常时可一键退回。


---

## 7. 实施结果（2026-12-16）

**状态：已实施并上板验收通过。** 实际实现选型与上文的对应关系：

| 设计项 | 实际落地 |
|---|---|
| 策略 | 采用**策略 A（每切片恢复映射）**：`img_store_poll` 每次推进一步后必调 `qspi_enter_mmap()`，`main.c` 去掉 `g_img_busy` 对渲染/触摸的门闩，只读 Gallery 访问器放行；删除/清空/新导入写路径仍按 busy 拒绝 |
| M1 BMP 分片 | `bmp_begin()` + 每拍 1 块 `bmp_step()`（读源行→转 RGB565→4 KB `qspi_write`）+ `bmp_finish()`；局部变量搬入 `.bss` 的 `ImgSlice_t s_is`（不能放 `.bss_img` NOLOAD：暖复位不清零） |
| M2 JPEG 分片 | 用 `HAL_JPEG_Pause/Resume`：ISR 回调只置 `paused_in/paused_out` 并暂停对应 FIFO；`jpeg_step()` 在主循环里补输入块（`jpeg_read_aligned`）、按行转码 s_jyuv 并写 4 KB 块；尾部残留块复用同一路径；超时 8 s |
| M3 并发 UI | 每拍渲染/触摸照常；新增 `g_img_busy_ticks / g_img_busy_refr` 留证 |
| M4 删除 | 保持同步：单张删除只写 16 B 索引（至多一次扇区擦除 ~45 ms），耗时记入 `g_img_slice_ms_max` |
| M5 诊断 | 新增 `g_img_slices / g_img_slice_ms_max / g_img_slice_cyc_max / g_img_last_slices / g_img_state` |

**实测**（最终固件 bin `21aef597…` / elf `66870684…`，`text 1,693,332` / FLASH 1,697,828 B 80.96%）：

- `tools/img_slice_check.py`（192×128 BMP 带时变色块，强制真实擦写）：14 拍；单切片最大 **48~57 ms**；`g_tick_ms_max` **50~58 ms**（旧阻塞实现同图在单拍内跑完 ~1 s）；导入期间 `g_img_busy_ticks=13`、`g_img_busy_refr=13`；XIP 读回像素失配 0；重复导入 rc=17 且条目数不变。
- JPEG：240×180（37 拍）与 284×230（51 拍）像素判定 OK（平坦区平均误差 2.72~2.73、超差 0）；超限 328×200 → rc=7；最坏切片 54~98 ms（单扇区擦写波动）。
- 导入期间触摸：注入桌面横滑，`home_index 0→1`、`g_img_busy_ticks/refr=36/36`、`g_fault=0`。
- 回归：`img_check.py` PASS、`files_check.py` PASS（清空图库后，避免去重 rc=17 干扰）、`gallery_shot.py` 修正「下一张」坐标后目视通过、宿主 `--selftest` 仍 0 失败。

**遗留注意**：`img_store_poll` 的**任一返回路径都必须先 `qspi_enter_mmap()`**（`img_store_poll` 外层已做兜底调用）；新增状态字段不要放进 `.bss_img`（NOLOAD，暖复位不清零）；`gallery_shot.py` 等测试脚本的按钮坐标需随 UI 布局同步（本轮已修 `NEXT_XY=(62,426)`）。
