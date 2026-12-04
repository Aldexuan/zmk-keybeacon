/*
 * Copyright (c) 2026 The TOTEM ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * KeyBeacon shared logic:
 *   - KBP 1.0: expose the active layer + modifier state (AA440AA1-…)
 *   - KBP 1.1: optionally expose Connectivity (AA440AA2-…) and Battery
 *              (AA440AA3-…) characteristics, each gated by a Kconfig
 *              sub-option so a v1.1.0 module can emit a v1.0-equivalent
 *              GATT shape when both sub-options are disabled.
 *   - KBP 1.2: optionally expose a per-connection Host-Link characteristic
 *              (AA440AA4-…, READ only, no NOTIFY/CCC) that answers each bonded
 *              host with ITS OWN profile slot, so a host can tell "in use
 *              here" from "active on another computer" with zero config.
 *
 * This file is keyboard-independent and MUST NOT be edited to add the
 * feature to another keyboard — see README.md.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <string.h>

#include <zmk/keymap.h>
#include <zmk/hid.h>
#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/keycode_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY) || IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY) || \
    IS_ENABLED(CONFIG_ZMK_KEYBEACON_HOST_LINK)
#include <zmk/ble.h>
#include <zmk/events/ble_active_profile_changed.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
#include <zmk/endpoints.h>
#include <zmk/events/endpoint_changed.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY) || IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
#include <zmk/battery.h>
#include <zmk/events/battery_state_changed.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>
#endif

/* ================================================================== */
/* Service and characteristic UUIDs                                   */
/* ================================================================== */

#define KEYBEACON_SERVICE_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA0, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))

#define KEYBEACON_CHRC_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA1, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
#define KEYBEACON_CONN_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA2, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
#define KEYBEACON_BATT_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA3, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_HOST_LINK)
#define KEYBEACON_LINK_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA4, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_KEYMAP)
#define KEYBEACON_META_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA5, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))
#define KEYBEACON_DATA_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA6, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))
/* KBP 1.4 page cursor: WRITE-only 2-byte little-endian byte offset into the
 * KeymapData payload. See the paging block below for why it exists. */
#define KEYBEACON_CURSOR_UUID \
    BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xAA440AA7, 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))
#endif

/* ================================================================== */
/* Attribute-index map (data-model §E5)                                */
/*                                                                    */
/*   Index 0: Primary service decl                                    */
/*   Index 1: AA1 chrc decl    (v1.0.0 bt_gatt_notify target)         */
/*   Index 2: AA1 chrc value                                          */
/*   Index 3: AA1 CCC                                                 */
/*   Index 4: AA2 chrc decl    (new, if CONNECTIVITY=y)               */
/*   Index 5: AA2 chrc value                                          */
/*   Index 6: AA2 CCC                                                 */
/*   Index 7: AA3 chrc decl    (if CONNECTIVITY=y AND BATTERY=y)      */
/*   Index 4: AA3 chrc decl    (if CONNECTIVITY=n AND BATTERY=y)      */
/*                                                                    */
/*   The AA3 index collapses from 7→4 when AA2 is disabled so the     */
/*   unusual Kconfig combination [KEYBEACON=y, CONNECTIVITY=n,        */
/*   BATTERY=y] still resolves correctly.                             */
/*                                                                    */
/*   AA4 (HOST_LINK, READ only, no CCC): appended after AA3 when      */
/*   HOST_LINK=y. No KBP_ATTR_AA4 macro needed (no notify).           */
/*                                                                    */
/*   AA5 (KeymapMeta, READ only, no CCC) and AA6 (KeymapData, READ    */
/*   only, no CCC): appended last when KEYMAP=y, after AA4 when both  */
/*   are enabled. Each occupies 2 attr slots (chrc decl + value).     */
/*   No KBP_ATTR_AA5/AA6 macros needed (no notify).                   */
/*                                                                    */
/*   AA7 (KBP 1.4 page cursor, WRITE only, no CCC): one attr slot     */
/*   (chrc decl + value, no CCC), appended after AA6 when KEYMAP=y.   */
/*   No KBP_ATTR_AA7 macro needed (no notify).                        */
/* ================================================================== */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
#define KBP_ATTR_AA2 4
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
#  if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
#    define KBP_ATTR_AA3 7
#  else
#    define KBP_ATTR_AA3 4
#  endif
#endif

/* ================================================================== */
/* AA1 Layer + Modifier characteristic (KBP 1.0, byte-for-byte v1.0.0) */
/* ================================================================== */

#define PAYLOAD_HEADER_LEN 2
#define LAYER_NAME_MAX     32
#define PAYLOAD_MAX        (PAYLOAD_HEADER_LEN + LAYER_NAME_MAX)

static uint8_t payload_cache[PAYLOAD_MAX];
static uint8_t payload_len_cache;

static uint8_t payload_buf[PAYLOAD_MAX];
static uint8_t payload_len_buf;

static ssize_t read_status(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                           uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, payload_cache, payload_len_cache);
}

static void ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value) {}

