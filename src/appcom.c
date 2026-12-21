/* appcom - see appcom.h. Wire format: 8-byte header {int32 remaining, int32 sender_port},
 * then a variant list [Int msg_id, payload]; variants are {uint32 type, body}, little-endian. */
#include "appcom.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>

enum { V_RECT = 1, V_POINT, V_PAIR, V_LIST, V_STR5, V_BINARY, V_FLOAT, V_INT, V_INT64 };

typedef struct {
    int type;
    int32_t i;
    double f;                        /* Float (type 7): little-endian double */
    const uint8_t *s;
    int len;
} item_t;

static int32_t le32(const uint8_t *p)
{
    return (int32_t)((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
}

/* skips one variant; fills `it` for Int and Binary. Returns the end, or NULL if malformed. */
static const uint8_t *variant(const uint8_t *p, const uint8_t *end, item_t *it, int depth)
{
    int type, n, k;
    if (depth > 8 || end - p < 4) return NULL;
    type = le32(p); p += 4;
    if (it) { memset(it, 0, sizeof *it); it->type = type; }
    switch (type) {
    case V_INT:
        if (end - p < 4) return NULL;
        if (it) it->i = le32(p);
        return p + 4;
    case V_FLOAT:
        if (end - p < 8) return NULL;
        if (it) { uint64_t u = (uint64_t)(uint32_t)le32(p) | (uint64_t)(uint32_t)le32(p + 4) << 32; memcpy(&it->f, &u, 8); }
        return p + 8;
    case V_INT64: return end - p < 8 ? NULL : p + 8;
    case V_POINT:               return end - p < 8 ? NULL : p + 8;
    case V_RECT:                return end - p < 16 ? NULL : p + 16;
    case V_STR5: case V_BINARY:
        if (end - p < 4) return NULL;
        n = le32(p); p += 4;
        if (n < 0 || end - p < n) return NULL;
        if (it) { it->s = p; it->len = n; }
        return p + ((n + 3) & ~3) <= end ? p + ((n + 3) & ~3) : end;
    case V_PAIR:
        p = variant(p, end, NULL, depth + 1);
        return p ? variant(p, end, NULL, depth + 1) : NULL;
    case V_LIST:
        if (end - p < 4) return NULL;
        n = le32(p); p += 4;
        if (n < 0 || n > 1000) return NULL;
        for (k = 0; k < n && p; k++)
            p = variant(p, end, NULL, depth + 1);
        return p;
    }
    return NULL;
}

/* payload: a bare variant or a list; up to `max` top-level items */
static int payload_items(const uint8_t *p, const uint8_t *end, item_t *items, int max)
{
    int n, k, count = 0;
    if (end - p < 4) return -1;
    if (le32(p) != V_LIST)
        return variant(p, end, &items[0], 0) ? 1 : -1;
    p += 4;
    if (end - p < 4) return -1;
    n = le32(p); p += 4;
    for (k = 0; k < n; k++) {
        item_t tmp;
        p = variant(p, end, k < max ? &items[k] : &tmp, 1);
        if (!p) return -1;
        if (k < max) count++;
    }
    return count;
}

static void copy_text(char *dst, size_t size, const item_t *it)
{
    size_t n = it->type == V_BINARY || it->type == V_STR5 ? (size_t)it->len : 0;
    if (n >= size) n = size - 1;
    if (n) memcpy(dst, it->s, n);
    dst[n] = 0;
}

int appcom_first_int = -1;

int appcom_handle(const uint8_t *d, int length, int *msg_id)
{
    const uint8_t *p = d + 8, *end = d + length;
    item_t id, items[8];
    int n, changed = 0;

    *msg_id = -1;
    appcom_first_int = -1;
    if (length < 8 + 8 || le32(d) != 0)        /* fragmented messages: not needed for the ids read here */
        return 0;
    if (le32(p) != V_LIST || le32(p + 4) < 2)
        return 0;
    p += 8;
    p = variant(p, end, &id, 0);
    if (!p || id.type != V_INT)
        return 0;
    *msg_id = id.i;
    n = payload_items(p, end, items, 8);
    if (n < 1)
        return 0;
    appcom_first_int = items[0].type == V_INT ? items[0].i : -1;

    switch (id.i) {
    case 4:   /* phone state [I state, I, I, S registry key] from the phone app, to everybody */
        if (items[0].type == V_INT && items[0].i != ui.phone_state) {
            ui.phone_state = items[0].i;
            changed = 1;
        }
        break;
    case 34:  /* outside temperature [I flag, S "10.0 °C"] to group Temperature */
        if (n >= 2 && items[1].type == V_BINARY) {
            char t[sizeof ui.temp_text];
            copy_text(t, sizeof t, &items[1]);
            if (strcmp(t, ui.temp_text)) { strcpy(ui.temp_text, t); changed = 1; }
        }
        break;
    case 23:  /* media source icon [I code] to group StatusIndicators */
        if (items[0].type == V_INT && items[0].i != ui.media_source) {
            ui.media_source = items[0].i;
            changed = 1;
        }
        break;
    case 11012: /* navigon, group PositionInfo, about once a second: [F longitude, F latitude, S country] */
        if (n >= 2 && items[0].type == V_FLOAT && items[1].type == V_FLOAT &&
            items[1].f > -90 && items[1].f < 90 && items[0].f > -180 && items[0].f < 180 &&
            (items[0].f != 0 || items[1].f != 0)) {
            ui.pos_lon = items[0].f;
            ui.pos_lat = items[1].f;
            ui.pos_ms = ui.now_ms;
            ui.pos_valid = 1;
        }
        break;
    case 22:  /* GPS status [I state, S country, I flag] */
        if (items[0].type == V_INT && items[0].i != ui.gps_state) {
            ui.gps_state = items[0].i;
            changed = 1;
        }
        break;
    }
    return changed;
}
