# 阶段 0：上游 `c08fef4` 逐文件 diff 三列清单

- 上游基线（本项目 pin）：`665f1bb`（2026-09-29）
- 上游新版：`c08fef479356452750ede43a9b38d8f800e0edd8`（2026-10-08）
- 取文件方式：`raw.githubusercontent.com` **逐文件**（大 pack 的 `git fetch` 在本机两次断在 index-pack）
- 落盘：上游新版源码副本在 `docs/upstream/c08fef4/`（保持仓库相对路径）；基线副本仅用于本地 diff，不入库
- 复现（新增/重取某文件）：
  ```bash
  curl -fsSL https://raw.githubusercontent.com/Yao-Mi/YMGUI/c08fef479356452750ede43a9b38d8f800e0edd8/<相对路径> \
       -o docs/upstream/c08fef4/<相对路径>
  ```
- 量化口径：`+adds/-dels` = 相对 `665f1bb` 的行增删；「上游改动行数 / 本地改动行数」= `diff -U0` 的 `+/-` 行计数

---

## 一、已修改文件（10 个）——三列清单

> 列②「重叠」= 上游与本地**是否改了同一批函数/同一段代码**。重叠 ≠ 冲突不可解，但**必须逐段手工吸收**，不能整文件覆盖。

| 文件 | ① 上游改了什么（实质） | ② 与本地重叠 | ③ 是否取 |
|---|---|---|---|
| `YMGUI/GUI/YMGUI_Invalidate.c`<br>上游 +319/−76 · 本地 +165/−5 | ①band 行数改 **uint32 计算并先钳制到 `dirty.h` 再转 int16**；②**合并前按屏幕裁剪**（`YMGUI_DirtyClipEnabled`，防离屏矩形把两个无关脏区桥接成大框）；③新增 `InvalidateVisibleArea`（含祖先 `ClipChildren` 裁剪）；④`drawObjRec` 先与 band 裁剪区相交再调 `draw_cb`；⑤新增 **draw plan / 不透明遮挡**（`collectDraw`、最多 4 段可见 clip、top→bottom 扣减不透明并集）+ 诊断 `candidates/skipped` | **是**（双方都改 Refresh/band 与 drawObjRec） | **部分取**：立即取①（3 行防御修复，见 §三）；②③⑤暂缓（属遮挡计划，需逐控件 `OpaqueRect` 审计 + 工作区 RAM） |
| `YMGUI/GUI/YMGUI_Invalidate.h`<br>+10/−0 · 本地 +53/−0 | 导出 `YMGUI_DirtyClipEnabled`、`YMGUI_DrawStats_GetAndReset` 等新符号 | 是 | 跟随 `.c`；本次不动 |
| `YMGUI/CORE/YMGUI_DrawFill.c`<br>+87/−29 · 本地 +114/−11 | 16 位 `GY_OPA_COVER` 路径改用 **8 像素 `GYpx pixels[8]` + `memcpy` 批量填充**（注释明确"避免 uint16 buffer 转 uint32 指针写的有效类型/对齐假设"）；其余为等价整数除法、背景像素缓存 | **是**（同一 `YMGUI_Draw_Fill` 内层） | **取**：把"不透明 8px memcpy"单独搬来 benchmark（我们本地仍是逐像素 `for` 循环，opaque 11.07 cy/px，memcpy 有望更低）；**不整体替换** |
| `YMGUI/CORE/YMGUI_DrawText.c`<br>+154/−79 · 本地 +104/−8 | `resolveGlyph` 增加 **resolved 后、读 bitmap 前检查 clip/buffer**（防同一字模跨 band 重复读/越界）；`blitGlyph` 大改（+52 行） | **是**（同一 `blitGlyph`/`resolveGlyph`） | **暂缓**：我们 P1-4 已测 `blitGlyph` 深挖上限仅 7%、文字整帧 ~2.4ms，ROI 低；仅"读 bitmap 前 clip 检查"可独立评估 |
| `YMGUI/CORE/YMGUI_DrawImg.c`<br>+71/−31 · 本地 +65/−14 | ①**不透明图（`!use_key`）按行 `memcpy` 直拷**（同尺寸路径）；②`Draw_ImgScaled` 增加**源列缓存 `columns[]`**（缩放时避免重复取列）与 letterbox；③多处边界收窄 | **是**（同一 `Draw_Img`/`Draw_ImgScaled`） | **取**：①行 `memcpy`（相册整图直绘立刻受益，见 §三）；②缩放路径随 A1 再评估 |
| `YMGUI/WIDGET/YMGUI_EditView.c`<br>+16/−4 · 本地 +5/−4 | 插/删/退格后 **`sel_anchor = -1`**；事件里**钳制 `cursor>len→len`、`sel_anchor>len→-1`**（"失效/塌缩锚点不得删到文本外"）；`pos==cursor` 时不建选区；接入 `TextActions` | **是**（同 `backspace/delChar/hasSel`） | **部分取**：锚点重置/钳制这几行**可剥离**（见 §三）；`TextActions` 调用不取。**前提：先在本板复现该缺陷** |
| `YMGUI/WIDGET/YMGUI_TextInput.c`<br>+20/−6 · 本地 +6/−3 | 同上锚点修复；新增 `insertSpan` 后重置锚点；`ensureCursorVisible` | 是 | 同 EditView |
| `YMGUI/CONFIG/YMGUI_Mem.h`<br>+3/−2 · 本地 同 | **纯注释**改写（"区域由平台映射…不限定芯片/物理地址"），无功能变化 | 否（本地未改） | **不取**（我们已重写 `YMGUI_Mem.c` 接板级双档堆） |
| `project_Demo/phone_shell/apps/gallery.c`<br>+137/−3 · 本地 +299/−10 | 新增**双指缩放**：`pinch/ids[2]/anchor_zoom`、`gallery_touch(points,count)`（多点入口）、`GY_TouchDistance/ISqrt`、100–300%、`snprintf "双指缩放/%d%%"`；预览缓存 `GY_malloc1(284*230*2)` **=130,640 B** | **是**（双方大改） | **不取整体**：①预览缓存 127.6 KB > heap1 余量（~117 KB），放不下；②依赖**多点事件入口**（本库只有单点 `YMGUI_Inject_Pointer`）。**仅作 ScaleBilinear 用法参考** |
| `project_Demo/phone_shell/phone_ime.c`<br>+66/−2 · 本地 +245/−12 | 候选池迁到 **memory1 动态工作区** + `Resource` 加载词典；失败回收 | 是（双方大改，目标同类） | **不取**：我们已用 `YMGUI_IME_PHRASES_XIP`（词组常驻 QSPI、零 RAM 索引）解决同类问题，方案不同但已达标 |

---

## 二、新增文件（13 个，上游没有、本地也没有）

| 文件 | 作用（一句话） | 取/不取 |
|---|---|---|
| `YMGUI/CORE/YMGUI_ScaleBilinear.h` | 纯 inline 双线性/最近邻缩放，调用方给轴表，零分配零浮点 | **取**（A1 核心） |
| `YMGUI/COMMON/MATH/YMGUI_TouchGesture.h` | 仅「两点距离 + 整数 isqrt」两个小工具 | **取**（随 A1/缩放用；别高估） |
| `docs/AT32_PORT_REVIEW.md` | AT32 移植经验→库改动对照表 | **取**（只读） |
| `YMGUI/HAL/YMGUI_StagedFlush.c/.h` | 分块发送 + "完成/中止 DMA 再返回"契约 | 暂缓（改刷新通路时再引入） |
| `YMGUI/CORE/YMGUI_FontCache.c/.h` | 字模位图 LRU 缓存（32/128 项） | 不取（文字仅 ~2.4ms，ROI 低） |
| `YMGUI/CONFIG/YMGUI_Arena.c/.h` | 区分配器（used/peak/最大连续） | 不取（已有 `board_alloc` 双档堆 + `g_h0/g_h1`） |
| `YMGUI/HAL/YMGUI_Resource.c/.h` | 外存资源读写后端回调 | 不取（已有 FatFs + XIP/indirect 双模） |
| `YMGUI/HAL/YMGUI_Bus.c/.h` | GUI/worker/LCD 总线所有权 | 不取（单线程裸机无抢占） |
| `YMGUI/WIDGET/YMGUI_TextActions.c/.h` | 触屏文字操作菜单（选择/复制） | 暂缓（产品功能，且 IME 修复与它耦合） |
| `tests/test_port.c` / `test_port_support.c` / `phone_shell/tests/test_portable.c` | 移植回归测试（优化开关前后 framebuffer 逐字节比较） | **取范式**（借进 `host_check`） |
| `project_Demo/phone_shell/phone_runtime.h` | 无 SDL 平台的启动/刷新/清理/按键抽象 | 暂缓（我们已有裸机主循环） |

