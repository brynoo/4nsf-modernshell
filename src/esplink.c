/* esplink - see esplink.h and docs/architecture.md */
#include "esplink.h"
#include "../esp32/ms_esp32_pan_live/main/linepack.h"      /* the ESP32 packs its lines with the same file */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

esp_t esp;
esp_lyric_t esp_lyr[ESP_LYR_LINES];
esp_pic_t esp_pics[ESP_PICS];
esp_name_t esp_names[ESP_NAMES];

static char rx_line[ESP_LINE_MAX + 8];
static int rx_len, rx_skip;          /* rx_skip: the current line is too long, drop it */
static unsigned last_hello, last_pos, last_ping;
static int dest_valid, dest_sent = -1;
static double dest_lat, dest_lon;
static int next_id = 1;
static unsigned char img_buf[ESP_IMG_MAX];                         /* the cover being received */
static unsigned pic_key, pic_last, pic_clock, name_clock;          /* being received; the last complete one */
static int pic_size, pic_at, raw_left, raw_keep;                   /* bytes after a $PIC line: still to come, wanted? */
static char pic_title[96];
static int quiet, link_down, greet;
static lp_t unpacker;                                              /* packed lines: linepack.h */
static unsigned char pk[LP_MAX + 1];
static int pk_need, pk_len, pk_ready;                              /* pk_need: 1 + bytes of the packed line that comes in */
static char track_artist[96], track_title[96], track_album[96];
static int track_dirty;

void esp_init(void)
{
    memset(&esp, 0, sizeof esp);
    esp.up_s = -1;
    rx_len = rx_skip = 0;
    last_hello = last_pos = last_ping = 0;
    dest_valid = 0; dest_sent = -1;
    next_id = 1;
    memset(esp_pics, 0, sizeof esp_pics); memset(esp_names, 0, sizeof esp_names);
    pic_key = pic_last = pic_clock = name_clock = 0; pic_size = pic_at = raw_left = 0;
    quiet = link_down = 0; pk_need = pk_ready = 0;
    track_artist[0] = track_title[0] = track_album[0] = 0;
    track_dirty = 0;
}

/* ---------------------------------------------------------------- text */

static void copy(char *dst, int size, const char *src)
{
    strncpy(dst, src, size - 1);
    dst[size - 1] = 0;
}

int esp_escape(char *out, int size, const char *text)
{
    int n = 0;
    for (; *text && n < size - 4; text++) {
        unsigned char c = (unsigned char)*text;
        if (c == ',' || c == '*' || c == '$' || c == '%' || c == '\n' || c == '\r')
            n += sprintf(out + n, "%%%02X", c);
        else
            out[n++] = (char)c;
    }
    out[n] = 0;
    return n;
}

