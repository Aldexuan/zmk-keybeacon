# Contract: BLE Keymap Characteristics (KBP 1.3) — Firmware Side

**Status**: Draft | **Date**: 2026-11-26

This is the firmware-side copy of the wire contract. The normative source once ratified lives in `keybeacon/protocol/README.md §1.3`. This copy is a working reference during 006-keymap-firmware implementation; it must stay byte-for-byte identical to the upstream contract.

See `keybeacon/specs/006-keymap-viewer/contracts/ble-keymap.md` for the full contract text.

## Firmware Implementation Constraints

### UUID Registration

```c
#define KEYBEACON_META_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA5, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))

#define KEYBEACON_DATA_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA6, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))
```

### Static Buffer

```c
static uint8_t keymap_data_buf[CONFIG_ZMK_KEYBEACON_KEYMAP_MAX_BYTES];
static uint16_t keymap_data_len;

static uint8_t keymap_meta_buf[256];
static uint8_t keymap_meta_len;
```

Both buffers are populated once in `SYS_INIT(build_keymap_payload, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY)`.

### READ Handlers

```c
static ssize_t read_keymap_meta(struct bt_conn *conn,
                                const struct bt_gatt_attr *attr,
                                void *buf, uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset,
                             keymap_meta_buf, keymap_meta_len);
}

static ssize_t read_keymap_data(struct bt_conn *conn,
                                const struct bt_gatt_attr *attr,
                                void *buf, uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset,
                             keymap_data_buf, keymap_data_len);
}
```

`bt_gatt_attr_read` automatically handles READ_BLOB offset slicing; no manual chunking is required.

### 已知缺陷（2026-11-28 实机验证）

本节记录实机（TOTEM，模块 v1.3.2）验证后发现的两个问题，详见
`../findings.md`。

1. **`key_entry` 实际是 12 字节，不是 10 字节。**
   固件 `__packed` 结构体为 `int16 x,y` + `uint8 w,h` + `int16 r,rx,ry`，
   合计 12 字节，并已有 `BUILD_ASSERT` 锁定。所有按 10 字节计算的偏移与总长都是错的。
   TOTEM 38 键 4 层的实际总长为 `12*38 + 5*4*38 = 1216` 字节。

2. **单个 ATT 属性最大 512 字节，`offset` 切片救不了超长 payload。**
   `bt_gatt_attr_read` 的 `offset` 只能切片一次 read transaction，无法让单个属性返回
   超过 512 字节。1216 > 512，因此 KBP 1.3 的原始设计读不全 binding 表
   （实机只拿到 512 字节，`binding_entry` 段截断在第 12 条）。

   **已在 KBP 1.4 修复**，见下节「AA7 分页协议」。

## AA440AA7 — Page Cursor（KBP 1.4）

**UUID**: `AA440AA7-F5ED-4C48-84A1-8062D20D3D55`

**Properties**: WRITE only (ATT Write Request, i.e. write-with-response). No READ,
no NOTIFY, no CCC descriptor.

**Payload**: exactly 2 bytes, `uint16_t` little-endian — a **byte offset** into the
complete `KeymapData` payload (not a page index).

### Paging handshake

```
write AA7 = 0x0000   → read AA6 → 512 bytes  (payload bytes 0…511)
write AA7 = 0x0200   → read AA6 → 512 bytes  (payload bytes 512…1023)
write AA7 = 0x0400   → read AA6 → 192 bytes  (payload bytes 1024…1215)
write AA7 = 0x04C0   → read AA6 → 0 bytes    (== payload length, terminator)
```

The host stops when a page comes back shorter than 512 bytes (or empty). A host
MUST also verify that the reassembled length matches
`key_count*12 + layer_count*key_count*5` from `KeymapMeta`.

### Firmware behaviour

```c
static ssize_t write_keymap_cursor(...) {
    /* len must be 2; offset must be 0 */
    if (requested > keymap_data_len) return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    keymap_page_offset = requested;
    return len;
}

static ssize_t read_keymap_data(...) {
    uint16_t start = keymap_page_offset;
    uint16_t page_len = MIN(keymap_data_len - start, 512);
    return bt_gatt_attr_read(conn, attr, buf, len, offset,
                             keymap_data_buf + start, page_len);
}
```

The ATT-level `offset` remains available for Read Blob within a page, which is what
lets CoreBluetooth and BlueZ return the full 512 bytes from a single
`readValue` call rather than MTU-sized fragments.

### Version gating

A host detects paging support by the **presence of `AA440AA7`** — same mechanism
KBP already uses for `AA5`/`AA6`. If AA7 is absent, the firmware is pre-1.4 and
`AA6` is a flat, truncated read.

### Compatibility with KBP 1.3 hosts

A host that never writes AA7 leaves the cursor at 0, so `AA6` returns the first
512 bytes — identical to the KBP 1.3 behaviour. The cursor is reset to 0 on
disconnect so no stale offset can leak into a new session.

### Known limitation

The cursor is global, not per-connection. ZMK exposes one active host connection
at a time, so this holds in practice; two hosts paging concurrently would
interleave. Making it per-connection would require a `bt_conn` keyed table and
has not been implemented.

### Kconfig

```kconfig
config ZMK_KEYBEACON_KEYMAP
    bool "KeyBeacon KBP 1.3 Keymap characteristics"
    default y
    depends on ZMK_KEYBEACON

config ZMK_KEYBEACON_KEYMAP_MAX_BYTES
    int "Maximum KeymapData payload size in bytes"
    default 4096
    depends on ZMK_KEYBEACON_KEYMAP
```

### ATT Handle Map Update

When `CONFIG_ZMK_KEYBEACON_KEYMAP=y`, two new entries are appended to the GATT service after the existing AA4 block:

```
AA5 chrc decl   (KeymapMeta)
AA5 chrc value
AA6 chrc decl   (KeymapData)
AA6 chrc value
```

No CCC descriptors — neither characteristic uses NOTIFY.

### CRC32

```c
#include <zephyr/sys/crc.h>

uint32_t crc = crc32_ieee(keymap_data_buf, keymap_data_len);
```

Stored at bytes [0..3] of `keymap_meta_buf` in little-endian order.