---

## 三、可立即落地的最小修复（2 项，均为"只搬片段"）

### M0-1　band 行数钳制（`YMGUI_Invalidate.c`，3 行）

**本地**（`third_party/YMGUI/YMGUI/GUI/YMGUI_Invalidate.c:353`）：
```c
GYcoord band_h = (GYcoord)(cap / (uint32)tw);
if (band_h < 1)
    band_h = 1;
```
**上游**：
```c
uint32 rows = cap / (uint32)tw;
if (rows > (uint32)dirty.h)
    rows = (uint32)dirty.h;
GYcoord band_h = (GYcoord)rows;
if (band_h < 1)
    band_h = 1;
```
**风险坦白**：当前 `cap = 320×32 = 10240`，`cap/tw` 最大 10240 < 32767，**今天不会溢出**；这是**防御性修复**——一旦把 band buffer 加大到 >32767 像素（如 `DRAW_BAND_ROWS ≥ 103`）或改用整屏 buffer 就会炸。代价 3 行，收益是"永不炸"，值得先上。

### M0-2　不透明图按行 memcpy（`YMGUI_DrawImg.c`）

**本地**（`YMGUI_DrawImg.c:35-39`）：逐像素 `GYpx p = srow[ix];` 写。
**上游**：同尺寸不透明路径直接
```c
if (!img->use_key) {
    memcpy(out, srow + vis.x - x, vis.w * sizeof(GYpx));
    continue;
}
```
**收益**：相册整图直绘（原尺寸、无透明键）直接走行拷贝；`memcpy` 在 M7 + AXI 上通常优于逐像素 store。**代价**：5 行。**注意**：必须与本地已有的边界收窄逻辑对齐，不能覆盖本地改动。

---

## 四、结论

- **可立刻做**：M0-1（3 行）、M0-2（5 行）、取 `ScaleBilinear.h` + `TouchGesture.h` + `AT32_PORT_REVIEW.md` + `test_port` 范式。
- **必须手工吸收、禁止整文件覆盖**：`Invalidate`、`DrawFill`、`DrawText`、`DrawImg`、`EditView`、`TextInput`（6 个文件双方都改过）。
- **不取**：`Mem.h`（纯注释）、`gallery.c`（127.6 KB 预览缓冲超 heap1 余量 + 依赖多点入口）、`phone_ime.c`（已有等价方案）、`Arena/Resource/Bus/FontCache`。
- **下一步（阶段 1）**：先落 M0-1 + M0-2，用 `host_check` 逐字节对拍 + 板上 `gallery_shot`/`frame_grab` 目视，确认无回归后再谈 Invalidate 的裁剪/遮挡计划。

---

## 五、M0-1 / M0-2 落地与验证结果（2026-12-15）

### 改动（2 文件，均为"行为等价"重构）
| 文件 | 改动 |
|---|---|
| `YMGUI/GUI/YMGUI_Invalidate.c` | band 行数改 `uint32 rows = cap/tw; if (rows > dirty.h) rows = dirty.h;` 再转 `GYcoord`（原为直接强转） |
| `YMGUI/CORE/YMGUI_DrawImg.c` | 新增 `#include <string.h>`；`!img->use_key` 路径改**整行 `memcpy`**，且先把 `vis` 与 `buf_area` 求交（等价替换原逐像素 `GY_PutPx`）；colorkey 路径保持逐像素 |

> 更正上一轮报告口径：本地 `DrawFill` **已有 32-bit 双像素快路径**（`use32`），并非纯逐像素；上游的 8px `memcpy` 是另一种写法，需 benchmark 后再定。

### 验证（要求"逐字节不变"）
| 手段 | 结果 |
|---|---|
| M0-2 微测试 `host_check/test_drawimg.c`：内部 / 左上越界 / 右下越界 / colorkey / band 偏移+窄 clip，共 5 例 FNV-1a64 | **5/5 与改前完全相同** |
| 宿主 UI 三套脚本（`home/pages/interact`）共 13 张 320×480 raw565 | **⚠ 该结果作废**：当时 `host_check` 因 phone_shell 引板级符号（`BoardNet_*`/`BoardGallery_*` 等）缺桩而链接失败，跑的是陈旧 exe。M0-1 为等价钳制（无行为差），M0-2 以微测试为准 |
| 板级构建 `cmake --build build --target ymgui-bin` | 通过，无 `FAILED/undefined` |
| 尺寸 / RAM | text **1,688,932 → 1,689,052（+120 B）**；data 4,488 不变；bss 769,708 不变（**新增 RAM = 0**） |
| 上板复核（烧录后） | `g_boot_magic=0x594d4731`、`g_port_rc=0`、`g_ctx_rc=1`、`g_shell_rc=0`、**`g_fault=0`**；A2 `g_ramp_mismatch=0` / `g_gram_mismatch=0`；A1 `g_flush_cyc=1,954,854≈4.89 ms`；heap0 peak 35,752/38,984、heap1 peak 75,800/208,896；`build/m0_after.png` 目视正常 |
| 参考哈希 | 已更新为 bin `88e4c0c8…` / elf `52603524…`（旧基准注释归档），`check_firmware_hash.py` **2/2 PASS** |

### 副作用已处理：参考哈希
代码变了 ⇒ 哈希必变：bin `72608281…` → **`88e4c0c8…`**，elf `af0c0638…` → **`52603524…`**。
已按约定完成「烧录 → 上板复核 → 更新 `ci/firmware_reference.sha256`（旧基线注释归档，仅留 2 行激活）」。

---

## 六、ScaleBilinear 落地与验证（2026-12-15）

### 改动
| 文件 | 改动 |
|---|---|
| `YMGUI/CORE/YMGUI_ScaleBilinear.h` | **新增**（上游 `c08fef4` 原样）：纯 inline 双线性/最近邻、轴表调用方持有、零分配零浮点 |
| `YMGUI/CORE/YMGUI_DrawImg.h` | 引入 `ScaleBilinear.h`；声明 `YMGUI_Draw_ImgScaledBilinear(s,img,dst,xaxis,xcap)` |
| `YMGUI/CORE/YMGUI_DrawImg.c` | 实现 `YMGUI_Draw_ImgScaledBilinear`：中心采样 8 位小数、边界钳制；x 轴用传入表、y 轴每行现算；`use_key` 图 / 轴表缺失 / `dst.w>xcap` 回退最近邻 `YMGUI_Draw_ImgScaled` |
| `project_Demo/phone_shell/apps/gallery.c` | 照片拉伸改调双线性；列轴表 `gal_xaxis[320]`（3840 B）放 **SRAM2**（`.bss_sram2`，地址 `0x30034c80`，不进 DTCM/heap0） |

### 验证
| 手段 | 结果 |
|---|---|
| `host_check/test_scale.c` 微测试（只链 YMGUI 库）：放大 8×6→18×14 / 缩小→5×4 / 同尺寸==源图 / band 偏移+窄 clip / 与最近邻必不同 / colorkey 回退==最近邻 | **6/6 PASS**（逐像素 == 独立参考实现） |
| `host_check/scale_demo.c` → `build/scale_demo.png` | 最近邻（左，块状）vs 双线性（右，平滑），目视确认插值生效 |
| 板级构建 | 通过；text 1,689,052 → **1,689,956（+904 B）**；bss +3840（轴表）；FLASH **1,694,444 B（80.80%）** |
| 上板（烧录后） | `g_boot_magic=0x594d4731`、`g_shell_rc=0`、`g_fault=0`、A2 双 0；heap0 peak 35,752/38,984、heap1 75,800/208,896（与上版相同）；截图 `build/bilinear_after.png` 与上版**逐字节相同**（`89cab7d6…`） |
| 参考哈希 | 更新为 bin `2009790d…` / elf `c4fdf9fb…`；`check_firmware_hash.py` 2/2 PASS |