/* ================================================================== */
/* Peripheral battery slot cache (data-model §E2)                      */
/*                                                                    */
/*   Shared between the Connectivity characteristic (byte 4 bit 1:    */
/*   right_online) and the Battery characteristic (byte [1]:          */
/*   right_percent). Updated by both conn_cb and batt_cb (idempotent) */
/*   from zmk_peripheral_battery_state_changed events; read on every  */
/*   payload rebuild. On integer boards the array has 0 slots and all */
/*   references are compiled out.                                     */
/* ================================================================== */

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
#  ifdef CONFIG_ZMK_SPLIT_BLE_CENTRAL_PERIPHERALS
#    define KBP_PERIPHERAL_SLOT_COUNT CONFIG_ZMK_SPLIT_BLE_CENTRAL_PERIPHERALS
#  else
#    define KBP_PERIPHERAL_SLOT_COUNT 1
#  endif
#else
#  define KBP_PERIPHERAL_SLOT_COUNT 0
#endif

#if KBP_PERIPHERAL_SLOT_COUNT > 0
struct peripheral_battery_slot {
    uint8_t last_percent;
    int64_t last_seen_ms;
    bool connected;
};
static struct peripheral_battery_slot peripheral_slots[KBP_PERIPHERAL_SLOT_COUNT];
#endif

/*
 * Peripheral connection state.
 *
 * `right_online` (AA2.split_flags bit 1) tracks the ACTUAL split link, not a
 * battery-event freshness window. The battery event is only a heartbeat when
 * the charge percentage happens to change — ZMK's battery.c raises
 * zmk_battery_state_changed (and therefore the peripheral BAS notify proxy on
 * the central) ONLY when `last_state_of_charge != state_of_charge` (see
 * app/src/battery.c around the `if (last_state_of_charge != ...)` guard). On a
 * keyboard sitting at a steady charge, that event can be tens of minutes
 * apart, so ANY time-based TTL (10 s in v1.1.0, 75 s in v1.1.1) eventually
 * expires and falsely reports the peripheral offline while the user is typing.
 *
 * The reliable signals live in the ZMK central:
 *   - On disconnect, split_central_disconnected() (central.c) raises a
 *     zmk_peripheral_battery_state_changed with state_of_charge = 0.
 *   - On connect, the initial BAS read/subscribe delivers the real level
 *     (state_of_charge > 0).
 * So `connected` is set true on any event with a real level and cleared on the
 * 0-charge disconnect sentinel. This is event-driven and has no expiry, which
 * is why `last_seen_ms` is now only used by the Battery characteristic (to
 * decide whether a reading was ever received) and not by right_online.
 *
 * Caveat: a peripheral that is connected but reports a genuine 0 % level is
 * indistinguishable from the disconnect sentinel. A flat battery that still
 * holds a BLE link is an edge case we accept; the peripheral disconnects
 * (and re-advertises) long before it is actually at 0 %.
 */

/* ================================================================== */
/* AA2 Connectivity characteristic (KBP 1.1 §14.3)                     */
/* ================================================================== */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)

#define KEYBEACON_CAP_IS_SPLIT           (IS_ENABLED(CONFIG_ZMK_SPLIT) ? 0x01u : 0u)
#define KEYBEACON_CAP_HAS_HOST_CONN      0x02u
#define KEYBEACON_CAP_HAS_PROFILE        0x04u
#define KEYBEACON_CAP_HAS_SPLIT_LINK     ((IS_ENABLED(CONFIG_ZMK_SPLIT) && \
                                            IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)) ? 0x08u : 0u)
#define KEYBEACON_CAP_HAS_OUT_ENDPOINT   0x10u
#define KEYBEACON_CAP_HAS_LEFT_CHARGING  0u /* v1.1.0: no charger GPIO support */
#define KEYBEACON_CAP_HAS_RIGHT_CHARGING 0u /* v1.1.0: no charger GPIO support */

static const uint8_t keybeacon_cap_bits =
    KEYBEACON_CAP_IS_SPLIT | KEYBEACON_CAP_HAS_HOST_CONN | KEYBEACON_CAP_HAS_PROFILE |
    KEYBEACON_CAP_HAS_SPLIT_LINK | KEYBEACON_CAP_HAS_OUT_ENDPOINT;

struct __packed conn_payload {
    uint8_t capability_bits;
    uint8_t host_state;
    uint8_t profile_index;
    uint8_t profile_max_slots;
    uint8_t split_link_flags;
    uint8_t output_endpoint;
    uint8_t charging_flags;
};
BUILD_ASSERT(sizeof(struct conn_payload) == 7,
             "KBP 1.1 §14.3.1: Connectivity payload must be 7 bytes");

static uint8_t conn_payload_cache[7];
static uint8_t conn_payload_buf[7];

