# Findings: 006-keymap-firmware

**Date**: 2026-11-28 | **Scope**: KBP 1.3 `AA440AA5` / `AA440AA6` 实机验证

本文件记录在真实硬件（TOTEM，shield `totem_left`/`totem_right`，ZMK pin `4dd95d7`，
模块 `v1.3.2`）上用 `keybeacon/conformance/keymap_probe_macos.py` 采集到的问题。
每条问题都附带可复现的证据、已证实的根因、以及尚未验证的假设（明确标注）。

问题 1 与问题 2 相互独立：单独修好任何一个都无法得到正确的键位图，两个都必须修。

---

## 问题 1：坐标被序列化为合成网格（物理布局未生效）

### 症状

探针读到 `AA6` 后，按 12 字节步长解析 `key_count=38` 条 `key_entry`，全部为：

```
key[0] x=0    y=0  w=10  h=10  r=0 rx=0 ry=0
key[1] x=100  y=0  w=10  h=10  r=0 rx=0 ry=0
key[2] x=200  y=0  w=10  h=10  r=0 rx=0 ry=0
...
```

即 38 个等距方块，间距 100，`w=h=10`。而 TOTEM 真实布局是
`x=70 y=136 r=-1000 rx=120 ry=186`、`w=h=1`（见 `totem-layouts.dtsi`）。

### 根因（已由 ZMK 源码证实）

`keybeacon.c` 的 `build_keymap_data()` 只有两条路径：

| 路径 | 触发条件 | 产出 |
|------|----------|------|
| 真实布局 | `layout && k < layout->keys_len` | `x/y` 取自 DTS，`w = width/100 = 1` |
| 合成回退 | 否则（`keybeacon.c:586-594`） | `x = k*100, y = 0, w = h = 10` |

探针读到的 `w=h=10`、步距 100 与合成回退分支**逐字节吻合**，而真实分支不可能产出
`w=10`（DTS 全为 `100/100 = 1`）。因此可以确定：`pick_keymap_layout()` 返回了 `NULL`，
或返回了一个 `keys_len == 0` 的布局。

`pick_keymap_layout()` 返回空的原因在 ZMK 这一侧（`zmk/app/src/physical_layouts.c`，
pin 的 `4dd95d7`）：

```c
#define USE_PHY_LAYOUTS \
    (DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) && !DT_HAS_CHOSEN(zmk_matrix_transform))
```

`USE_PHY_LAYOUTS` 要求 **存在** `zmk,physical-layout` 节点，同时 **不存在**
`chosen zmk,matrix_transform`。

而 `totem.dtsi` 里三个 chosen 同时出现：

```dts
chosen {
    zmk,physical-layout = &totem_layout;
    zmk,kscan = &kscan0;
    zmk,matrix_transform = &default_transform;   /* ← 使 USE_PHY_LAYOUTS 为 0 */
};
```

于是预处理走到 `#elif DT_HAS_CHOSEN(zmk_matrix_transform)` 分支，该分支合成的布局是：

```c
static const struct zmk_physical_layout _CONCAT(_zmk_physical_layout_, chosen) = {
    .display_name = "Default",
    .matrix_transform = ...,
    /* 没有 .keys！ */
};
```

没有 `.keys` 初始化器 → `keys_len` 取 0 → `pick_keymap_layout()` 的三个候选
（selected / 全部布局 / 回退）全部 `keys_len == 0` → 返回 `NULL` → 合成网格。

同一片段里 ZMK 还发了一条 `#warning`：*"Ignoring the physical layouts and using the
chosen matrix transform. Consider setting a chosen physical layout instead."*
这样的告警在 ZMK 构建日志里应当可以搜到，可作为交叉验证。

### 影响

即使问题 2 修好、数据长度正确，键位图仍会渲染成单排等距方块，且旋转键
（`r/rx/ry`）全部为 0。对 TOTEM 这种分列、带拇指区旋转键的键盘，等于不可用。

### 修复方向

1. **键盘侧（首选，一行）**：`zmk-config-totem` 的 `totem.dtsi` 删除
   `chosen` 中的 `zmk,matrix_transform = &default_transform;`。
   `totem_layout` 节点内已经通过 `transform = <&default_transform>` 引用同一个
   transform 节点，不再需要 chosen 再指一次。
2. **模块侧（防御）**：布局不可用时当前是静默回退成等距方块，这与「Observable
   Degradation」原则不符。建议在 `keymap_meta_buf` 里增加一个 flag 位，让宿主能区分
   「真实布局」与「合成回退」，而不是把两者当成一样的数据渲染。

### 状态

- 根因：**已证实**（ZMK 源码 + 探针字节吻合）
- 修复：**待验证**（改 DTS → 重新编译 → 探针复测 `w=1`、`x=70 y=136 r=-1000`）

---

## 问题 2：`AA6` 被截断在 512 字节（单属性物理上限）

### 症状

```
KeymapMeta  : layer_count=4  key_count=38   → 期望 KeymapData = 38*12 + 4*38*5 = 1216
KeymapData  : 实际 512 字节
```