### ⚠ 两点说明
1. ~~板上双线性路径本次未被真图触发~~ → **已于 2026-12-15 真机实锤**：用 `build/import_test_img.py`（自造 64×48 测试 BMP → 固件写卡 → 导入 W25Q128，内容逐字节一致）灌 1 张图；`gallery_shot.py` 打开相册（面板 284×230 @ (18,101)）；
   用 xip 读回的原图按双线性/最近邻放大到 284×230 与截图比：
   **双线性 65320/65320 = 100.00%（SAD 0）**，最近邻 33.92%（SAD 3.538）。
   测完用「清空」两段式清掉测试图（`g_img_board_count` 打开相册时才刷新，读到 0），回桌面截图与基线逐字节一致（`89cab7d6…`）。
2. **`host_check` 的 phone_shell 构建当前是坏的**（`phone_shell.c` 引用 22 个 `BoardNet_*/BoardMusic_*` 函数与 5 个全局，宿主无桩 ⇒ 链接失败）。这是既有问题，本次改用"只链 YMGUI 库"的微测试绕过；要恢复宿主 UI 对拍需另补宿主桩（后续任务）。**→ 已于 2026-12-16 补桩修复，见第十节。**

---

## 七、Image 控件 FIT/FILL 切双线性（2026-12-15）

### 改动
| 文件 | 改动 |
|---|---|
| `YMGUI/WIDGET/YMGUI_Image.h/.c` | 新增 `YMGUI_Image_SetScaleAxis(axis, cap)`：设了轴表则 FIT/FILL 走 `YMGUI_Draw_ImgScaledBilinear`；未设/容量不足回退最近邻；`NONE`（原尺寸）不受影响 |
| `project_Demo/phone_shell/phone_ui.h/.c` | 新增共享列轴表 `PhoneUI_ScaleAxis(&cap)`（320 项，SRAM2 `.bss_sram2`，地址 `0x30032cd0`） |
| `apps/gallery.c` | 改用 `PhoneUI_ScaleAxis()`（移除私有 `gal_xaxis`） |
| `phone_shade.c` | 创建截图预览 Image 时挂上共享轴表（FIT，源 80×120→160×240） |

### 验证（真机逐像素判定）
抓屏流程：SWD 触控注入（`g_bdtap_*`）打开控制中心 → 点「截屏」瓦片（index 6，中心 199,190）→ 抽屉重开显示预览。
把板上 `captured` 缓冲（80×120，`capture_shift_used=2`）分别按**双线性**与**最近邻**放大到 160×240，与截图预览区 (80,75,160,240) 逐像素比：

| 模型 | 逐像素一致 | SAD（5/6/5 bit 通道差） |
|---|---|---|
| **双线性** | **38400 / 38400 = 100.0%** | **0.000** |
| 最近邻 | 31804 / 38400 = 82.8% | 2.958 |

- host 微测试 `test_scale` 仍 **6/6**；「收起」后桌面截图与上版逐字节相同（`89cab7d6…`）。
- 尺寸：text 1,689,956 → 1,690,052（+96 B）；bss +8；FLASH 1,694,548 B（80.80%）。
- 参考哈希：bin `5e526f5d…` / elf `68d57b1d…`；闸门 2/2 PASS。

---

## 八、截屏预览发虚修复（2026-12-15）

**问题**：截屏预览源图退到 1/4 档（`PHONE_BACKDROP_SHIFT=2`，80×120）→ 放大到 160×240 控件 ⇒ 发虚/摩尔纹。
**修法**：
- 抓屏分配加 **1/2 档**（160×240 = 76.8 KB，heap1 放得下）优先于 1/4；`capture_image` 宽高按 `W>>shift / H>>shift`；
- 降采样从「最近邻点取」改 **块平均**（2×2 / 4×4 通道均值、四舍五入）——band 可能跨块 ⇒ 抓屏时整帧暂存到板级 300KB `_frame_buf`（不新增 RAM），Refresh 完统一降采样；期间暂关 `g_frame_mirror` 防同拍覆盖、Done 恢复；无板级暂存则退回旧路径；
- `src/ymgui_port.c` 新增 `BoardScreen_FrameScratch(1)/Done`（`phone_shell_board.h` 声明）。

**板上实测**（`shift_used=1`）：

| 判据 | 结果 |
|---|---|
| `captured`(160×240) vs 桌面 2×2 块平均 | **38400/38400 = 100.00%（SAD 0）** |
| 旧最近邻取点模型 | 52.04% |
| 预览区(80,75,160,240) vs `captured` | **100.00%（1:1 无放大）** |
| heap1 | peak 152,616 / 208,896（余 56 KB） |
| 收起后桌面 | 与基线逐字节相同 `89cab7d6…`；复位后 boot/fault 正常 |

尺寸：text +504 B → 1,690,556；bss +8 → 773,564；FLASH 1,695,052 B（80.83%）。参考哈希 bin `ee9dd791…` / elf `0f4b3ca0…`（闸门 2/2 PASS）。

---

## 九、文件管理·照片页显示/刷新修复（2026-12-16，对应便签「修复照片页面无法下滑及按钮显示问题」）

**现场复现**（TF 卡 `/YMGUI/PIC` 正常只有 2 张 `.bmp` 时）：列表内容装得下、本来就不需要滚，但说明区仍写「上下滑动查看」→ 用户滑不动；右侧还画出一根 6×180 的满高浅灰块（`pic_draw_bar` 的 `ch<=vh` 分支），像坏掉的滑块/按钮；且说明区是 TextView 默认深底 `0x1C1C24` 配深灰字 `86,94,106` → 几乎看不清。

**修复**：
| 文件 | 改动 |
|---|---|
| `apps/files.c` | 文案：仅 `pic_max_scroll()>0` 才写「上下滑动查看」；装得下只写「点一个即导入图库」 |
| `apps/files.c` | `pic_draw_bar`：`ch<=vh` 直接不画（去掉孤立满高浅灰条） |
| `YMGUI_TextView.h/.c` | 新增 `YMGUI_TextView_SetBgColor`（同步 `d->bg`+`obj->bg_color`） |
| `phone_ui.c` | `PhoneUI_app_text` 设底 `PAPER`（浅底深字，修说明区对比度） |
| `apps/files.c` | 新增 `app_show`（`.show` 回调用）：重开 App 时按当前分类重扫，修「外部增删文件后重开仍是旧列表」 |

**板上实测**：2 张页无孤条、文案正确、说明区浅底可读；外部 `mk` 5 个 `.bmp` → 重开 files 自动重扫 2→7、提示/滚动条恢复、拖拽 `scroll 0→110`；删 5 个后重开回到 2；A2 复测 0/0、`g_fault=0`；相册清空回归 0；桌面截图 `89cab7d6…` 逐字节同。尺寸 text +248 B（1,690,804）、FLASH 1,695,300 B（80.84%）；参考哈希 bin `8c0fd4aa…` / elf `46bf19a5…`。

---

## 十、宿主构建补桩 —— 恢复 UI 对拍（2026-12-16）