static void conn_build_payload(uint8_t *buf) {
    uint8_t host_state = 0;
    uint8_t profile_byte = 0;
    uint8_t profile_max = 0;
    uint8_t split_link = 0;
    uint8_t output_endpoint = 0;

    if (zmk_ble_active_profile_is_connected()) {
        host_state |= 0x01u;
    }

    int zmk_idx = zmk_ble_active_profile_index();
    if (zmk_idx < 0) {
        zmk_idx = 0;
    }
    uint8_t idx_1based = (uint8_t)(zmk_idx + 1);
    if (idx_1based > (uint8_t)ZMK_BLE_PROFILE_COUNT) {
        idx_1based = (uint8_t)ZMK_BLE_PROFILE_COUNT;
    }
    profile_byte = idx_1based & 0x7Fu;
    if (zmk_ble_active_profile_is_open()) {
        profile_byte |= 0x80u;
    }
    profile_max = (uint8_t)ZMK_BLE_PROFILE_COUNT;

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
    split_link |= 0x01u;
    if (peripheral_slots[0].connected) {
        split_link |= 0x02u;
    }
#endif

    /*
     * ZMK API forward-compat (v1.1.4+):
     *   ZMK commit 6e7e0de2 (2026-02-12, "feat(endpoints): add 'no endpoint'
     *   value (#3140)") renamed zmk_endpoints_selected() → zmk_endpoint_get_selected().
     *   Both names return the same struct zmk_endpoint_instance (stable since
     *   commit 860e53b3, 2024-03-27). cmake/zmk_compat.cmake probes
     *   app/include/zmk/endpoints.h for the legacy name and defines
     *   ZMK_KEYBEACON_HAS_LEGACY_ENDPOINT when found.
     */
#if defined(ZMK_KEYBEACON_HAS_LEGACY_ENDPOINT)
    struct zmk_endpoint_instance ep = zmk_endpoints_selected();
#else
    struct zmk_endpoint_instance ep = zmk_endpoint_get_selected();
#endif
    switch (ep.transport) {
    case ZMK_TRANSPORT_USB:
        output_endpoint = 1;
        break;
    case ZMK_TRANSPORT_BLE:
        output_endpoint = 2;
        break;
    default:
        output_endpoint = 0;
        break;
    }

    buf[0] = keybeacon_cap_bits;
    buf[1] = host_state;
    buf[2] = profile_byte;
    buf[3] = profile_max;
    buf[4] = split_link;
    buf[5] = output_endpoint;
    buf[6] = 0; /* charging_flags: 0 in v1.1.0 */
}

static ssize_t conn_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                         uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, conn_payload_cache,
                             sizeof(conn_payload_cache));
}

static void conn_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value) {}

#endif /* CONFIG_ZMK_KEYBEACON_CONNECTIVITY */

/* ================================================================== */
/* AA3 Battery characteristic (KBP 1.1 §14.4)                          */
/* ================================================================== */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)

#define KBP_BATT_PAYLOAD_LEN (IS_ENABLED(CONFIG_ZMK_SPLIT) ? 2 : 1)
BUILD_ASSERT(KBP_BATT_PAYLOAD_LEN == (IS_ENABLED(CONFIG_ZMK_SPLIT) ? 2 : 1),
             "KBP 1.1 §14.4.1: battery payload length must match is_split");

static uint8_t batt_payload_cache[KBP_BATT_PAYLOAD_LEN];
static uint8_t batt_payload_buf[KBP_BATT_PAYLOAD_LEN];
static int64_t batt_last_emit_ms;
static uint8_t central_battery_percent = 255; /* sentinel: no event yet */

static inline uint8_t kbp_clamp_percent(uint8_t v) {
    return (v == 255) ? 255 : MIN((uint8_t)100, v);
}

static void batt_build_payload(uint8_t *buf) {
    buf[0] = kbp_clamp_percent(central_battery_percent);
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
#  if KBP_PERIPHERAL_SLOT_COUNT > 0
    /*
     * Decoupled from the TTL freshness window: the Connectivity
     * characteristic's `right_online` bit already carries the live/stale
     * signal. The battery byte should hold the last-known reading until
     * either (a) the module boots without ever receiving an event, or
     * (b) the peripheral explicitly reports an unavailable sample.
     *
     * The previous (v1.1.1 and earlier) behaviour let the TTL expiry
     * flip the byte to 255 on each 1 Hz tick, which — combined with the
     * independent 1 Hz work queue for AA2 — produced a visible skew: on
     * macOS the right-side battery number flapped between the correct
     * percent and "—" while the online dot stayed green, because the two
     * notifies crossed the TTL boundary at different wall-clock moments.
     */
    if (peripheral_slots[0].last_seen_ms > 0) {
        buf[1] = kbp_clamp_percent(peripheral_slots[0].last_percent);
    } else {
        buf[1] = 255;
    }
#  else
    buf[1] = 255;
#  endif
#endif
}

static ssize_t batt_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                         uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, batt_payload_cache,
                             sizeof(batt_payload_cache));
}

static void batt_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value) {}

#endif /* CONFIG_ZMK_KEYBEACON_BATTERY */

