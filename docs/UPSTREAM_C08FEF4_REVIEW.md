# 上游 YMGUI 更新可行性报告与实施计划

- 报告对象：上游 `Yao-Mi/YMGUI` 自本项目 pin 点之后的更新
- 对比基线：本仓库 `third_party/YMGUI` 快照 = 上游 `665f1bb`（2026-09-29 提交，2026-10-03 入库）
- 上游最新：`master` = `c90cc88`（2026-10-08），此后无新提交（上游已休眠约 2 个月）
- 依据来源：GitHub commit API 文件清单、`docs/AT32_PORT_REVIEW.md` 全文、`YMGUI_ScaleBilinear.h`/`YMGUI_TouchGesture.h`/`YMGUI_StagedFlush.h` 原文、本仓库源码实测
- 日期：2026-12-14

---

## 0. 一句话结论

上游这批更新**不是新功能，而是把另一个 MCU 移植工程（AT32 / ARMCC / FMC 类）的实机经验回灌进库**。其中 **1 个提交（`c08fef4`）** 有价值，另外 2 个与本项目无关。

**建议：挑件吸收，绝不整体合并。** 采纳 2 项（文档+差异基线、脏区 int16 溢出修复审查）、有条件采纳 1 项（双线性缩放用于显示侧）、暂缓 6 项、不采纳 4 项。理由见 §4、§5。

---

## 1. 本项目现状基线（筛选的事实依据）

| 指标 | 当前实测值 | 来源/说明 |
|---|---|---|
| FLASH 占用 | **1,693,420 B / 2,097,152 B ≈ 80.7%** | `text 1,688,932 + data 4,488`，`arm-none-eabi-size` |
| heap0（DTCM） | 峰值 ≈35.7 KB / 43.1 KB，**余量 ≈7.4 KB** | `g_h0` 统计；DTCM 的 `.bss` 与 heap0 抢同一块 |
| heap1（AXI SRAM） | 峰值 ≈87 KB / 204 KB，**余量 ≈117 KB** | `linker/stm32h743vit6.ld` 注释 |
| 渲染 band | `DRAW_BAND_ROWS=32`，第二块 band 20,480 B 在 SRAM3 | `src/ymgui_port.c:145-161` |
| 全帧镜像 | 300 KB，**仅在 `YMGUI_PORT_FRAME_MIRROR=ON` 时启用**（默认关） | `CMakeLists.txt` |
| 刷屏通路 | band → **DMA1_Stream1 MEM2MEM** → FMC 8080 → ST7796；整屏 flush 7.68 ms ≈130 FPS（总线地板，面板 `tWRL≥19 ns`） | `src/ymgui_port.c:186-235`、`docs/RENDER_OPT_FEASIBILITY.md` |
| 渲染基准 | P0+P1 把满负载整帧 62.22 → **21.64 ms（2.88×）**；P1-3（ribbon 不透明，默认关）再 −5 ms | `docs/RENDER_OPT_FEASIBILITY.md` |
| 相册存储/显示 | RGB565 存 W25Q128，**`GYimg.data` 直接指向 XIP 地址 `0x9000_0000+off`，零 RAM 显示** | `apps/gallery.c:13-14,61-67`、`src/img_store.c` |
| 相册尺寸上限 | **≤320×320**，超限直接拒收（理由：硬件 JPEG 不能缩放） | `src/img_store.c:798-801` |
| 相册缩放 | **无**（`gallery.c` 无 zoom/scale/pinch） | 本次 grep 确认 |
| 触摸 | **单点**：`gt9xxx_scan()` 只取 `tp_dev.x[0]/y[0]`，注入 `YMGUI_Inject_Pointer(x,y,1)`；抖动用 `TP_UP_CONFIRM=2` + 空闲心跳兜底 | `src/touch_port.c:280-300`、`YMGUI_Hal.h:71` |
| 多点能力 | 芯片层**已解析多点**（`gt9xxx.c` 填 `tp_dev.x[i]`），但未上报、库也无多点注入 API | `third_party/BSP/TOUCH/gt9xxx.c:204-231` |
| 字模/资源 | XIP 区**故意设为 NOT_CACHEABLE**（实测：改可缓存对帧率零收益）；无字模解码缓存 | `src/qspi_port.c:584-590` |
| 文字成本 | 整帧文字 ≈2.4~2.6 ms（`blitGlyph` 优化仅 7%） | `docs/RENDER_OPT_FEASIBILITY.md` P1-4 |
| 本地侵入式改动 | 相对上游**改 38 文件 + 新增 5 文件**（含 `YMGUI_Mem.c` 重写、`DrawPx.h` 内联、`DrawFill/DrawArc/DrawImg/DrawText` 优化、`Invalidate`、`Event`、`EditView/TextInput`、`phone_shell/*`） | `third_party/YMGUI/VENDOR_NOTE.md` |
| 现有验证手段 | 主机无头构建 `host_check/build_host.sh` + `raw565_to_png.py`（逐字节/png 对拍）；板上 SWD：`tools/frame_grab.py`、`gallery_shot.py`、`scroll_shot.py`、`verify_board_image.py`、`flash_and_verify.py`、`bench.py`、`ime_bench.py` | `host_check/`、`tools/` |