**问题**：`host_check/build_host.sh` 链接失败（rc=1，exe 停在旧时间戳），根因三类：
1. `BoardNet_*` 声明只在 `src/uart_link.h`，而 `phone_shell_board.h` 只在 `PHONE_SHELL_BOARD` 下 include 它；宿主没有 `src/` 头路径 ⇒ `weather.c / settings.c / phone_shade.c / phone_ui.c` 等全是隐式声明（`const char*` 返回值被当 `int`）；
2. `phone_shell.c` 在宿主构建不 include `phone_shell_board.h`，但 `BoardScreen_FrameScratch` / `BoardMusic_CurrentName` 仍被调用；`phone_ime.h` 在 `YAOMI_IME=0` 的 else 分支缺 `PhoneIME_RegisterSelfAvoiding` 桩与 `g_diag_ime_visible` 声明；
3. 所有 `Board*`（图库/文件/音乐/录音/蓝牙/网络/屏幕暂存）实现都在 `src/` 板级源码里，宿主侧一个定义都没有；`build_host.sh` 还漏了 `phone_lang.c`（`PhoneLang_*` 未定义）。

**改动**（只动宿主测试基础设施，固件源码 0 改动）：
| 文件 | 改动 |
|---|---|
| `host_check/host_board_shim.h`（新增） | 宿主声明补丁：`BoardNet_*` 原型（照抄 `uart_link.h`）、5 个诊断全局量（`g_cmd_tx/g_net_rd_pkts/g_net_radio_wifi/g_net_radio_bt/g_diag_ime_visible`）、`PhoneIME_RegisterSelfAvoiding`；`build_host.sh` 用 `-include` 强制引入 |
| `host_check/host_board_stub.c`（新增） | 板级桩实现：无 ESP32 链路（时间 `--:--` / `未同步` / `等待天气` / WiFi 未知 `-1`）、系统无对端、笔记/录音列表 0 条；虚拟数据 1 张照片（`demo.bmp`）+ 1 首音乐（`demo.wav`，含播放/暂停/seek 状态）+ 1 段录音虚拟会话（`--selftest` 可走通播放/导入/录音 UI 状态机）；`BoardScreen_FrameScratch` 返回静态 320×480 整帧（宿主抓屏同样走块平均）；无线电开关按 `$RD` 契约（`SetWifi/SetBt` 令 `g_cmd_tx++`，`Radio*On` 未回流返回 `-1`） |
| `host_check/build_host.sh` | 加 `-include host_board_shim.h`、补 `phone_lang.c`、链 `host_board_stub.c` |
| `host_check/ui_scripts/{home,pages,interact}.scr`（新增） | 三套脚本从被 `.gitignore` 忽略的 `out/` 移入可跟踪目录（原文件在 out/ 里不入库） |
| `host_check/run_host_ui.sh`（新增） | 一键：构建宿主 → 跑三套脚本 → 输出 13 张 320×480 raw565 + PNG（`host_check/out/current/<suite>/`）并打印 sha256 |

**验证**：
- `bash host_check/build_host.sh` → **rc=0**，`host_check/build/phone_host.exe`（1.84 MB）生成；
- `bash host_check/run_host_ui.sh` → **13/13 张 raw565**全部产出（320×480，307,200 B/张）；连续两次运行逐字节相同（确定性）；关键哈希：
  - `120_home` `d6051c16…`、`230_page2` `39ca28d2…`、`360_page3` `46c5a37e…`
  - `240_app_view`（音乐）`ca363548…`、`400_recents` `3e9710f4…`
- **与板端整帧逐字节对拍**（烧录 `a1ecbdc` 固件，SWD 读 `_frame_buf` 整帧 320×480）：
  | 状态 | 宿主 vs 板端差异 |
  |---|---|
  | 桌面第 1 页（`120_home`） | **0 / 153600 像素** |
  | 桌面第 2 页（`230_page2`） | **0 / 153600 像素** |
  | 桌面第 3 页（`360_page3`） | **0 / 153600 像素** |
  | 音乐 App 播放页（`240_app_view`） | 2136 px，仅曲名一行 (53..268, 268..287)：板上 TF 有 `TOKYOHOT.WAV`、宿主虚拟曲目叫 `demo.wav`，其余（含「1/1 · 已暂停」状态行）逐字节相同 ⇒ 数据差异非渲染差异 |
  - ⚠ 桌面直接对拍时先统一 ribbon 状态：板端 `g_ribbon_translucent=0`（配置被存成了不透明），宿主默认 `1`（半透明，出厂默认）；差集恰为 y=239..447 的 ribbon 混合区。把板上该运行时变量置 1 后 0 差异（未落盘）。
- **`--selftest`**：**`phone_shell selftest: OK`（0 失败，rc=0，203 处 CHECK 全过）**。本轮更新（均为断言/宿主桩适配，不改板级逻辑）：
  1. 笔记「置顶笔记」（拆成左右两键后中心 233,409；旧 160,410 落在 8px 空隙）；
  2. 录音「开始/停止」（拆成录音/试听两键后中心 86,409；旧 160,407 落在空隙）；
  3. 相册「下一张」（底栏三键后中心 62,426；旧 160,427 落在中间「删除」）；
  4. 设置页 WiFi 开关改按新契约断言：点击发 `$?RADIO`（`g_cmd_tx` 增长）+ 模拟 `$RD` 回流后开关跟随（`g_net_rd_pkts++` / `g_net_radio_wifi` 拉 0/1）；
  5. 设置页下半部卡片（半透明/亮度/关机）需先滚到底：滚动自检 `maxs` 改用 `g_diag_scroll_content - 视口高`（203，原写死 135 已过期），滚动后再点，避免半透明开关在 y≈453 落到导航栏「最近任务」；亮度断言要求拖动前后真的变化；
  6. 关机面板按钮按 `event_cb` 非空定位左右两键（sheet 前两个子对象是标题 label，原 `child_head/sibling` 取错导致点到 label）；
  7. 音乐/照片/录音宿主桩补最小虚拟数据与会话（详见上表），让播放、照片选中+排队导入、录音起停状态机在宿主上可回归；照片断言改为当前契约（选中卡片并排队导入，不再直接跳相册 App）。
  - 固件重建后 **text 1,690,804 / bin `8c0fd4aa…` / elf `46bf19a5…` 与改前逐字节相同**（selftest 不进固件；已实跑 `cmake --build build --target ymgui-bin` 复核）。
- 固件二进制**未改**（只动 `host_check/` 与本文档），参考哈希不变：bin `8c0fd4aa…` / elf `46bf19a5…`，闸门 2/2 PASS。

---

## 十一、文件管理根页改网格展示（2026-12-16）

**改动**（仅 `apps/files.c`，审核稿见本轮渲染预览）：根页 5 个分类从「5 行左图标右文字」改为 **3 列 × 2 行网格**（第二行 2 格居中）：
- 复用原 5 个 `file_rows` 对象与 `file_open` 回调，显示序号 `i` 不变、分类 id 仍由 `root_order[i]` 映射 —— 打开/返回/排序逻辑与文件夹名称零改动；
- 新增 `folder_grid_layout()`：按父容器宽现算列数（宽 ≥270 取 3 列，否则 2 列）、格宽 `(内容宽−间距×(列数−1))/列数`；格高 80、列/行距 10，网格区 92..262，说明区仍在 294；
- 新增 `folder_grid_draw()` / `folder_icon_scaled()`：黄色文件夹图标放大 1.2×（30×28 → 36×34），名称 12 px 居中在图标正下方，按下态暖黄高亮；
- 蓝牙接收页仍复用同一批按钮：`file_rows_restore_list_layout()` 在离开根页时恢复原来的行几何与 `file_row_draw`，副页不受影响。

**验证**：
- 宿主 `--selftest` 仍 **rc=0 / 0 失败**（同步更新文件页点击坐标：笔记格 111,222；照片格 62,132；照片卡片 160,145）；
- 板级构建通过：text 1,690,804 → **1,691,484（+680 B）**，data/bss 不变；FLASH **1,695,980 B（80.87%）**；
- 上板截图：`build/files_grid_root.png`（网格页，图标/名称对齐、第二行居中）、`build/files_grid_photos.png`（照片页与改前 `ph_fixed2.png` **逐字节相同**）、`build/files_grid_bt.png`（蓝牙页旧行布局恢复）、`build/files_grid_final.png`（返回后根页与首张**逐字节相同**）；点击「照片」「蓝牙接收」与返回均正常；
- A2 复测 `g_ramp_mismatch=0` / `g_gram_mismatch=0`，`g_fault=0`、`g_shell_rc=0`；宿主 UI 13 张 raw565 哈希与本版前一致；
- 参考哈希更新为 bin `be50b3d4…` / elf `fa664058…`，闸门 2/2 PASS。