/* ================================================================== */
/* AA4 Host-Link characteristic (KBP 1.2, host-link-context)           */
/*                                                                    */
/*   READ only — no NOTIFY, no CCC. A GATT read callback carries the   */
/*   originating `struct bt_conn *`, so the firmware answers EACH host */
/*   with ITS OWN bonded profile slot. A broadcast NOTIFY would be     */
/*   byte-identical across hosts; a read is inherently per-connection, */
/*   which is the decisive signal that lets a host tell "in use here"  */
/*   from "active on another computer" (FR-001/FR-004).                */
/*                                                                    */
/*   Wire (contracts/aa4-host-link.md HW-2.1):                         */
/*     [0] local_link_profile                                          */
/*         bits0-6: 1-based slot (0 = not determined, P-L2)            */
/*         bit7   : reserved, MUST be 0 (P-L4)                         */
/* ================================================================== */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_HOST_LINK)

static ssize_t link_slot_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                              uint16_t len, uint16_t offset) {
    /* P-L2: 0 means this connection could not be resolved to a bonded slot. */
    uint8_t slot = 0;

    if (conn != NULL) {
        const bt_addr_le_t *peer = bt_conn_get_dst(conn);
        if (peer != NULL) {
            int idx = zmk_ble_profile_index(peer);
            if (idx >= 0) {
                uint8_t one_based = (uint8_t)(idx + 1);
                /* P-L3: never exceed profile_max_slots (AA2 [3]). */
                if (one_based >= 1 && one_based <= (uint8_t)ZMK_BLE_PROFILE_COUNT) {
                    slot = one_based & 0x7Fu; /* P-L4: bit7 stays 0 */
                }
            }
        }
    }

    if (slot == 0) {
        /* FR-003 / FR-013: exactly one structured diagnostic on the degradation
         * path. DBG level so steady-state host polling does not spam the log. */
        LOG_DBG("hostlink.unresolved: conn peer not bonded to any profile slot");
    }

    return bt_gatt_attr_read(conn, attr, buf, len, offset, &slot, sizeof(slot));
}

#endif /* CONFIG_ZMK_KEYBEACON_HOST_LINK */

/* ================================================================== */
/* AA5/AA6 Keymap characteristics (KBP 1.3)                            */
/* ================================================================== */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_KEYMAP)

#include <zephyr/sys/crc.h>
#include <zmk/matrix.h>
#include <zmk/physical_layouts.h>

struct __packed key_entry {
    int16_t  x;
    int16_t  y;
    uint8_t  w;
    uint8_t  h;
    int16_t  r;
    int16_t  rx;
    int16_t  ry;
};

BUILD_ASSERT(sizeof(struct key_entry) == 12, "key_entry must stay 12 bytes on the wire");

struct __packed binding_entry {
    uint8_t  behavior_id;
    uint16_t param1;
    uint16_t param2;
};

BUILD_ASSERT(sizeof(struct binding_entry) == 5, "binding_entry must stay 5 bytes on the wire");

enum kbp_behavior_id {
    KBP_BHV_KP           = 0x01,
    KBP_BHV_MT           = 0x02,
    KBP_BHV_LT           = 0x03,
    KBP_BHV_MO           = 0x04,
    KBP_BHV_TO           = 0x05,
    KBP_BHV_TOG          = 0x06,
    KBP_BHV_SL           = 0x07,
    KBP_BHV_SK           = 0x08,
    KBP_BHV_TRANS        = 0x09,
    KBP_BHV_NONE         = 0x0A,
    KBP_BHV_KEY_REPEAT   = 0x0B,
    KBP_BHV_GRESC        = 0x0C,
    KBP_BHV_CAPS_WORD    = 0x0D,
    KBP_BHV_KT           = 0x0E,
    KBP_BHV_TD           = 0x10,
    KBP_BHV_MACRO        = 0x11,
    KBP_BHV_MOD_MORPH    = 0x12,
    KBP_BHV_BT           = 0x20,
    KBP_BHV_OUT          = 0x21,
    KBP_BHV_RESET        = 0x22,
    KBP_BHV_BOOTLOADER   = 0x23,
    KBP_BHV_MKP          = 0x30,
    KBP_BHV_RGB          = 0x40,
    KBP_BHV_BL           = 0x41,
    KBP_BHV_EXT_POWER    = 0x42,
    KBP_BHV_SOFT_OFF     = 0x43,
    KBP_BHV_STUDIO_UNLOCK= 0x44,
    KBP_BHV_UNKNOWN      = 0xFF,
};

static uint8_t  keymap_data_buf[CONFIG_ZMK_KEYBEACON_KEYMAP_MAX_BYTES];
static uint16_t keymap_data_len;

static uint8_t keymap_meta_buf[256];
static uint8_t keymap_meta_len;