---

## 2. 上游更新清单

| commit | 日期 | 内容 | 与本项目关系 |
|---|---|---|---|
| `c08fef4` | 2026-10-08 | 移植回流：脏区/渲染优化、内存与资源管理、文字操作、完整触摸帧、无 SDL 平台接入（**60 文件 +4487/−995**） | **核心，逐项筛选** |
| `4b78c7a` | 2026-10-08 | SDK：双色深**预编译库** | 无关（本项目源码构建，不用预编译包） |
| `c90cc88` | 2026-10-08 | 视频回流：遮罩、帧缓冲、同步发送 | 无关（视频功能未启用） |

### `c08fef4` 的 60 个文件，按冲突性分两类

**A. 新增独立文件（未与我们重叠，可直接评估引入）**
`CONFIG/YMGUI_Arena.c/.h`、`CORE/YMGUI_FontCache.c/.h`、`CORE/YMGUI_ScaleBilinear.h`、`HAL/YMGUI_Bus.c/.h`、`HAL/YMGUI_Resource.c/.h`、`HAL/YMGUI_StagedFlush.c/.h`、`WIDGET/YMGUI_TextActions.c/.h`、`COMMON/MATH/YMGUI_TouchGesture.h`、`phone_shell/phone_runtime.h`、`tests/test_port.c`、`tests/test_port_support.c`、`tests/test_portable.c`、`docs/AT32_PORT_REVIEW.md`

**B. 与我们已打补丁的文件重叠（务必手工吸收，禁止整体覆盖）**
`YMGUI_Invalidate.c`(+319/−76)、`phone_shell.c`(+542/−113)、`DrawText.c`(+154/−79)、`DrawFill.c`(+87/−29)、`DrawImg.c`(+71/−31)、`EditView.c`(+16/−4)、`TextInput.c`(+20/−6)、`phone_ime.c`(+66/−2)、`phone_ui.c`(+16/−1)、`YMGUI_Mem.h`(+3/−2)、`YMGUI_Hal.c/.h`(+144/−42)

---

## 3. 筛选依据（判定准则）

一项更新要「采纳」，必须同时满足：

1. **对症**：直接对应本项目已记录的痛点或潜在缺陷（不是"看起来有用"）。
2. **可量**：预期收益能用现有手段量化（帧耗时 / RAM / FLASH / 逐字节一致），不是主观"更快"。
3. **适配**：不需要推翻已成立的约束（DTCM/heap0 平衡、XIP 零 RAM、单点触摸、2.88× 基准）。
4. **可回滚**：能以独立文件或独立开关引入，失败可退回，不污染已验证的渲染内核。

只要违反 1~4 任一条 ⇒ 暂缓或不采纳。

---

## 4. 逐项筛选与结论

> 判定栏：**采纳** / **暂缓**（有条件，列出触发条件）/ **不采纳**

### A1. `CORE/YMGUI_ScaleBilinear.h`（双线性缩放）——✅ 采纳（显示侧）