---

## 十二、按外部评审落地改进清单（2026-12-16）

新增 `docs/IMPROVEMENT_BACKLOG.md`：把 2026-12-16 外部评审中经核实值得做的项分成 P0（本轮实施）/ P1（分立立项）/ 不采纳。本轮改动：

| 项 | 改动 | 备注 |
|---|---|---|
| **P0-1 宿主自检进 CI** | 新增 `host_check/ci_check_host.sh`（构建 → `--selftest` 全过 → 13 张 raw565 两遍逐字节一致）；`build_host.sh` / `run_host_ui.sh` 改为按脚本定位仓库、自动选可用 `gcc`/Python（Windows Git Bash 与 Linux 通用）；`.github/workflows/firmware-build.yml` 新增 `host-check` job | 不改固件源码 |
| **P0-2 App 真实/演示矩阵** | 中英文 README 增加 16 应用矩阵（9 真实 / 7 界面演示：任务·联系人·电话·短信·陀螺仪·相机·浏览器）；删去 README 中厂商原理图的本机盘符路径 | 只改文档 |
| **P0-3 LICENSE 拆分** | `LICENSE.md` 区分项目原创（CC-BY-SA-4.0）与第三方：YMGUI Apache-2.0、CMSIS Apache-2.0、STM32H7 HAL/LL（ST 许可）、FatFs（ChaN）、BSP/SYSTEM 厂商示例、DejaVu 字模 | 只改文档 |
| **P0-4 源码旧板 I2C 注释清理** | `src/es8311.h` / `src/es8311.c` / `phone_shell/apps/files.c` / `recorder.c` 中“板上无外部上拉 / 内部 ~40 kΩ / 根治 4.7 kΩ”等旧板结论删除；严格同线数替换 | 固件重建哈希不变：bin `be50b3d4…` / elf `fa664058…`，闸门 2/2 PASS |
| **P0-5 ESP32 协议参考** | 新增 `docs/ESP32_LINK_PROTOCOL.md`：SPI1 64B 事务、UART4 回退帧、`$DT/$WD/$WX/$WF/$RD/$BT/$!RS/$!BD`、`$?PING/WEA/RADIO/RD/WGET/BTF`、BT 文件 2 KB 块 + CRC16-CCITT-FALSE + 重传、超时参数与 v1 兼容规则 | 明确对端固件不在仓库、以文档做协议对齐 |
| **P1-1 分片化设计** | 新增 `docs/IMG_IMPORT_TIME_SLICING_PLAN.md`：`img_store_poll` 阻塞点、XIP 不变式、策略 A（每切片恢复映射）与策略 B（UI 冻结但主循环返回）、状态机骨架、M0–M5 里程碑与回退开关 | 仅设计，实现待立项 + 上板验证 |

验证：`bash host_check/ci_check_host.sh` rc=0（selftest OK、13/13 raw565 两遍一致）；板级重建 + 哈希闸门 2/2 PASS。

---

## 十二、按外部评审落地改进清单（2026-12-16）

新增 `docs/IMPROVEMENT_BACKLOG.md`：把 2026-12-16 外部评审中经核实值得做的项分成 P0（本轮实施）/ P1（分立立项）/ 不采纳。本轮改动：

| 项 | 改动 | 备注 |
|---|---|---|
| **P0-1 宿主自检进 CI** | 新增 `host_check/ci_check_host.sh`（构建 → `--selftest` 全过 → 13 张 raw565 两遍逐字节一致）；`build_host.sh` / `run_host_ui.sh` 改为按脚本定位仓库、自动选可用 `gcc`/Python（Windows Git Bash 与 Linux 通用）；`.github/workflows/firmware-build.yml` 新增 `host-check` job | 不改固件源码 |
| **P0-2 App 真实/演示矩阵** | 中英文 README 增加 16 应用矩阵（9 真实 / 7 界面演示：任务·联系人·电话·短信·陀螺仪·相机·浏览器）；删去 README 中厂商原理图的本机盘符路径 | 只改文档 |
| **P0-3 LICENSE 拆分** | `LICENSE.md` 区分项目原创（CC-BY-SA-4.0）与第三方：YMGUI Apache-2.0、CMSIS Apache-2.0、STM32H7 HAL/LL（ST 许可）、FatFs（ChaN）、BSP/SYSTEM 厂商示例、DejaVu 字模 | 只改文档 |
| **P0-4 源码旧板 I2C 注释清理** | `src/es8311.h` / `src/es8311.c` / `phone_shell/apps/files.c` / `recorder.c` 中“板上无外部上拉 / 内部 ~40 kΩ / 根治 4.7 kΩ”等旧板结论删除；严格同线数替换 | 固件重建哈希不变：bin `be50b3d4…` / elf `fa664058…`，闸门 2/2 PASS |
| **P0-5 ESP32 协议参考** | 新增 `docs/ESP32_LINK_PROTOCOL.md`：SPI1 64B 事务、UART4 回退帧、`$DT/$WD/$WX/$WF/$RD/$BT/$!RS/$!BD`、`$?PING/WEA/RADIO/RD/WGET/BTF`、BT 文件 2 KB 块 + CRC16-CCITT-FALSE + 重传、超时参数与 v1 兼容规则 | 明确对端固件不在仓库、以文档做协议对齐 |
| **P1-1 分片化设计** | 新增 `docs/IMG_IMPORT_TIME_SLICING_PLAN.md`：`img_store_poll` 阻塞点、XIP 不变式、策略 A（每切片恢复映射）与策略 B（UI 冻结但主循环返回）、状态机骨架、M0–M5 里程碑与回退开关 | 仅设计，实现待立项 + 上板验证 |

验证：`bash host_check/ci_check_host.sh` rc=0（selftest OK、13/13 raw565 两遍一致）；板级重建 + 哈希闸门 2/2 PASS。

---

## 十三、P1-1：图库导入分片化（`img_store_poll` 非阻塞状态机，2026-12-16）

把阻塞数秒的图库导入改成可恢复状态机；每个切片返回前恢复 XIP 映射，主循环渲染/触摸/音频/网络照常运行（策略 A）。

| 文件 | 改动 |
|---|---|
| `src/img_store.c` | 新增 `ImgSlice_t s_is`（普通 `.bss`，启动清零）与 `bmp_begin/bmp_step/bmp_finish`：每拍只读一组源行 + 写 1 个 4 KB 块；`import_jpeg` 改为 `jpeg_begin/jpeg_step/jpeg_finalize`：`HAL_JPEG_Pause/Resume`，ISR 回调只置 `paused_in/paused_out` 并暂停 FIFO，输入补块（`jpeg_read_aligned`）与输出块行转码/4 KB 写都在主循环上下文；尾部残留块复用同路径；超时 8 s；每拍写 QSPI 前 `exit_mmap + probe read`，返回前 `enter_mmap` |
| `src/img_store.c` | 只读 Gallery 访问器（Count/Info/Pixels/Next）去掉 busy 拦截；`FreeBytes`、`Delete`、`Clear`、新导入仍按 busy 拒绝并发 |
| `src/img_store.h` | 新增诊断 extern：`g_img_slices / g_img_slice_ms_max / g_img_slice_cyc_max / g_img_last_slices / g_img_state`；更新 busy 语义注释 |
| `src/main.c` | 去掉 `g_img_busy` 对触摸与渲染的门闩（每拍切片间 XIP 已恢复映射）；新增 `g_img_busy_ticks / g_img_busy_refr` 并发留证 |
| `tools/img_slice_check.py`（新增） | 板级验收：清空图库 → 写带时变色块的 BMP（强制真实扇区擦写）→ 导入 → 校验单切片耗时、最长拍、busy 期间主循环/渲染计数、像素逐字节、重复导入去重（rc=17） |
| `tools/gallery_shot.py` | 修正「下一张」按钮坐标旧值 (160,426)→(62,426)（底栏三键拆分后的漂移，原坐标落在「删除」键） |