/* KBP 1.4 paging.
 *
 * A single ATT attribute value is capped at 512 octets by the Bluetooth Core
 * Spec. `bt_gatt_attr_read`'s `offset` argument slices one read transaction; it
 * cannot lift that ceiling. A 38-key/4-layer keymap already needs
 * 12*38 + 5*4*38 = 1216 bytes, so the payload must be served as pages.
 *
 * The host writes a byte offset to AA7, then reads AA6 to get the 512-byte
 * window starting there, repeating until a page comes back short. Hosts that
 * never write AA7 read from offset 0, which is exactly the pre-1.4 behaviour —
 * a partial payload rather than an error.
 *
 * The cursor is global (not per-connection) and is reset on disconnect. ZMK
 * keyboards expose one active host connection at a time, so this is sufficient;
 * two hosts reading the keymap concurrently would interleave pages. */
#define KEYMAP_PAGE_SIZE 512

static uint16_t keymap_page_offset;

/* behavior_dev is the devicetree node name (DEVICE_DT_NAME falls back to
 * DT_NODE_FULL_NAME when no `label` property exists), e.g. "key_press" or
 * "mod_tap" — NOT the C symbol name "behavior_key_press". Exact strcmp is
 * required: "key_press" is a suffix of "mouse_key_press", so a substring
 * match would misclassify mouse bindings.
 *
 * Custom user behaviors (e.g. a hold-tap named "gif") have arbitrary node
 * names and stay UNKNOWN; the keymap display shows "?" for those. */
static uint8_t kbp_behavior_id_from_dev(const char *dev) {
    if (!dev) return KBP_BHV_UNKNOWN;
    static const struct { const char *node; uint8_t id; } map[] = {
        { "key_press",        KBP_BHV_KP },
        { "mod_tap",          KBP_BHV_MT },
        { "layer_tap",        KBP_BHV_LT },
        { "momentary_layer",  KBP_BHV_MO },
        { "to_layer",         KBP_BHV_TO },
        { "toggle_layer",     KBP_BHV_TOG },
        { "sticky_layer",     KBP_BHV_SL },
        { "sticky_key",       KBP_BHV_SK },
        { "transparent",      KBP_BHV_TRANS },
        { "none",             KBP_BHV_NONE },
        { "key_repeat",       KBP_BHV_KEY_REPEAT },
        { "grave_escape",     KBP_BHV_GRESC },
        { "caps_word",        KBP_BHV_CAPS_WORD },
        { "key_toggle",       KBP_BHV_KT },
        { "tap_dance",        KBP_BHV_TD },
        { "macro_tap",        KBP_BHV_MACRO },
        { "macro_press",      KBP_BHV_MACRO },
        { "macro_release",    KBP_BHV_MACRO },
        { "macro_pause_for_release", KBP_BHV_MACRO },
        { "macro_wait_time",  KBP_BHV_MACRO },
        { "macro_tap_time",   KBP_BHV_MACRO },
        { "mod_morph",        KBP_BHV_MOD_MORPH },
        { "bluetooth",        KBP_BHV_BT },
        { "outputs",          KBP_BHV_OUT },
        { "sysreset",         KBP_BHV_RESET },
        { "bootload",         KBP_BHV_BOOTLOADER },
        { "mouse_key_press",  KBP_BHV_MKP },
        { "rgb_ug",           KBP_BHV_RGB },
        { "bcklight",         KBP_BHV_BL },
        { "extpower",         KBP_BHV_EXT_POWER },
        { "z_so_off",         KBP_BHV_SOFT_OFF },
        { "studio_unlock",    KBP_BHV_STUDIO_UNLOCK },
    };
    for (size_t i = 0; i < ARRAY_SIZE(map); i++) {
        if (strcmp(dev, map[i].node) == 0) return map[i].id;
    }
    return KBP_BHV_UNKNOWN;
}

/* Pick the physical layout to serialize. Prefer the selected one, but only if
 * it actually carries key coordinates; otherwise fall back to the first layout
 * that has keys. Returns NULL when no layout exposes any keys (callers then use
 * a synthetic linear layout of ZMK_KEYMAP_LEN keys). This keeps build_keymap_data
 * and build_keymap_meta byte-consistent — a mismatch there produces a populated
 * KeymapMeta with an empty KeymapData (blank viewer). */
static const struct zmk_physical_layout *pick_keymap_layout(void) {
    struct zmk_physical_layout const *const *layouts = NULL;
    size_t layout_count = zmk_physical_layouts_get_list(&layouts);
    if (!layouts || layout_count == 0) {
        return NULL;
    }
    int sel = zmk_physical_layouts_get_selected();
    if (sel >= 0 && (size_t)sel < layout_count && layouts[sel] &&
        layouts[sel]->keys_len > 0) {
        return layouts[sel];
    }
    for (size_t i = 0; i < layout_count; i++) {
        if (layouts[i] && layouts[i]->keys_len > 0) {
            return layouts[i];
        }
    }
    return NULL;
}