- **内容**：纯 `static inline`，呼叫方提供轴表（`GYScaleAxis`），中心采样、边界钳制、8 位小数、**零分配零浮点**；另附最近邻版本。
- **筛选依据**：相册当前**没有任何缩放**，且 `GYimg.data` 是指向 XIP 的 `const GYpx*`——缩放器正好吃 `const GYpx*`，**可直接在 XIP 上缩放，不需把整图搬进 RAM**，天然契合我们"零 RAM 显示"约束。
- **预期收益**：①不同宽高比图片按 letterbox 自适应预览（现在只能原尺寸贴）；②为后续"放宽 320 上限"的**显示侧**打基础；③轴表可复用（同尺寸共用）。
- **影响范围**：仅 `apps/gallery.c` 的绘制回调 + 一个轴表缓存；**不碰** YMGUI 渲染内核。
- **适配性**：高。不改 ABI，不改内存分配器。
- **成本**：**2~3 人日**（引入 + 轴表缓存 + gallery 预览适配 + host 对拍 + 上板验证）。轴表按 320 宽约 3.4 KB（上游文档记 3456 B），放 SRAM2/静态。
- **风险**：低。唯一注意点：源 stride 必须覆盖宽度；XIP 读放大（双线性每输出像素读 4 个源像素 ⇒ 约 4× AHB 事务），需实测帧耗是否可接受。
- **依赖**：无（不依赖多点触摸）。

### A2. `YMGUI_Invalidate.c` 中的「窄脏区配整屏 buffer 的 int16 溢出修复」——✅ 采纳（只修该缺陷，不整体替换）

- **内容**：上游把 band 行数**先以 uint32 钳制再转 int16**，防溢出；另含"合并前屏幕裁剪、祖先可见性裁剪、动画属性未变不标脏"。
- **筛选依据**：我们 `Invalidate` 是自己的实现，而 320×480=153,600 已**远超 int16 上限 32767**——凡是用 int16 承载 `y*W` 或行数的地方都属**同类潜在缺陷**。这是正确性问题，不是性能问题，优先级高于任何优化。
- **预期收益**：消除潜在脏区越界/漏刷（隐蔽、偶发、难查）；顺带修正裁剪语义。
- **影响范围**：`YMGUI/GUI/YMGUI_Invalidate.c`（我们已改，需**逐段对比**，只搬溢出钳制与裁剪修正，保留我们自己的脏区策略）。
- **适配性**：中。需逐函数比对，不能打补丁式覆盖。
- **成本**：**1~2 人日**（先做静态审查定位我们是否有同类 int16 承载，再最小修正 + host 对拍）。
- **风险**：中低。改脏区逻辑易引入"漏刷/多刷"，必须用 host 逐字节对拍 + 板上目视双重验证。
- **依赖**：需先取得上游该文件 diff（见 §6 阶段 0）。

### A3. `HAL/YMGUI_StagedFlush`（分块发送）——⏸ 暂缓

- **内容**：把一次区域发送切成若干块经 staging 缓冲发出，后端回调须**完成或中止 DMA 后再返回**。
- **筛选依据**：我们的 band→DMA1→FMC 已跑在总线地板（7.68 ms），StagedFlush 只是"分块 + 契约"，**不提升上限**。
- **触发条件**：当我们**要改刷新通路**（如换 DMA 突发、加双缓冲、接 RGB 屏）时一并引入，作为契约层。现在引入是纯重构，无收益。
- **成本/风险**：如引入约 1~2 人日；风险中（动刷新=动全局）。

### A4. `HAL/YMGUI_Resource`、`HAL/YMGUI_Bus`——⏸ 暂缓

- **依据**：Resource 解决"外存资源读写后端"，我们已有 FatFs + `qspi_port` 的 XIP/indirect 双模；Bus 解决"LCD/worker 所有权"，我们是单线程裸机主循环，不存在抢占。
- **触发条件**：若将来引入第二个渲染上下文（后台 worker 渲染）或更换显示后端。

### A5. `CONFIG/YMGUI_Arena`（区分配器）——❌ 不采纳

- **依据**：我们已有 `board_alloc.c` 的**双档静态堆 + 峰值统计 `g_h0/g_h1` + 故障快照**，且 DTCM `.bss` 与 heap0 的边界是**实测调出来的**（曾因 8 KB 缓冲下 DTCM 使 heap0 从 35.6→26.6 KB）。换用 Arena 会动这条最脆弱的平衡，收益（used/peak/最大连续统计）我们已具备。
- **结论**：收益 < 风险，不采纳。

### A6. `CORE/YMGUI_FontCache`（字模 LRU 缓存）——⏸ 暂缓（倾向不采纳）