### 验收结果（最终固件 bin `21aef597…` / elf `66870684…`）

| 项 | 结果 |
|---|---|
| 尺寸 | text 1,691,484 → **1,693,332**（+1,848 B）；bss 773,564 → 773,724（+160 B）；FLASH **1,697,828 B（80.96%）** |
| `tools/img_slice_check.py`（192×128 BMP，真实擦写） | **PASS**：rc=0、像素失配 **0**；**14 拍**；单切片最大 **48~57 ms**；`g_tick_ms_max` **50~58 ms**（旧阻塞实现同图约 1 s 在一拍内跑完）；`g_img_busy_ticks/refr = 13/13`；重复导入 rc=17、条目数不变 |
| `tools/jpeg_check.py` 240×180 / 284×230 | **OK**（平坦区平均误差 2.72 / 2.73、超差 0；37 / 51 拍；最坏切片 54~98 ms） |
| 超限 JPEG 328×200 | rc=7（`RC_TOO_WIDE`，parse 阶段拒收） |
| 导入期间触摸 | 注入桌面横滑：`home_index 0→1`；`g_img_busy_ticks/refr=36/36`；切片最大 54 ms |
| `tools/img_check.py`（96×64 BMP） | **PASS**（另验证清空后 rc=0，重复导入 rc=17 去重正常） |
| `tools/files_check.py` | **PASS**（清空图库后：扫描 2→3、导入 rc=0、笔记往返 0 失配） |
| `tools/gallery_shot.py` | 第 1 张（BMP）/ 第 2 张（JPEG，修正坐标后）截图正常，caption `1/3`→`2/3` |
| 宿主自检 | `bash host_check/ci_check_host.sh` 仍全过（--selftest OK、13/13 raw565 两遍一致） |
| 健康 | `g_fault=0`、`g_shell_rc=0`；新参考哈希闸门 2/2 PASS |

**注意事项**：`img_store_poll` 任一返回路径必须先 `qspi_enter_mmap()`；状态字段不要放入 `.bss_img`（NOLOAD，暖复位不清零）；JPEG ISR 里不得再调用 FatFs/QSPI。

---

## 十四、老虎机 RNG 最小固件迁出为独立仓库（2026-12-17）

`firmware/rng_dongle/`（2026-11-02 为老虎机项目加的 STM32H743 RNG 最小固件）已整体迁到仓库外独立仓库 **`E:/ymgui-rng-dongle`**（本地 git 仓库，初始提交 `c5a5b4a`；尚未配置远端）。本仓库随之删除 `firmware/` 全部内容（含用户此前手动删除的 `firmware/backup/SHA256SUMS.txt`）及 `.gitignore` 的 `build-dongle/`、`firmware/backup/*.bin` 两条规则。

| 项 | 内容 |
|---|---|
| 迁出文件 | `firmware/rng_dongle/` 原 7 个跟踪文件（README/CMakeLists/main_dongle.c/usart 垫片/ld/flash 脚本/test 脚本） |
| 一并迁出 | 原共享依赖 `src/rng_service.c/.h`、`src/startup_gcc.s`、`src/stm32h7xx_hal_conf.h`（裁剪为仅 `HAL_RCC_MODULE_ENABLED`） |
| 新仓库自包含 | `third_party/` 内置编译所需最小子集：CMSIS 8 个头 + `system_stm32h7xx.c`、STM32H7 HAL 5 个头 + legacy 头（共约 3.4 MB）；独立 `cmake/arm-none-eabi.cmake`、`stm32h743_dongle.ld`、`LICENSE.md`、`.gitignore` |
| 脚本适配 | `tools/flash_dongle.sh`：构建产物 `build/rng_dongle.elf`，`--restore <完整GUI.bin>` 需显式给镜像路径；`tools/test_dongle.py` 文档路径改为 `tools/test_dongle.py` |
| 等价验证 | 新仓库干净构建产物与原 `build-dongle/` 逐字节相同：`rng_dongle.bin` 2,988 B sha256 `f0838d99…ec058`、`.elf` sha256 `d21acea7…1066` |
| 主仓库影响 | 主固件源码/构建零改动；哈希闸门仍 **2/2 PASS**；`firmware/` 与旧 `build-dongle/` 本地产物已清掉；全仓检索无 `rng_dongle` 残留引用；`_dongle_sample.bin`（本地取样产物、历史忽略项）未动 |

后续：新仓库无 GitHub 远端；需推远端时在 `E:/ymgui-rng-dongle` 加 remote 即可。RNG 协议实现已独立一份，若改协议需两边同步或在此仓库升版本。


---

## 十五、ESP32 串口迁 UART8，根治 PB9 与 ES8311 LRCK 复用（2026-12-17）

**问题**：ESP32 回退串口用 UART4（PB9=TX / PB8=RX），而 ES8311 的 I2S2_WS（LRCK）也只有 PB9 可用；两者同一根脚不同 AF，只能「放音借脚、停声还脚」，放音期间 UART4 发送作废。

**改动**（新板接线 + 固件一起改）：

| 项 | 旧 | 新 |
|---|---|---|
| ESP32 串口 | UART4：PB9(TX)→GPIO22、PB8(RX)←GPIO1 | **UART8：PE1(TX)→GPIO22、PE0(RX)←GPIO1**（PE0/PE1=摄像头 DCMI_D2/D3，未插即空闲，AF8） |
| ES8311 LRCK | PB9 与 UART4 借用轮换 | **PB9 专归 I2S2_WS**（AF5），不再归还 |
| 中断 | UART4_IRQHandler（IRQ52） | **UART8_IRQHandler（IRQ83，向量表第十次开槽：IRQ72..120 拆 11+1+37）** |
| audio_out.c | `i2s_gpio_release()` 把 PB9 还原 UART4_TX | 删除归还逻辑，PB9 仅由 `i2s_gpio_init()` 配为 I2S2_WS |

**同步**：`src/uart_link.{c,h}`、`src/startup_gcc.s`、`src/audio_out.{c,h}`、`src/audio_test.c`、`src/main.c` 注释、`src/spi_link.h` 注释；`README.md`/`README_EN.md` 接线表、`docs/ESP32_LINK_PROTOCOL.md`、`docs/HEADER_PINOUT.md`、`docs/MIC_RECORD_DESIGN.md`、`docs/IMPROVEMENT_BACKLOG.md`；`tools/tx_burst.py`（改 PE1/PE0 + UART8 基址/AFRL）、`tools/esp_log_watch.py` 判据文案。

**验证**（固件 bin `c5a5aea7…` / elf `0ce15a70…`，text 1,693,228（−104 B）、FLASH 1,697,724 B（80.95%））：

- 上板 `g_uart_rc=0`、`g_uart_baud=921600`、`g_shell_rc=0`、`g_fault=0`、`g_boot_magic` 正常；
- SWD 读 GPIOE `MODER=0xaaaabfaa`、`AFRL=0xc000c988` ⇒ PE0/PE1 均 AF8（UART8）；
- `g_cmd_req=1` → `g_cmd_tx 0→1`、`g_uart_err_fe=0` ⇒ UART8 发送路径通；
- UI 播音乐：`g_ao_playing=1`、`g_ao_rc=0`，GPIOB `AFRH` 读出 PB9=AF5(I2S2_WS)；
- 宿主 `host_check/ci_check_host.sh`：selftest 0 失败、13/13 raw565 两遍逐字节一致；
- 哈希闸门 2/2 PASS；CI 两个 job success。

⚠ 旧板若仍按 PB9/PB8 接串口线，新固件的 UART 回退通道不通（SPI1 主链路 PA5/PA7/PB4/PC5/PC0 不变，不受影响）；新板按 README 表改接 PE1/PE0。

---

## 十六、ESP32 按公网 IP 自动选天气城市（2026-12-17，ESP32 侧先行）