static uint16_t build_keymap_data(uint8_t *buf, uint16_t max_len) {
    const struct zmk_physical_layout *layout = pick_keymap_layout();

    uint8_t key_count = 0;
    uint8_t layer_count = 0;

    if (layout && layout->keys_len > 0) {
        key_count = (uint8_t)layout->keys_len;
    } else {
        key_count = (uint8_t)ZMK_KEYMAP_LEN;
    }
    for (zmk_keymap_layer_index_t l = 0; ; l++) {
        zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(l);
        if (id == ZMK_KEYMAP_LAYER_ID_INVAL) break;
        layer_count++;
    }

    uint16_t data_size = (uint16_t)(sizeof(struct key_entry) * key_count +
                                    sizeof(struct binding_entry) * (uint32_t)layer_count * key_count);
    if (data_size > max_len) return 0;

    uint16_t off = 0;

    for (uint8_t k = 0; k < key_count; k++) {
        struct key_entry ke;
        if (layout && k < layout->keys_len) {
            const struct zmk_key_physical_attrs *kp = &layout->keys[k];
            ke.x  = kp->x;
            ke.y  = kp->y;
            ke.w  = (uint8_t)(kp->width / 10);
            ke.h  = (uint8_t)(kp->height / 10);
#if IS_ENABLED(CONFIG_ZMK_PHYSICAL_LAYOUT_KEY_ROTATION)
            ke.r  = kp->r;
            ke.rx = kp->rx;
            ke.ry = kp->ry;
#else
            ke.r  = 0;
            ke.rx = 0;
            ke.ry = 0;
#endif
        } else {
            ke.x  = (int16_t)(k * 100);
            ke.y  = 0;
            ke.w  = 10;
            ke.h  = 10;
            ke.r  = 0;
            ke.rx = 0;
            ke.ry = 0;
        }
        memcpy(buf + off, &ke, sizeof(ke));
        off += (uint16_t)sizeof(ke);
    }

    for (uint8_t l = 0; l < layer_count; l++) {
        zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(l);
        for (uint8_t k = 0; k < key_count; k++) {
            const struct zmk_behavior_binding *binding =
                zmk_keymap_get_layer_binding_at_idx(id, k);
            struct binding_entry be;
            if (binding) {
                be.behavior_id = kbp_behavior_id_from_dev(binding->behavior_dev);
                be.param1 = (uint16_t)binding->param1;
                be.param2 = (uint16_t)binding->param2;
            } else {
                be.behavior_id = KBP_BHV_UNKNOWN;
                be.param1 = 0;
                be.param2 = 0;
            }
            memcpy(buf + off, &be, sizeof(be));
            off += (uint16_t)sizeof(be);
        }
    }

    return off;
}

static uint8_t build_keymap_meta(uint8_t *meta_buf, const uint8_t *data_buf, uint16_t data_len) {
    uint32_t crc = crc32_ieee(data_buf, data_len);
    uint8_t layer_count = 0;
    uint16_t key_count = 0;

    const struct zmk_physical_layout *layout = pick_keymap_layout();
    if (layout && layout->keys_len > 0) {
        key_count = (uint16_t)layout->keys_len;
    } else {
        key_count = (uint16_t)ZMK_KEYMAP_LEN;
    }

    for (zmk_keymap_layer_index_t l = 0; ; l++) {
        zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(l);
        if (id == ZMK_KEYMAP_LAYER_ID_INVAL) break;
        layer_count++;
    }

    meta_buf[0] = (uint8_t)(crc & 0xFF);
    meta_buf[1] = (uint8_t)((crc >> 8) & 0xFF);
    meta_buf[2] = (uint8_t)((crc >> 16) & 0xFF);
    meta_buf[3] = (uint8_t)((crc >> 24) & 0xFF);
    meta_buf[4] = layer_count;
    meta_buf[5] = (uint8_t)(key_count & 0xFF);
    meta_buf[6] = (uint8_t)((key_count >> 8) & 0xFF);

    uint8_t off = 7;
    for (uint8_t l = 0; l < layer_count; l++) {
        zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(l);
        const char *name = zmk_keymap_layer_name(id);
        if (name && name[0]) {
            uint8_t nlen = (uint8_t)strnlen(name, 32);
            if ((uint8_t)(off + nlen + 1) > 255) break;
            memcpy(meta_buf + off, name, nlen);
            off += nlen;
        }
        if (l < (uint8_t)(layer_count - 1)) {
            meta_buf[off++] = '\0';
        }
    }

    return off;
}

static bool keymap_payload_built = false;

static void ensure_keymap_payload(void) {
    if (!keymap_payload_built) {
        keymap_data_len = build_keymap_data(keymap_data_buf, CONFIG_ZMK_KEYBEACON_KEYMAP_MAX_BYTES);
        keymap_meta_len = build_keymap_meta(keymap_meta_buf, keymap_data_buf, keymap_data_len);
        keymap_payload_built = true;
    }
}

static ssize_t read_keymap_meta(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                void *buf, uint16_t len, uint16_t offset) {
    ensure_keymap_payload();
    return bt_gatt_attr_read(conn, attr, buf, len, offset, keymap_meta_buf, keymap_meta_len);
}