512 字节正好覆盖 38 条 `key_entry`（456 字节）+ 56 字节，即 `binding_entry` 段被截断在
第 12 条（56/5 = 11 余 1），**连第 0 层都没读完**。

### 根因（协议层，已证实）

Bluetooth Core Specification 规定 **单个 ATT 属性的值最大 512 octets**。这不是固件 bug，
也不是可以直接调大的 Kconfig——`1216 > 512`，任何「把整个 payload 塞进一个
characteristic、再让 `bt_gatt_attr_read` 处理 offset」的设计在当前形态下都无法工作。

512 也**不是** MTU 相关的边界（MTU 切片会停在 MTU−1，通常 243 或 495），
它是 2 的幂 `0x200`，与「属性值长度上限」完全一致。

### research.md 中的错误假设（需要更正）

`research.md` 的风险表曾写：

> Keymap payload 超过 ATT MTU → `bt_gatt_attr_read` 的 offset 参数自动切片

第 69 行的结论是「`offset` 参数直接对应 ATT READ_BLOB offset，因此固件侧只需保持
payload 静态可寻址」。这条结论**只对 MTU 成立，对属性值上限不成立**：
offset 只能切片一次 READ transaction，无法让单个属性返回超过 512 字节。

### 影响

大键盘（TOTEM 38 键 × 4 层已达 1216 字节，50 键 × 5 层约 2.5KB）永远读不全
binding 表。宿主即使拿到正确的 key 坐标，也只能显示第一层的前 11 个键。

### 修复方向（需协议变更，KBP 1.4）

两条候选路径，都要求 bump KBP minor：

| 方案 | 做法 | 代价 |
|------|------|------|
| **A（已采纳）游标分页** | 新增 `AA440AA7`（WRITE，2 字节 LE page offset）。宿主写 offset → 读 `AA6` 拿该页 ≤512 字节 → 循环到读空 | 多一个 characteristic；宿主多一次 write/read 往返 |
| B 多值拆分 | 把 payload 拆成 `AA6/AA8/AA9…` 多个只读 characteristic | GATT 表膨胀，布局变化时要改表结构 |

**推荐 A**，理由：
- 传输仍是「同一份连续字节流的窗口」，`KeymapMeta.crc32` 的语义（对完整 payload 计算）
  完全不变，宿主可以边拼边校验
- 页大小固定 512，宿主不需要关心 MTU
- 向后兼容：老宿主不写游标就读 `AA6`，行为等同于当前（返回第 0 页），不会崩

### 状态（2026-12-03 更新）

- 根因：**已证实**（512 = 规范上限；截断点落在 12 字节结构中间，证明不是内容边界）
- 修复：**已实现，待烧录验证**
  - `AA440AA7` page cursor 已加入 `keybeacon.c`（WRITE only，2 字节 LE 偏移）
  - `read_keymap_data` 按 `keymap_page_offset` 返回 ≤512 字节窗口
  - 断开连接时游标归零，避免旧宿主继承到脏偏移
  - 版本 bump 至 **1.4.0**（MINOR：向后兼容的增补）
  - app 侧 `PagedReadHandler` 已实现 write→read 循环，`KeymapGoldenSampleTests`
    锁定 512+512+192 的切页边界
  - 探针已实现分页读取，并在 AA7 缺失时提示「快照为 pre-1.4 固件」

---

## 问题 1 的修复记录（2026-12-03）

已修复，实机验证通过。

**改动**：`zmk-config-totem/config/boards/shields/totem/totem.dtsi` 删除 `chosen` 中的
`zmk,matrix_transform = &default_transform;`（commit `d37b241`）。

**探针验证**（烧录后，`keymap_probe_macos.py`）：

```
key[0] x=70  y=136 w=1 h=1 r=-1000 rx=120 ry=186   ← 与 totem-layouts.dtsi 一致
key[1] x=176 y=54  w=1 h=1 r=-400  rx=226 ry=104
key[5] x=873 y=59  w=1 h=1 r=0     rx=0   ry=0
```

`w=h=1` 而非 `w=h=10` 是判定依据：只有真实布局分支才会产出 `width/100 = 1`。
CRC 同时由 `0x5DD49D41` 变为 `0xB4E86DE9`，符合内容变化预期。

---

## 复现方法

```bash
# 键盘保持与本机连接（无需断开 HID）
cd /Users/wangyuting19/kbd/keybeacon
conformance/.venv/bin/python conformance/keymap_probe_macos.py --timeout 12
```

退出码：`0` = 字节正常（若仍黑屏则转 app 侧排查）；`1` = 固件/传输问题；`2` = 环境问题。

探针当前对问题 1 **不会报警**（它只检查 `key_count`、总长度、`w=h=0`），
因此问题 1 是在人工比对坐标真值时才发现的。修复时应把「`w`/`h` 是否为合成值
（`x == k*100 && w == 10`）」加进判据，让探针自动判定。