- **边界**：`192.168.1.5` 是内网 IP，不能反推位置；查的是访问互联网时的公网出口 IP，只到城市级，NAT/VPN 可能定位到其他城市。
- **ESP32 侧**（仓库 `E:/workbuddy/esp32-com8`，本地未提交）：`uplink_task` 在 WiFi 连上后调用一次 `geoip_resolve_once()`，HTTP GET `ip-api.com`（`lang=zh-CN`）取 `city`，用 **42 城**静态映射表换成 sojson 城市码；失败/未收录一律回退 `CONFIG_UPLINK_CITY_CODE`。单任务、复用 `s_resp[]`、每次 `cleanup()`，超时 5 s。
- **协议兼容**：`$WD` 末尾追加可选第 7 字段 `<city>`（UTF-8，如 `柳州市`），记入 `docs/ESP32_LINK_PROTOCOL.md` §2.1.1（v1.1）。旧 STM32 只取前 6 字段，已验证 `g_net_bad_pkts=0`，无需同步升级。
- **实测**：本机公网出口被识别为「柳州」→ 城市码 `101300301`，ESP32 日志 `天气: 柳州市 温度 5.0 C ... 小雨`，STM32 `g_net_temp_x10=50`、`g_net_code=3`、第一页显示「柳州市 小雨 / 5℃」（截图 `build/city_weather_home.png`）。
- **STM32 侧已补齐（2026-12-17 晚）**：`src/uart_link.c` 解析 `$WD` 第 7 个负载字段到 `g_net_city[24]`（UTF-8 整段拷贝，缺省/'-'/'?' 视为无城市），`BoardNet_WeatherText()` 在天气/温度前加城市名；`net_weather()` 与桌面刷新逻辑不变，翻译层对未知城市名原样输出。宿主自检 0 失败、13/13 raw565 两遍一致；板级 `g_net_bad_pkts=0`，`g_net_city` 读回“柳州市”。固件 bin `d03eeb64…` / elf `0ee779fb…`，text `1,693,388`（+160 B）、bss +24 B，哈希闸门 2/2 PASS。

---

## 十七、桌面天气卡片重绘 v2（2026-12-17）

- **设计已审核**：卡片由 276×79 增至 **276×104**（起点 x=22,y=123 不变，底部 y=227 距第一页图标 y=238 留 11px）。指定旧文案已彻底删除（含翻译表条目），无替代句。
- **信息层级**：第一行地点 + 更新时间；主区当前温度（title 字体）+ 天气状态 + 天气图标；下一行高低温；底栏湿度 / PM2.5 / AQI。整卡可点击打开天气 App。
- **数据链路**：`$WD` 升 v1.2 追加 `<high>,<low>`（今日高低温×10，-999=无）；ESP32 `time_weather.c` 从 sojson `forecast[0].high/low`（「高温 9℃」）解析，STM32 存 `g_net_high_x10/low_x10` 并记录收到时刻 `g_net_wd_hh/mm` 供「更新 HH:MM」。
- **新增接口**：`BoardNet_HomeWeather(BoardNetHomeWeather*)` 一次性给卡片六段字符串（格式化在 src/uart_link.c，UI 只贴 label）；宿主桩同步实现空数据态。
- **踩坑**：卡片点击最初在 Clicked 用坐标判断，桌面第 2/3 页图标从 y=28 起排，点击坐标会落进同一屏幕区域 ⇒ 天气 App 被误开、自检 13 条失败。改为 Pressed 阶段锁定意图 + 限定 `home_index==0` + 拖动撤销，自检恢复 0 失败。
- **实测**：板级 `g_net_high_x10=90`（9.0℃）、`g_net_low_x10=60`（6.0℃）、`g_net_wd_hh/mm=22:23`、`g_net_bad_pkts=0`；截图 `build/weather_card_final.png`；整卡点击 `current_app=5`（WEATHER）通过；宿主闸门 0 失败 / 13/13 两遍一致。
- **固件**：text 1,693,388 → 1,693,924（+536 B）、data 4,504、bss 773,724；新参考哈希见 `ci/firmware_reference.sha256`。

---

## 十八、天气卡片重排 v3（删辅助指标）+ ESP32 固件入主仓库（2026-12-17）

- **卡片**：仍为 **276×104**（位置不变）。删除湿度 / PM2.5 / AQI 整行及数据接口字段（`BoardNetHomeWeather` 的 `aux/aux_narrow`、stub 与 `uart_link.c` 格式化同步删）。新布局：城市 24px + 更新时间 18px（顶行）→ 温度 36px（title，主视觉）→ 状态 24px 与高低温 18px（底行左右）；天气图标右侧。温度/城市/状态层级 36 > 24 > 18。
- **踩坑**：`cond[12]` 装不下「等待天气」12 字节 UTF-8 + NUL（13 字节），被截断成 `?`；扩到 `cond[16]`。宿空空态截图 `等待天气` 完整。
- **ESP32 固件入主仓库**：`firmware/esp32_uplink/`（源码子集，约 401 KB）：`main/`（17 文件：WiFi STA / BT SPP / NTP 天气 / 归属地选城 / 上行协议）、`tools/`、`docs/`、`CMakeLists.txt`、`partitions.csv`、`sdkconfig.defaults`（占位凭据）、`README.md`、`.gitignore`（排除 build / sdkconfig / logs）。副本文档里的旧板 COM/MAC/IDF 版本/本机路径已更新为新板口径（MAC `c0:49:ef:b4:3f:bc`、IDF v6.1）。
- **验证**：宿主闸门 0 失败 + 13/13 两遍一致；上板 `g_net_high_x10=90/low=60/temp=50/code=3/bad_pkts=0`，`g_fault=0`、`g_shell_rc=0`；截图 `build/weather_card_v3.png`；固件哈希闸门 2/2 PASS（bin `456ff086…` / elf `64671997…`）。

---

## 十九、天气卡片 v4：温度放大居中（2026-12-17）

- **布局**：卡片 276×104 不变。温度由 title 字模（墨迹 19px）换为 display 字模（墨迹 39px），用 `PhoneUI_label_ex(..., 1)` **水平居中**于卡片中心 x=138（不随位数偏移）；城市/更新时间仍在顶行左右，更新时间右移贴边（x=192）；状态与高低温合并为「小雨  高 9°  低 6°」用 `PhoneUI_label_ex(..., 2)` 居中于底行（y=80）；图标 52×52 保持右侧 (212,26)。
- **合并串**：`home_weather_sync()` 内按 highlow 是否为空拼 `"%s  %s"`，只有状态时就是单串（空态「等待天气」）；`home_wx_cond`/`home_wx_highlow` 改名 `home_wx_sub`。
- **踩坑**：`PhoneUI_label()` 没有字号参数（永远 regular）；居中且带字号要用 `PhoneUI_label_ex()`（默认 left=0）。
- **验证**：宿主闸门 0 失败 + 13/13 两遍一致；上板 `g_net_high_x10=90/low=60/temp=50/code=3`、`g_net_bad_pkts=0`、`g_fault=0`、`g_shell_rc=0`；截图 `build/weather_card_v4.png`；哈希闸门 2/2 PASS（bin `f663743e…`/elf `96330122…`，text 1,693,612 B）。

---

## 二十、主循环延迟打点方案 + 并发压测脚本（2026-12-17，仅方案/脚本）

- 新增 `docs/MAIN_LOOP_LATENCY_PLAN.md`：
  - 明确 `g_tick_ms_max` 是拍间隔（含 16ms 目标节拍 delay），不等于阻塞耗时；
  - 设计 `g_perf_*`（12 槽位：TOUCH/UART/RNG/SPI/BT/RENDER/WAV/REC/IMG/IMG_MK/QSPI_PROV/PWM；每槽 max 周期/ms、调用次数、>2ms 次数）+ 拍内忙时 max/超 16ms 计数；约 224 B `.bss`，零行为变更；含清零钩子与开销验证方法。
  - 验收指标：热路径六槽 ≤2ms、音频欠载增量 0、手动导入与蓝牙导入均成功、触摸翻页生效、g_fault=0。
  - 若实测欠载，缓解顺序：暂停/延后擦写切片 → 空闲预擦除 → 加音频缓冲（带 RAM 预算评估）。