static ssize_t read_keymap_data(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                void *buf, uint16_t len, uint16_t offset) {
    ensure_keymap_payload();

    uint16_t start = keymap_page_offset;
    if (start > keymap_data_len) {
        start = keymap_data_len;
    }
    uint16_t remaining = (uint16_t)(keymap_data_len - start);
    uint16_t page_len = MIN(remaining, (uint16_t)KEYMAP_PAGE_SIZE);

    /* `offset` here is the ATT-level blob offset *within the page*; the payload
     * offset already moved to `start` via the AA7 write. Hosts that let
     * CoreBluetooth / BlueZ issue Read Blob requests get the whole page. */
    return bt_gatt_attr_read(conn, attr, buf, len, offset, keymap_data_buf + start, page_len);
}

static ssize_t write_keymap_cursor(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                   const void *buf, uint16_t len, uint16_t offset, uint8_t flags) {
    ARG_UNUSED(conn);
    ARG_UNUSED(attr);
    ARG_UNUSED(flags);

    if (offset != 0) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    if (len != sizeof(uint16_t)) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }

    uint16_t requested;
    memcpy(&requested, buf, sizeof(requested));

    ensure_keymap_payload();
    /* An offset exactly at the end is legal and yields an empty page, which the
     * host uses as the loop terminator. Anything past it is a host bug — reject
     * loudly instead of silently wrapping. */
    if (requested > keymap_data_len) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }

    keymap_page_offset = requested;
    return len;
}

/* A stale cursor would make a host that does not know about AA7 silently read
 * page N instead of page 0, so reset it whenever a link drops. */
static void keymap_cursor_reset_on_disconnect(struct bt_conn *conn, uint8_t reason) {
    ARG_UNUSED(conn);
    ARG_UNUSED(reason);
    keymap_page_offset = 0;
}

BT_CONN_CB_DEFINE(keymap_cursor_conn_cb) = {
    .disconnected = keymap_cursor_reset_on_disconnect,
};

#endif /* CONFIG_ZMK_KEYBEACON_KEYMAP */

/* ================================================================== */
/* GATT service definition — all characteristics in one block.         */
/* The AA1 BT_GATT_CHARACTERISTIC + BT_GATT_CCC lines are preserved    */
/* byte-for-byte from v1.0.0 to guarantee FR-G1 (KBP 1.0 regression).  */
/* ================================================================== */

BT_GATT_SERVICE_DEFINE(keybeacon_svc,
    BT_GATT_PRIMARY_SERVICE(KEYBEACON_SERVICE_UUID),
    BT_GATT_CHARACTERISTIC(KEYBEACON_CHRC_UUID,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           read_status, NULL, NULL),
    BT_GATT_CCC(ccc_cfg_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
    BT_GATT_CHARACTERISTIC(KEYBEACON_CONN_UUID,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           conn_read, NULL, NULL),
    BT_GATT_CCC(conn_ccc_cfg_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
    BT_GATT_CHARACTERISTIC(KEYBEACON_BATT_UUID,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           batt_read, NULL, NULL),
    BT_GATT_CCC(batt_ccc_cfg_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_HOST_LINK)
    BT_GATT_CHARACTERISTIC(KEYBEACON_LINK_UUID,
                           BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ,
                           link_slot_read, NULL, NULL),
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_KEYMAP)
    BT_GATT_CHARACTERISTIC(KEYBEACON_META_UUID,
                           BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ,
                           read_keymap_meta, NULL, NULL),
    BT_GATT_CHARACTERISTIC(KEYBEACON_DATA_UUID,
                           BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ,
                           read_keymap_data, NULL, NULL),
    BT_GATT_CHARACTERISTIC(KEYBEACON_CURSOR_UUID,
                           BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_WRITE,
                           NULL, write_keymap_cursor, NULL),
#endif
);

/* ================================================================== */
/* AA1 build + notify (v1.0.0 identical logic)                         */
/* ================================================================== */

static void build_payload(uint8_t *buf, uint8_t *len) {
    zmk_keymap_layer_index_t idx = zmk_keymap_highest_layer_active();
    zmk_keymap_layer_id_t id     = zmk_keymap_layer_index_to_id(idx);
    const char *name             = zmk_keymap_layer_name(id);
    zmk_mod_flags_t mods         = zmk_hid_get_explicit_mods();

    buf[0] = (uint8_t)idx;
    buf[1] = (uint8_t)mods;

    uint8_t name_len = 0;
    if (name && name[0]) {
        name_len = (uint8_t)strnlen(name, LAYER_NAME_MAX);
        memcpy(buf + PAYLOAD_HEADER_LEN, name, name_len);
    }
    *len = PAYLOAD_HEADER_LEN + name_len;
}

static void update_and_notify(void) {
    build_payload(payload_buf, &payload_len_buf);

    if (payload_len_buf == payload_len_cache &&
        memcmp(payload_buf, payload_cache, payload_len_buf) == 0) {
        return;
    }

    memcpy(payload_cache, payload_buf, payload_len_buf);
    payload_len_cache = payload_len_buf;

    bt_gatt_notify(NULL, &keybeacon_svc.attrs[1], payload_cache, payload_len_cache);
}

static int keybeacon_cb(const zmk_event_t *eh) {
    update_and_notify();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(keybeacon, keybeacon_cb);
ZMK_SUBSCRIPTION(keybeacon, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(keybeacon, zmk_keycode_state_changed);

/* ================================================================== */
/* AA2 Connectivity update + notify + listener                         */
/* ================================================================== */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)

static void conn_update_and_notify(void) {
    conn_build_payload(conn_payload_buf);
    if (memcmp(conn_payload_buf, conn_payload_cache, sizeof(conn_payload_cache)) == 0) {
        return;
    }
    memcpy(conn_payload_cache, conn_payload_buf, sizeof(conn_payload_cache));
    bt_gatt_notify(NULL, &keybeacon_svc.attrs[KBP_ATTR_AA2], conn_payload_cache,
                   sizeof(conn_payload_cache));
}

static int conn_cb(const zmk_event_t *eh) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE) && KBP_PERIPHERAL_SLOT_COUNT > 0
    const struct zmk_peripheral_battery_state_changed *pev =
        as_zmk_peripheral_battery_state_changed(eh);
    if (pev != NULL && pev->source < KBP_PERIPHERAL_SLOT_COUNT) {
        /* ZMK raises this event with state_of_charge = 0 on disconnect and
         * with the real level on connect/notify — see the field comment on
         * peripheral_battery_slot. Track the link edge, not the value. */
        bool now_connected = pev->state_of_charge > 0;
        peripheral_slots[pev->source].connected = now_connected;
        if (now_connected) {
            peripheral_slots[pev->source].last_percent = pev->state_of_charge;
            peripheral_slots[pev->source].last_seen_ms = k_uptime_get();
        }
    }
#endif
    conn_update_and_notify();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(conn_listener, conn_cb);
ZMK_SUBSCRIPTION(conn_listener, zmk_ble_active_profile_changed);
ZMK_SUBSCRIPTION(conn_listener, zmk_endpoint_changed);
#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
ZMK_SUBSCRIPTION(conn_listener, zmk_peripheral_battery_state_changed);
#endif

#endif /* CONFIG_ZMK_KEYBEACON_CONNECTIVITY */

/* ================================================================== */
/* AA3 Battery update + notify + listener + 1 Hz work queue            */
/* ================================================================== */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)