- **依据**：本项目文字整帧成本仅 ≈2.4~2.6 ms，且 P1-4 已证 `blitGlyph` 深挖上限只有 7%；同时我们的 XIP 区**故意 NOT_CACHEABLE**且实测"改可缓存对帧率零收益"。收益上界被文字总耗时封死。
- **触发条件**：若将来引入大量富文本/频繁换字号的界面，导致字模解码成为可测量热点，再评估。**当前不划算。**

### A7. 完整 Touch 帧 + 稳定 ID + 单指捕获取消 → 双指缩放——⏸ 暂缓（依赖链未打通）

- **关键事实**：GT9xxx 驱动**芯片层已解析多点**（`tp_dev.x[i]`），但 `touch_port.c` 只转发第 0 点；且**当前库只有单点注入 API** `YMGUI_Inject_Pointer(x,y,pressed)`。
- **打通需要三件事**：①`touch_port` 上报全部触点；②库侧多点事件模型（上游 c08fef4 提供）；③`gallery.c` 手势层（上游也提供，配合 `TouchGesture.h`，实际只是距离/isqrt 小工具）。
- **风险**：改事件注入=改全局输入路径，可能破坏现有的防抖（`TP_UP_CONFIRM`）与自绘滚动（按拍增量）。且上游**未在实机验证触摸**。
- **触发条件**：产品明确要"双指缩放/多指手势"时，作为一个**独立专项**做，先扩触摸驱动 + 库事件模型，再谈手势。现在不动。

### A8. IME「丢字 / 连续退格越界」（锚点塌缩/失效锚点重置）——⏸ 暂缓（先复现）

- **依据**：这是 `TextInput/EditView` 的正确性修复，正对我们已打补丁的文件。但我们改过这两个文件，需先确认**本板是否真的存在该缺陷**（可能已因我们的补丁规避）。
- **触发条件**：用 `tools/ime_bench.py` + 手工用例复现"长按退格跨行/中文折返选区"异常，复现成功再搬修复。
- **成本/风险**：修复本身小（+16 行级），但验证要覆盖中文折返/重复退格，约 1 人日。

### A9. `YMGUI_OCCLUSION`（不透明覆盖计划）——⏸ 暂缓（高潜在收益，需 RAM 与审计）

- **依据**：我们 P1-3 实测"ribbon 半透明→不透明"单层就 −5 ms，说明**跳过被不透明层遮挡的重绘**有真实空间；OCCLUSION 正是系统化做这件事（最多四段可见 clip）。
- **代价/风险**：上游记工作区 ≈9,736 B（16 位坐标 Linux x86_64，MCU 需按 map 实测）；且**要求每个 `draw_cb` 兑现 `OpaqueRect` 承诺**——圆角、稀疏字形、透明图、越界阴影**不得**标记为不透明，否则直接花屏。我们 UI 圆角/毛玻璃较多，审计量大。
- **触发条件**：①整帧耗时仍需再降（当前 21.64 ms）；②完成"哪些控件可安全标 OpaqueRect"的逐控件清单；③先算 SRAM 工作区余量（SRAM2/SRAM1 尚有空闲，优先放 SRAM1）。

### A10. `WIDGET/YMGUI_TextActions`（触屏文字操作菜单：选择/复制等）——⏸ 暂缓

- **依据**：纯产品功能（长按选词、复制/粘贴菜单），非缺陷非性能。增加 FLASH 与交互复杂度。
- **触发条件**：产品要"文本复制/粘贴"时再上；届时注意剪贴板静态 32 KB → 可配 `YMGUI_CLIPBOARD_DYNAMIC`。

### A11. `docs/AT32_PORT_REVIEW.md`、`docs/CROSS_PLATFORM_PORTING.md`、`tests/test_port*.c`——✅ 采纳（只读，零风险）

- **依据**：这是**另一个 MCU 移植工程的经验沉淀**，与我们的处境同构（FMC 类并口、无 SDL、裸机）。`test_port*.c` 提供"优化开关前后 framebuffer 逐字节比较"的**移植回归范式**，可直接借来补强我们的 `host_check`。
- **成本**：0.5 人日（阅读 + 提炼成我们的检查清单）。**无 FLASH/RAM 代价**。