static int hex(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

int esp_unescape(char *text)
{
    char *r = text, *w = text;
    while (*r) {
        if (r[0] == '%' && hex(r[1]) >= 0 && hex(r[2]) >= 0) {
            *w++ = (char)(hex(r[1]) * 16 + hex(r[2]));
            r += 3;
        } else
            *w++ = *r++;
    }
    *w = 0;
    return (int)(w - text);
}

int esp_build(char *out, int size, const char *type, const char *const *fields, int n)
{
    int len, k;
    unsigned cs = 0;
    char *p;
    if (size < 16) return 0;
    len = snprintf(out, size, "$%s", type);
    for (k = 0; k < n && len < size - 8; k++) {
        out[len++] = ',';
        len += esp_escape(out + len, size - 8 - len, fields[k] ? fields[k] : "");
    }
    if (len > ESP_LINE_MAX - 4) len = ESP_LINE_MAX - 4;
    for (p = out + 1; p < out + len; p++) cs ^= (unsigned char)*p;
    len += sprintf(out + len, "*%02X\n", cs & 0xFF);
    return len;
}

/* ---------------------------------------------------------------- base64 (covers) */

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int esp_base64_encode(const unsigned char *data, int n, char *out, int size)
{
    int i, o = 0;
    for (i = 0; i < n; i += 3) {
        unsigned v = data[i] << 16 | (i + 1 < n ? data[i + 1] << 8 : 0) | (i + 2 < n ? data[i + 2] : 0);
        if (o + 5 > size) return -1;
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? b64[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}

static int b64_value(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int esp_base64_decode(const char *text, unsigned char *out, int size)
{
    int n = 0, bits = 0, k;
    unsigned v = 0;
    for (k = 0; text[k]; k++) {
        int d;
        if (text[k] == '=') break;
        d = b64_value((unsigned char)text[k]);
        if (d < 0) return -1;
        v = v << 6 | (unsigned)d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= size) return -1;
            out[n++] = (unsigned char)(v >> bits);
        }
    }
    return n;
}

static void send_fields(const char *type, const char *const *fields, int n)
{
    char line[ESP_LINE_MAX + 8];
    int len = esp_build(line, sizeof line, type, fields, n);
    if (len > 0) esp_send(line, len);
}

/* ---------------------------------------------------------------- covers */

esp_pic_t *esp_pic(unsigned key)
{
    int k;
    if (key) for (k = 0; k < ESP_PICS; k++) if (esp_pics[k].key == key && esp_pics[k].size) { esp_pics[k].used = ++pic_clock; return &esp_pics[k]; }
    return NULL;
}

esp_pic_t *esp_pic_last(void) { return esp_pic(pic_last); }

static void pic_name(unsigned key, const char *title)
{
    int k, at = 0;
    if (!title[0]) return;
    for (k = 0; k < ESP_NAMES; k++) {
        if (!strcmp(esp_names[k].title, title)) { at = k; break; }
        if (esp_names[k].no < esp_names[at].no) at = k;
    }
    copy(esp_names[at].title, sizeof esp_names[at].title, title);
    esp_names[at].key = key; esp_names[at].no = ++name_clock;
}

/* img_buf holds a complete cover, of this song or of one that comes next */
static void pic_store(unsigned key, int size, const char *title)
{
    esp_pic_t *p = esp_pic(key);
    int k;
    if (!p) for (p = esp_pics, k = 1; k < ESP_PICS; k++) if (esp_pics[k].used < p->used) p = &esp_pics[k];      /* the longest not used */
    if (p->key != key) p->version = 0;
    p->key = key; p->size = size; p->version++; p->used = ++pic_clock;
    memcpy(p->data, img_buf, size);
    pic_name(key, title);
    copy(esp.img_title, sizeof esp.img_title, title);
    pic_last = key;
    esp.pic_no++;
}

/* the sharp covers that are here, so that none is sent twice: $HAVE,key,... */
static void send_have(void)
{
    static char t[ESP_PICS][8];
    const char *f[ESP_PICS];
    int k, n = 0;
    for (k = 0; k < ESP_PICS; k++) {
        const esp_pic_t *p = &esp_pics[k];
        if (!p->size || p->key > 0xFFFFFF || (p->data[0] == 'C' && p->data[1] < 25)) continue;
        sprintf(t[n], "%X", p->key); f[n] = t[n]; n++;
    }
    if (n) send_fields("HAVE", f, n);
}

/* ---------------------------------------------------------------- receiving */

/* splits "$TYPE,a,b*CS" into fields (unescaped); returns the count incl. the type, -1 if bad */
static int split(char *line, char **f, int max, int packed)
{
    char *star = strrchr(line, '*'), *p;
    unsigned cs = 0;
    int n = 0, k;
    if (packed) { p = line; goto fields; }               /* checked already, no $ and * */
    if (line[0] != '$' || !star || hex(star[1]) < 0 || hex(star[2]) < 0 || star[3]) return -1;
    for (p = line + 1; p < star; p++) cs ^= (unsigned char)*p;
    if ((int)(cs & 0xFF) != hex(star[1]) * 16 + hex(star[2])) return -1;
    *star = 0;
    p = line + 1;
fields:
    while (n < max) {
        char *comma = strchr(p, ',');
        f[n++] = p;
        if (!comma) break;
        *comma = 0;
        p = comma + 1;
    }
    for (k = 0; k < n; k++) esp_unescape(f[k]);
    return n;
}

static int take_line(char *line, int packed, unsigned now_ms);
int esp_line(const char *text, unsigned now_ms)
{
    char line[ESP_LINE_MAX + 8];
    copy(line, sizeof line, text);
    return take_line(line, 0, now_ms);
}

static int take_packed(unsigned now_ms)                 /* pk holds a whole one */
{
    char line[ESP_LINE_MAX + 8];
    if (!pk_len) { lp_start(&unpacker); pk_ready = 1; return 0; }
    if (!pk_ready) return 0;
    if (lp_unpack(&unpacker, pk, pk_len, line, sizeof line) < 1) {
        pk_ready = 0; esp.bad_lines++; raw_left = 0;
        send_fields("PLAIN", NULL, 0);                   /* should not happen: from now on as text */
        return 0;
    }
    return take_line(line, 1, now_ms);
}

static int take_line(char *line, int packed, unsigned now_ms)
{
    char *f[12];
    int n = split(line, f, 12, packed);
    if (n < 1) { esp.bad_lines++; return 0; }
    esp.last_rx_ms = now_ms;

    if (!strcmp(f[0], "ESP") && n >= 4) {
        int w = atoi(f[2]), i = atoi(f[3]), changed = !esp.seen || w != esp.wlan || i != esp.internet;
        esp.seen = 1;
        copy(esp.version, sizeof esp.version, f[1]);
        esp.wlan = w; esp.internet = i;
        if (n >= 5) esp.rssi = atoi(f[4]);                  /* optional: newer firmware */
        if (n >= 6) esp.up_s = atol(f[5]);
        if (n >= 7) copy(esp.reset_why, sizeof esp.reset_why, f[6]);
        if (n >= 8) copy(esp.ip, sizeof esp.ip, f[7]);
        return changed;
    }
    if (!strcmp(f[0], "TIME") && n >= 2) { esp.time_unix = atol(f[1]); return 0; }
    if (!strcmp(f[0], "GOTO") && n >= 4) {            /* from the iPhone page */
        esp.goto_lat = atof(f[1]); esp.goto_lon = atof(f[2]);
        if (esp.goto_lat < -90 || esp.goto_lat > 90 || esp.goto_lon < -180 || esp.goto_lon > 180) esp.goto_lat = esp.goto_lon = 0;
        copy(esp.goto_text, sizeof esp.goto_text, f[3]);
        esp.goto_new = esp.goto_text[0] || esp.goto_lat != 0 || esp.goto_lon != 0;
        return 1;
    }
    if (!strcmp(f[0], "KEY") && n >= 2) {             /* a button of the iPhone page */
        if (esp.key_count >= 4) return 0;
        copy(esp.key[esp.key_count], sizeof esp.key[0], f[1]);
        copy(esp.key_arg[esp.key_count], sizeof esp.key_arg[0], n >= 3 ? f[2] : "");
        esp.key_count++;
        return 1;
    }
    if (!strcmp(f[0], "HIT") && n >= 4) {
        int id = atoi(f[1]), k = atoi(f[2]) - 1, total = atoi(f[3]);
        if (id != esp.find_id) return 0;                  /* an old search */
        if (total <= 0) { esp.hit_count = 0; esp.find_busy = 0; return 1; }
        if (n < 8 || k < 0 || k >= ESP_HITS) return 0;
        esp.hits[k].lat = atof(f[4]); esp.hits[k].lon = atof(f[5]);
        copy(esp.hits[k].name, sizeof esp.hits[k].name, f[6]);
        copy(esp.hits[k].extra, sizeof esp.hits[k].extra, f[7]);
        if (k + 1 > esp.hit_count) esp.hit_count = k + 1;
        if (k + 1 >= total || k + 1 >= ESP_HITS) esp.find_busy = 0;
        return 1;
    }
    if (!strcmp(f[0], "TRF") && n >= 3) {
        static esp_traffic_t incoming[ESP_TRAFFIC];
        static int incoming_count;
        int k = atoi(f[1]) - 1, total = atoi(f[2]);
        if (total <= 0) {
            int changed = esp.trf_count != 0;
            esp.trf_count = 0; incoming_count = 0;
            if (changed) esp.trf_new = 1;
            return changed;
        }
        if (n < 9 || k < 0 || k >= ESP_TRAFFIC) return 0;
        if (k == 0) incoming_count = 0;
        incoming[k].lat = atof(f[3]); incoming[k].lon = atof(f[4]);
        incoming[k].lat2 = n >= 11 ? atof(f[9]) : incoming[k].lat;
        incoming[k].lon2 = n >= 11 ? atof(f[10]) : incoming[k].lon;
        incoming[k].length_m = n >= 12 ? atoi(f[11]) : 0;
        incoming[k].kind = atoi(f[5]); incoming[k].delay_min = atoi(f[6]);
        copy(incoming[k].road, sizeof incoming[k].road, f[7]);
        copy(incoming[k].text, sizeof incoming[k].text, f[8]);
        if (k + 1 > incoming_count) incoming_count = k + 1;
        if (k + 1 >= total || k + 1 >= ESP_TRAFFIC) {    /* list complete: replace */
            int changed = incoming_count != esp.trf_count ||
                          memcmp(incoming, esp.trf, sizeof incoming[0] * incoming_count);
            memcpy(esp.trf, incoming, sizeof incoming[0] * incoming_count);
            esp.trf_count = incoming_count;
            if (changed) esp.trf_new = 1;
            return changed;
        }
        return 0;
    }
    if (!strcmp(f[0], "PRICE") && n >= 4) {
        int id = atoi(f[1]), k = atoi(f[2]) - 1, total = atoi(f[3]);
        if (id != esp.fuel_id) return 0;
        if (total <= 0) { esp.price_count = 0; esp.fuel_busy = 0; return 1; }
        if (n < 9 || k < 0 || k >= ESP_PRICES) return 0;
        esp.prices[k].lat = atof(f[4]); esp.prices[k].lon = atof(f[5]);
        esp.prices[k].price_milli = (int)(atof(f[6]) * 1000 + 0.5);
        copy(esp.prices[k].name, sizeof esp.prices[k].name, f[7]);
        esp.prices[k].open = atoi(f[8]);
        if (k + 1 > esp.price_count) esp.price_count = k + 1;
        if (k + 1 >= total || k + 1 >= ESP_PRICES) esp.fuel_busy = 0;
        return 1;
    }
    if (!strcmp(f[0], "WX") && n >= 4) {
        int t = (int)(atof(f[1]) * 10 + (atof(f[1]) < 0 ? -0.5 : 0.5)), c = atoi(f[2]);
        int changed = !esp.wx_valid || t != esp.wx_temp_tenths || c != esp.wx_code;
        esp.wx_valid = 1; esp.wx_temp_tenths = t; esp.wx_code = c;
        copy(esp.wx_text, sizeof esp.wx_text, f[3]);
        return changed;
    }
    if (!strcmp(f[0], "NOW") && n >= 8) {      /* $NOW,id,artist,title,album,playing,pos_ms,len_ms */
        int changed = !esp.now_valid || strcmp(esp.now_title, f[3]) || esp.now_playing != atoi(f[5]);
        esp.now_valid = 1;
        esp.now_no++;
        esp.now_id = atoi(f[1]);
        copy(esp.now_artist, sizeof esp.now_artist, f[2]);
        copy(esp.now_title, sizeof esp.now_title, f[3]);
        copy(esp.now_album, sizeof esp.now_album, f[4]);
        esp.now_playing = atoi(f[5]);
        esp.now_pos_ms = atoi(f[6]);
        esp.now_len_ms = atoi(f[7]);
        return changed;
    }
    if (!strcmp(f[0], "IMG") && n >= 6) {      /* $IMG,id,n,total,size,base64: lines 1..total in order */
        int id = atoi(f[1]), k = atoi(f[2]), total = atoi(f[3]), size = atoi(f[4]), got;
        if (k == 1) {
            if (size <= 0 || size > ESP_IMG_MAX || total <= 0) { esp.img_bad++; esp.img_id = 0; return 0; }
            pic_key = 0;                                   /* the same buffer */
            esp.img_id = id; esp.img_size = size; esp.img_len = 0; esp.img_next = 1;
        }
        if (!esp.img_id || id != esp.img_id || k != esp.img_next) {   /* a gap: drop this cover */
            if (esp.img_id && id == esp.img_id) { esp.img_bad++; esp.img_id = 0; }
            return 0;
        }
        got = esp_base64_decode(f[5], img_buf + esp.img_len, esp.img_size - esp.img_len);
        if (got < 0) { esp.img_bad++; esp.img_id = 0; return 0; }
        esp.img_len += got;
        esp.img_next++;
        if (k < total) return 0;
        esp.img_id = 0;
        if (esp.img_len != esp.img_size) { esp.img_bad++; return 0; }
        if (esp.img_len > ESP_PIC_MAX) { esp.img_bad++; return 0; }
        pic_store(0x1000000u + (unsigned)id, esp.img_len, esp.now_valid && esp.now_id == id ? esp.now_title : "");
        esp.img_ready_id = id;
        return 1;
    }
    if (!strcmp(f[0], "PIC") && n >= 5) {      /* $PIC,key,offset,bytes,size,title and then the bytes themselves */
        unsigned key = (unsigned)strtoul(f[1], NULL, 16);
        int at = atoi(f[2]), part = atoi(f[3]), size = atoi(f[4]);
        if (part <= 0 || part > ESP_PIC_MAX) { esp.img_bad++; return 0; }
        raw_left = part; raw_keep = 0;
        if (!at) {
            esp.img_id = 0;                                /* the same buffer */
            pic_key = key; pic_size = size; pic_at = 0;
            copy(pic_title, sizeof pic_title, n >= 6 ? f[5] : "");
        }
        if (!key || key != pic_key || at != pic_at || size != pic_size || size > ESP_PIC_MAX || at + part > size) {
            if (pic_key) esp.img_bad++;
            pic_key = 0;
            return 0;
        }
        raw_keep = 1;
        return 0;
    }
    if (!strcmp(f[0], "COV") && n >= 3) {      /* $COV,key,title: this song has a cover that was sent before */
        const char *k = f[1];
        unsigned key = (unsigned)strtoul(k, NULL, 16);
        if (!esp_pic(key)) { esp.pic_misses++; send_fields("NEED", &k, 1); return 0; }
        esp.pic_hits++;
        pic_name(key, f[2]);
        esp.pic_no++;
        return 0;
    }
    if (!strcmp(f[0], "LYR") && n >= 5) {      /* $LYR,id,n,start,end,text,words ... $LYR,id,0,count,kind */
        int no = atoi(f[2]);
        esp_lyric_t *l;
        if (atoi(f[1]) != esp.lyr_id) return 0;            /* the song before */
        if (!no) {
            esp.lyr_busy = 0;
            esp.lyr_kind = atoi(f[3]) < 0 ? -1 : atoi(f[4]);
            return 1;
        }
        if (n < 6) return 0;
        if (no == 1) esp.lyr_count = 0;
        if (esp.lyr_count >= ESP_LYR_LINES) return 0;
        l = &esp_lyr[esp.lyr_count];
        memset(l, 0, sizeof *l);
        l->ms = atoi(f[3]); l->end_ms = atoi(f[4]);
        if (esp.lyr_count && l->ms < l[-1].ms) l->ms = l[-1].ms;
        copy(l->text, sizeof l->text, f[5]);
        if (n >= 7) {
            const char *w = f[6];
            int at = 0, size = (int)strlen(l->text);
            for (; w[0] && w[1] && w[2] && l->words < ESP_LYR_WORDS && at < size; w += 3) {
                int a = b64_value((unsigned char)w[0]), b = b64_value((unsigned char)w[1]), c = b64_value((unsigned char)w[2]);
                if (a <= 0 || b < 0 || c < 0) { l->words = 0; break; }
                l->at[l->words] = (unsigned short)at; l->ms20[l->words++] = (unsigned short)(b << 6 | c);
                at += a;
            }
        }
        return ++esp.lyr_count == 1;                       /* the page moves by itself, only the first line needs a drawing */
    }
    if (!strcmp(f[0], "LOG") && n >= 2) { copy(esp.note, sizeof esp.note, f[1]); esp.note_no++; return 0; }      /* for debug.txt only */
    if (!strcmp(f[0], "ERR") && n >= 3) {
        int id = atoi(f[1]);
        copy(esp.error, sizeof esp.error, f[2]);
        if (id && id == esp.find_id) esp.find_busy = 0;
        if (id && id == esp.fuel_id) esp.fuel_busy = 0;
        return 1;
    }
    return 0;                                             /* unknown type: newer ESP32 firmware */
}

int esp_rx(const char *bytes, int n, unsigned now_ms)
{
    int k, changed = 0;
    for (k = 0; k < n; k++) {
        char c = bytes[k];
        if (raw_left) {                                  /* inside a cover */
            int part = n - k < raw_left ? n - k : raw_left;
            if (raw_keep) { memcpy(img_buf + pic_at, bytes + k, part); pic_at += part; }
            raw_left -= part; k += part - 1;
            esp.last_rx_ms = now_ms;
            if (raw_keep && pic_at == pic_size) {
                pic_store(pic_key, pic_size, pic_title);
                esp.img_ready_id = esp.img_ready_id % 30000 + 1;
                pic_key = 0; raw_keep = 0;              /* espcover_update() says whether the screen shows it */
            }
            continue;
        }
        if (pk_need) {                                   /* inside a packed line */
            if (pk_need == 1) { pk_need = 2 + (unsigned char)c; pk_len = 0; }       /* its length */
            else { pk[pk_len++] = (unsigned char)c; }
            if (pk_len == pk_need - 2) { pk_need = 0; changed |= take_packed(now_ms); }
            continue;
        }
        if (c == LP_MARK && !rx_len) { pk_need = 1; continue; }
        if (c == '$') { rx_len = 0; rx_skip = 0; }       /* a new line starts, whatever came before */
        if (c == '\n' || c == '\r') {
            if (rx_len && !rx_skip) {
                rx_line[rx_len] = 0;
                changed |= esp_line(rx_line, now_ms);
            }
            rx_len = 0; rx_skip = 0;
            continue;
        }
        if (rx_len >= ESP_LINE_MAX) { rx_skip = 1; continue; }
        if (!rx_len && c != '$') continue;                /* noise between lines (boot messages) */
        rx_line[rx_len++] = c;
    }
    return changed;
}

/* ---------------------------------------------------------------- sending */

int esp_connected(unsigned now_ms)
{
    return esp.seen && !link_down && now_ms - esp.last_rx_ms < 45000;
}

void esp_quiet(int on) { quiet = on; }
void esp_link_down(void) { link_down = 1; }

static void deg(char *out, double v) { sprintf(out, "%.5f", v); }

static unsigned now_seen;                              /* the time of the last esp_tick() */
void esp_tick(unsigned now_ms, int pos_valid, double lat, double lon, int kmh, int course)
{
    const unsigned every = quiet ? 15000 : 5000;           /* each packet takes air time from the music */
    now_seen = now_ms;
    if (quiet && pos_valid && now_ms - last_ping >= every) last_pos = now_ms - every;       /* both in one packet */
    if ((greet || !esp.seen) && now_ms - last_hello >= 10000) {          /* once for every connection: it says what this side understands */
        static const char *const f[] = { "ms", "0.7" };        /* 0.6: takes packed lines, $PIC and $COV; 0.7: covers up to 12 KB */
        last_hello = now_ms; greet = 0;
        send_fields("HELLO", f, 2);
        send_have();
    }
    if (pos_valid && now_ms - last_pos >= every) {
        char a[16], b[16], c[8], d[8];
        const char *f[4];
        last_pos = now_ms;
        deg(a, lat); deg(b, lon); sprintf(c, "%d", kmh); sprintf(d, "%d", course);
        f[0] = a; f[1] = b; f[2] = c; f[3] = d;
        send_fields("POS", f, 4);
    }
    if (dest_sent != dest_valid) {
        dest_sent = dest_valid;
        if (dest_valid) {
            char a[16], b[16];
            const char *f[2];
            deg(a, dest_lat); deg(b, dest_lon); f[0] = a; f[1] = b;
            send_fields("DEST", f, 2);
        } else {
            static const char *const f[] = { "-" };
            send_fields("DEST", f, 1);
        }
    }
    if (track_dirty) {
        const char *f[3];
        track_dirty = 0;
        f[0] = track_artist; f[1] = track_title; f[2] = track_album;
        send_fields("TRACK", f, 3);
    }
    if (now_ms - last_ping >= every) {
        last_ping = now_ms;
        send_fields("PING", NULL, 0);
    }
}

int esp_take_key(char *name, char *arg, int arg_size)
{
    if (!esp.key_count) return 0;
    strcpy(name, esp.key[0]);
    copy(arg, arg_size, esp.key_arg[0]);
    esp.key_count--;
    memmove(esp.key[0], esp.key[1], sizeof esp.key[0] * 3);
    memmove(esp.key_arg[0], esp.key_arg[1], sizeof esp.key_arg[0] * 3);
    return 1;
}

int esp_lyrics(const char *artist, const char *title, int seconds)
{
    char id[12], len[12];
    const char *f[4];
    esp.lyr_id = next_id++;
    esp.lyr_busy = 1; esp.lyr_count = 0; esp.lyr_kind = 0;
    sprintf(id, "%d", esp.lyr_id); sprintf(len, "%d", seconds);
    f[0] = id; f[1] = artist; f[2] = title; f[3] = len;
    send_fields("LYR", f, 4);
    return esp.lyr_id;
}

void esp_ask_music(void) { send_fields("MUS", NULL, 0); }

/* sent once per content and connection */
static char favs_sent[ESP_LINE_MAX + 8], info_sent[ESP_LINE_MAX + 8];
static void send_changed(char *was, const char *type, const char *const *f, int n)
{
    char line[ESP_LINE_MAX + 8];
    int len = esp_build(line, sizeof line, type, f, n);
    if (len <= 0 || !esp.seen || !strcmp(line, was)) return;
    strcpy(was, line);
    esp_send(line, len);
}

/* the start of a text, never half a UTF-8 letter */
static const char *shorten(char *out, int size, const char *text)
{
    int n;
    copy(out, size, text ? text : "");
    n = (int)strlen(out);
    if (n == size - 1 && text[n]) { while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--; out[n] = 0; }
    return out;
}

void esp_send_favs(const char *const *names, int n)
{
    static char t[6][28];
    const char *f[6];
    int k;
    if (n > 6) n = 6;
    for (k = 0; k < n; k++) f[k] = shorten(t[k], sizeof t[k], names[k]);
    send_changed(favs_sent, "FAV", f, n);
}

void esp_send_info(const char *dest, const char *arrival, int km, int playing, const char *title, int voice)
{
    char a[48], b[56], k[12];
    const char *f[6];
    sprintf(k, "%d", km);
    f[0] = shorten(a, sizeof a, dest); f[1] = arrival; f[2] = k;
    f[3] = playing ? "1" : "0"; f[4] = shorten(b, sizeof b, title); f[5] = voice ? "1" : "0";
    send_changed(info_sent, "INFO", f, 6);
}

void esp_restart_module(void) { send_fields("RESET", NULL, 0); }

void esp_relink(void)
{
    esp.links++;
    esp.rssi = 0; esp.up_s = -1;
    rx_len = rx_skip = 0;
    raw_left = 0; pic_key = 0; esp.img_id = 0; link_down = 0; greet = 1;
    pk_need = pk_ready = 0;
    esp.seen = 0;                                         /* greet until the first $ESP */
    last_hello = last_ping = last_pos = (unsigned)-60000;
    dest_sent = -1;
    favs_sent[0] = info_sent[0] = 0;
    track_dirty = track_title[0] != 0;
}

void esp_send_park(double lat, double lon, int hour, int minute)
{
    char a[20], b[20], t[8];
    const char *f[3];
    sprintf(a, "%.6f", lat); sprintf(b, "%.6f", lon); sprintf(t, "%02d:%02d", hour % 24, minute % 60);
    f[0] = a; f[1] = b; f[2] = t;
    send_fields("PARK", f, 3);
}

int esp_find(const char *text)
{
    char id[12];
    const char *f[2];
    esp.find_id = next_id++;
    esp.find_busy = 1;
    esp.hit_count = 0;
    esp.error[0] = 0;
    sprintf(id, "%d", esp.find_id);
    f[0] = id; f[1] = text;
    send_fields("FIND", f, 2);
    return esp.find_id;
}

int esp_fuel(const char *kind)
{
    char id[12];
    const char *f[2];
    esp.fuel_id = next_id++;
    esp.fuel_busy = 1;
    esp.price_count = 0;
    esp.error[0] = 0;
    sprintf(id, "%d", esp.fuel_id);
    f[0] = id; f[1] = kind;
    send_fields("FUEL", f, 2);
    return esp.fuel_id;
}

/* $RTE,part,parts,fresh,lat,lon,... with 7 points a line, 4 decimals (11 m) */
void esp_send_route(const double *p, int points, int fresh)
{
    char v[4][8], num[14][16];
    const char *f[18];
    int parts = (points + 6) / 7, part, k;
    if (points < 2) return;
    for (part = 0; part < parts; part++) {
        int n = points - part * 7;
        if (n > 7) n = 7;
        sprintf(v[0], "%d", part + 1); sprintf(v[1], "%d", parts); sprintf(v[2], "%d", fresh);
        f[0] = v[0]; f[1] = v[1]; f[2] = v[2];
        for (k = 0; k < 2 * n; k++) { sprintf(num[k], "%.4f", p[2 * 7 * part + k]); f[3 + k] = num[k]; }
        send_fields("RTE", f, 3 + 2 * n);
    }
}

void esp_set_destination(int valid, double lat, double lon)
{
    if (valid && dest_valid && lat == dest_lat && lon == dest_lon) return;
    dest_valid = valid; dest_lat = lat; dest_lon = lon;
    dest_sent = -1;                                       /* sent at the next tick */
}

int esp_take_traffic_news(void)
{
    int r = esp.trf_new;
    esp.trf_new = 0;
    return r;
}

void esp_set_track(const char *artist, const char *title, const char *album)
{
    if (!artist) artist = "";
    if (!title) title = "";
    if (!album) album = "";
    {   /* after a call or a reconnect the title is empty for a moment and then the same again: the ESP32 took it for a new
         * song and sent the cover once more, 7 KB over the same radio as the music (up to 9 times a song, log 2026-12-21) */
        static unsigned empty_since;
        if (title[0] || !track_title[0]) empty_since = 0;
        else {
            if (!empty_since) empty_since = now_seen | 1;
            if ((int)(now_seen - empty_since) < 60000) return;
        }
    }
    if (!strcmp(artist, track_artist) && !strcmp(title, track_title) && !strcmp(album, track_album)) return;
    copy(track_artist, sizeof track_artist, artist);
    copy(track_title, sizeof track_title, title);
    copy(track_album, sizeof track_album, album);
    track_dirty = 1;                                      /* sent at the next tick */
}

const unsigned char *esp_cover(int *length)
{
    const esp_pic_t *p = esp_pic(pic_last);
    if (length) *length = p ? p->size : 0;
    return p ? p->data : NULL;
}