static void batt_update_and_notify(bool event_driven) {
    batt_build_payload(batt_payload_buf);
    if (memcmp(batt_payload_buf, batt_payload_cache, sizeof(batt_payload_cache)) == 0) {
        return;
    }
    int64_t now = k_uptime_get();
    if (!event_driven && (now - batt_last_emit_ms) < 1000) {
        return;
    }
    memcpy(batt_payload_cache, batt_payload_buf, sizeof(batt_payload_cache));
    batt_last_emit_ms = now;
    bt_gatt_notify(NULL, &keybeacon_svc.attrs[KBP_ATTR_AA3], batt_payload_cache,
                   sizeof(batt_payload_cache));
}

static int batt_cb(const zmk_event_t *eh) {
    const struct zmk_battery_state_changed *bev = as_zmk_battery_state_changed(eh);
    if (bev != NULL) {
        central_battery_percent = bev->state_of_charge;
    }
#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE) && KBP_PERIPHERAL_SLOT_COUNT > 0
    const struct zmk_peripheral_battery_state_changed *pev =
        as_zmk_peripheral_battery_state_changed(eh);
    if (pev != NULL && pev->source < KBP_PERIPHERAL_SLOT_COUNT) {
        /* Idempotent — conn_cb may have already done this; writing the same
         * values again is harmless and keeps batt_cb self-contained. */
        bool now_connected = pev->state_of_charge > 0;
        peripheral_slots[pev->source].connected = now_connected;
        if (now_connected) {
            peripheral_slots[pev->source].last_percent = pev->state_of_charge;
            peripheral_slots[pev->source].last_seen_ms = k_uptime_get();
        }
    }
#endif
    batt_update_and_notify(true);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(batt_listener, batt_cb);
ZMK_SUBSCRIPTION(batt_listener, zmk_battery_state_changed);
#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
ZMK_SUBSCRIPTION(batt_listener, zmk_peripheral_battery_state_changed);
#endif

static void batt_floor_work_cb(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(batt_floor_work, batt_floor_work_cb);

static void batt_floor_work_cb(struct k_work *work) {
    batt_update_and_notify(false);
    k_work_schedule(&batt_floor_work, K_SECONDS(1));
}

#endif /* CONFIG_ZMK_KEYBEACON_BATTERY */

/* ================================================================== */
/* Module init                                                        */
/* ================================================================== */

static int keybeacon_init(void) {
    build_payload(payload_cache, &payload_len_cache);
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
    conn_build_payload(conn_payload_cache);
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
    batt_build_payload(batt_payload_cache);
    k_work_schedule(&batt_floor_work, K_SECONDS(1));
#endif
    return 0;
}

SYS_INIT(keybeacon_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