### B1. `4b78c7a` 双色深预编译 SDK 库——❌ 不采纳
我们用源码构建且只做 RGB565；预编译包不含我们的移植补丁，**引入即失效**。

### B2. `c90cc88` 视频回流——❌ 不采纳
视频播放未启用，且依赖 FFmpeg（已 `.gitignore` 排除）。

### B3. 整体 rebase 到 `c08fef4`——❌ 不采纳
60 文件中 11 个与我们补丁正面重叠（`phone_shell.c` +542、`Invalidate` +319 等），整体合并等于**放弃我们 2.88× 渲染优化与电话外壳定制**。用"挑件"替代。

---

## 5. 建议汇总

| 结论 | 项目 |
|---|---|
| **采纳** | A11 文档/测试范式（只读）、A2 Invalidate 溢出修复（仅该缺陷）、A1 ScaleBilinear（显示侧） |
| **暂缓（列触发条件）** | A9 OCCLUSION、A7 多点触摸+双指、A8 IME 锚点、A3 StagedFlush、A6 FontCache、A4 Resource/Bus、A10 TextActions |
| **不采纳** | A5 Arena、B1 SDK 预编译库、B2 视频回流、B3 整体 rebase |

---

## 6. 实施计划

> 约束：链路对大 pack 不稳（`git fetch` 两次断在 index-pack），因此**取上游代码一律走"逐文件 raw"**，不做本地 clone/merge。
> 全局验收门槛（任一阶段都必须满足）：FLASH ≤ 82%；heap0 余量 ≥ 4 KB；满负载整帧 ≤ 21.64 ms 基线；A1/A2 不回归；上板目视一致。

### 阶段 0 —— 建立上游差异基线（P0，0.5 人日）

| 项 | 内容 |
|---|---|
| 关键任务 | 用 `raw.githubusercontent.com` 逐文件取 `c08fef4` 关键文件，落 `docs/upstream/c08fef4/`：`YMGUI_Invalidate.c`、`DrawFill.c`、`DrawText.c`、`DrawImg.c`、`EditView.c`、`TextInput.c`、`ScaleBilinear.h`、`StagedFlush.c/.h`、`FontCache.c/.h`、`AT32_PORT_REVIEW.md` |
| 里程碑 M0 | 上游文件齐备 + 本地 `docs/upstream/README.md` 记录每个文件与本地版本的差异摘要 |
| 验收标准 | 每个文件与本地同名文件做 `diff`，产出"改了什么/是否重叠/是否可取"三列清单 |
| 验证方式 | `diff -u` 手工审阅；不编入固件，零风险 |

### 阶段 1 —— 脏区 int16 溢出审查与修复（P1，1~2 人日）

| 项 | 内容 |
|---|---|
| 关键任务 | ①静态审查本地 `Invalidate`：定位所有用 int16 承载 `y*W`/行数/面积的位置；②只搬上游"uint32 钳制后转换"与必要裁剪修正；③补一个 host 用例：构造**窄而高的脏区**（宽 1~8 px、高跨整屏） |
| 里程碑 M1 | 溢出点清单 + 最小修复 + host 用例通过 |
| 验收标准 | ①窄高脏区渲染结果与"整屏重绘"**逐字节一致**（`raw565` 比较，0 失配）；②常规场景 `gallery_shot/scroll_shot` 目视无漏刷/多刷；③整帧耗时不劣化 |
| 验证方式 | `host_check/build_host.sh` → `out/*.raw565` → `raw565_to_png.py` 对拍；板上 `tools/frame_grab.py` 抓帧比对 |
| 回滚 | 单文件改动，`git revert` 即可 |

### 阶段 2 —— ScaleBilinear 显示侧缩放（P1，2~3 人日）

| 项 | 内容 |
|---|---|
| 关键任务 | ①引入 `YMGUI_ScaleBilinear.h`；②在 `gallery.c` 绘制回调里按"目标框等比 letterbox"生成轴表（同尺寸缓存，避免每帧重建）；③轴表放 SRAM2 静态区（≤3.5 KB）；④保持"源=XIP 指针"路径不复制整图 |
| 里程碑 M2 | 不同宽高比图片按框自适应显示、无变形、无撕裂 |
| 验收标准 | ①`gallery_shot.py` 抓图与参考图目视一致（letterbox 留白正确）；②单张图片预览帧耗 ≤ 基线 + 2 ms；③heap0 增量 = 0（轴表在静态区，不进堆）；④FLASH 增量 ≤ 4 KB |
| 验证方式 | 板上 `tools/gallery_shot.py` + `g_frame_seq`/`g_flush_cyc` 读数；`arm-none-eabi-size` 比对 |
| 回滚 | 轴表与调用封装为独立函数，不改动渲染内核；关掉调用即回落原尺寸绘制 |