- 新增 `tools/loop_concurrency_check.py`：
  - 场景：音乐（`g_wav_test=1`）+ 图库 BMP 导入（`g_img_test=1`）+ 桌面触摸滑动（`g_bdtap_seq`）+ 蓝牙自测收文件（`g_bt_recv_req=1`）；
  - 硬 PASS：手动导入 rc=0/字节对/分片>=4/图库+1；蓝牙 done+1/rc=0/字节对/imp_final=0/最终 +2；`g_ao_under_dma`、`g_wav_underrun` 增量 0；`home_index` 变化；`g_fault=0`、`g_shell_rc=0`；
  - 固件未打点时自动跳过 `g_perf_*` 表，仍可用既有诊断跑通；支持 `--no-bt/--no-music/--no-touch/--keep-gallery/--w/--h` 等。
- 状态：**方案与脚本已出，固件打点尚未实施**（按方案 §6 待评审后做 S1）。

---

## 二十一、主循环延迟打点实施 + `--no-bt` 基线（2026-12-17）

- 按 `docs/MAIN_LOOP_LATENCY_PLAN.md` §6 实施 S1：`src/main.c` 新增 `g_perf_svc_{cyc_max,ms_max,calls,over2ms}[12]`、`g_perf_loop_{cyc_max,ms_max,over16}`、`g_perf_enable/g_perf_reset`（普通 `.bss`）；主循环顶部清零钩子；13 处服务调用点用 `PERF_T0/PERF_T1` 包裹（不改顺序/逻辑）；拍内忙时在进入 `delay_ms` 前用同一 `busy_cyc` 统计并复用为 `spent_ms`。text +880 B / bss +220 B，FLASH 1,699,008 B（81.02%）；bin `07a3d8bb…` / elf `b2200b43…`，闸门 2/2 PASS。
- **开销（S2）**：12 槽位调用数均正常增长；空闲槽 `max_ms` 全 0（<1 ms）；`g_perf_enable=1/0` 强制重绘 25 次对比 `g_refr_cyc` 中位 903/875 vs 874/881 cycles（噪声内）；静态估算约 300~400 cycles/拍，≪1%。
- **`--no-bt` 基线（S3，192×128 BMP + 音乐 + 触摸）**：热路径 6 槽 `max_ms=0`；**IMG max 57 ms（>2ms 13 次）、WAV 19 ms（9 次）、RENDER 9 ms（6 次）**；`loop busy max 68 ms`、`over16=14`；`g_tick_ms_max=69`；导入/触摸/健康全部 PASS；首版脚本报的 `g_ao_under_dma` 增量 26 **经归因实验证实是取样时机误报**（见下）。
- **S5 归因与复测（2026-12-17）**：脚本原先在 `stop_music()` 之后才读欠载计数；`wav_play_stop()` 淡出期清 feeder、环被抽干，停播本身会让 `g_ao_under_dma` 每次 +10~13（纯播放无导入亦如此，H 实验）。零轮询实验 B（音乐+BMP 14 片/54 ms）与盲窗口 G 的窗口内 `under_dma=0`、环最低 6144/4096 半字（63/42 ms）⇒ **单次 48~57 ms 擦写切片在音频环余量（≈84 ms）内，不需要做延后擦写**（延后会让导入卡到整首 77 s 曲目结束）；残余观察项为 JPEG 长切片（历史最坏 ~98 ms）。
- **脚本修正**：`tools/loop_concurrency_check.py` 把音频欠载锁存移到 `stop_music()` 之前；修正后 `--no-bt` **PASS（0 失败）**：`under_dma/underrun/wav_underrun` 均 0，IMG 55 ms / loop busy 66 ms / over20=2，导入 14 片+触摸翻页正常，`g_fault=0`。固件未改（哈希同 268599e：`07a3d8bb…`/`b2200b43…`）。

---

## 二十二、P0 收尾：ESP32 进 CI + SPI/UART 心跳降级与协议 v1.3（2026-12-18）

- **CI**：`.github/workflows/firmware-build.yml` 新增 `esp32-build` job（`espressif/idf:v6.1` 容器构建 `firmware/esp32_uplink/`，上传 bin/elf）；现为 3 个 job（STM32 构建+哈希闸门 / 宿主自检+UI 确定性 / ESP32 构建）。本机干净目录同配置构建通过（bin 1,324,336 B，2m38s）。
- **链路健康（v1.3）**：
  - ESP32 SPI 从机 `status bit1` 恒 1（存活位）；STM32 每笔事务判存活：**1200 ms** 无存活 → 降级（`spi_link_active()=0`，命令改走 UART8，SPI 命令环未发字节丢弃 `g_spi_cmd_drop`）；降级每 **100 ms** 探测，连续 **3** 笔存活 → 恢复。
  - ESP32 SPI 静默 **>1 s** 自动把帧输出切回 UART0（GPIO1→STM32 PE0）；再次收到 SPI 事务即切回 SPI 出站环。
  - `$?PING` 响应追加协议/能力：`$!RS,PING,1,<uptime_ms>,1.3,3`（`caps` bit0=存活位+自动回退，bit1=序号去重）；STM32 解析 `g_net_proto_{major,minor,caps,bad,seen}`，主版本≠1 置 `g_net_proto_bad=1`；`proto<1.3` 自动退回无前缀旧命令格式。
  - 命令序号 `#<seq>$?...`（位于 `$` 前，不参与 XOR）；STM32 对握手/逐城天气/`$?RADIO`/`$?BTF` OPEN/TEST/ABORT 的重试复用同一 seq；ESP32 收到重复 seq：有 `$!RS` 缓存则原样重放、**不重复执行**（`GET` 每次新 seq，对端按序号重发同块）；无 RS 缓存的重复（如 `?RD`）放行（幂等）。
  - 测试钩子：`g_spi_sim_dead`（写 1 停 SPI 事务并立即降级，写 0 恢复探测）；新增 `tools/link_health_check.py`（V/D/F/H 全项回归）。
- **上板实测**（固件 bin `dd62ca6a…` / elf `bdb0ce4b…`；text 1,695,476（+984 B）/ data 4,516 / bss 774,020（+96 B）；FLASH 1,700,000 B（81.06%））：
  - 正常：`proto=1.3 caps=3 bad=0 seq_en=1`；`g_spi_healthy=1`、`alive_tx` 持续涨、`miss/degrade/err=0`；`spi_biz_check` PH0/1/2 PASS；`cmd_link_check --ping` P0/P1 PASS。
  - 去重：新 `$?PING` 更新 `g_net_esp_uptime_ms`；`g_cmd_dup_req=1` 用同 seq 重发 → `g_cmd_rx +1` 而 `g_net_esp_uptime_ms` 不变（重放缓存响应，未重执行）。
  - 回退/恢复：`g_spi_sim_dead=1` → `healthy=0`、`degrade_n+1`、`spi_tx` 冻结；`$?PING`/`$?RD` 经 UART8 成功（`uart_rx_bytes` 涨、`net_rd_pkts` 涨、`cmd_rx+1`）；写 0 → `healthy=1`、`recover_n+1`，`$?RD` 回到 SPI（`spi_rx_bytes` 涨）；全程 `g_fault=0`、`g_shell_rc=0`。`tools/link_health_check.py` 复跑 **PASS（0 失败）**。
- **文档一致性**：`LICENSE.md`（ESP32 源码位置）、ESP32 `README.md` 口/脚表（SPI 主链路 + 命令口 GPIO22 + UART0 回退）、`CMakeLists.txt`/源码注释 v6.0.3→v6.1、`HARDWARE-UPLINK-STM32H7.md` 历史设计抬头、`docs/ESP32_LINK_PROTOCOL.md` 升 v1.3（§1.2 健康/回退、§2.2 序号去重、§4 版本表）、`docs/IMPROVEMENT_BACKLOG.md` 补 R2-P0 表与 P1-2 状态、中英 README 补 CI 三 job 说明。