### 阶段 3 —— 评估"放宽 320×320 上限"（P2，先评估 3~5 人日，按结论决定是否实施）

| 项 | 内容 |
|---|---|
| 关键任务 | ①写 host 原型：对已解出的 RGB565 做下行采样到 ≤320；②核算导入期内存（当前峰值 ≈12 KB，2 行缓冲方案增量）；③评估 JPEG MCU 块布局下"跨块取 2 行"的复杂度；④估算 FLASH 占用（2 MB 图片区 / 每张 320×320×2 = 204.8 KB ≈ 10 张） |
| 里程碑 M3 | 一份"能不能做、代价多少"的结论（**不一定落地**） |
| 验收标准 | host 原型输出与参考缩放**逐像素误差 ≤ 阈值**；给出内存/时间/风险三张量化表 |
| 决策点 | 若导入期内存增量 > 8 KB 或 FLASH 图片区张数不足，则**不做**，改为"PC 侧预缩"维持现状 |

### 阶段 4 —— 触发式（不排期，条件满足再启动）

| 项 | 触发条件 | 预估 |
|---|---|---|
| OCCLUSION | 整帧仍需再降 且 完成 OpaqueRect 安全清单 | 3~5 人日 |
| 多点触摸+双指 | 产品要双指缩放 | 5~8 人日（驱动上报 + 库事件模型 + 手势） |
| IME 锚点修复 | `ime_bench.py` 复现出丢字/退格越界 | 1 人日 |
| StagedFlush | 改刷新通路时 | 1~2 人日 |

---

## 7. 主要风险与依赖

| 风险/依赖 | 影响 | 应对 |
|---|---|---|
| **链路对大 pack 不稳**（`git fetch` 两次 index-pack 失败、HTTPS 推送 408） | 无法本地 clone/merge、无法跑 `git log/diff` | 走逐文件 `raw` 取；不依赖本地上游历史 |
| **上游只在主机验证**（文档明示：不含实机烧录/触摸/刷新验收） | "上游更快/更对"不能当硬件结论 | 一切吸收以**本板实测**为准，保留 2.88× 基准对照 |
| **与我们补丁正面重叠**（11 文件） | 打补丁式覆盖会丢 2.88× 优化 / 电话外壳定制 | 只搬"缺陷修复段"，逐段对比，禁止整文件替换 |
| **FLASH 已 80.7%** | 新增代码空间紧（采纳项合计 ≤ 8 KB 尚可） | 每阶段跑 `size`，超 82% 即停 |
| **heap0 仅余 7.4 KB** | 任何 `malloc` 进 DTCM 都可能倒挂 | 新缓冲一律进 SRAM1/SRAM2 静态段，禁止进 DTCM/heap0 |
| **多点链路缺失** | 双指缩放短期不可行 | 明确列为独立专项，不混进当前计划 |
| **上游已休眠** | 无后续 bugfix/支持 | 吸收后由我们自行维护，改动写进 `VENDOR_NOTE.md` |

---

## 8. 证据索引

- 上游提交清单：`https://github.com/Yao-Mi/YMGUI/commits/master`（最新 `c90cc88`，2026-10-08）
- `c08fef4` 文件清单（60 项、增删行数）：GitHub commit API
- 移植经验对照表：`https://raw.githubusercontent.com/Yao-Mi/YMGUI/master/docs/AT32_PORT_REVIEW.md`
- 三个新增头文件原文：`YMGUI_ScaleBilinear.h`、`YMGUI_TouchGesture.h`、`YMGUI_StagedFlush.h`
- 本地基线：`third_party/YMGUI/VENDOR_NOTE.md`、`docs/RENDER_OPT_FEASIBILITY.md`、`src/img_store.c`、`src/ymgui_port.c`、`src/touch_port.c`、`linker/stm32h743vit6.ld`
