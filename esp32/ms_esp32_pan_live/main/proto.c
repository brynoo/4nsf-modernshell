/* proto - see proto.h */
#include "proto.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cover.h"
#include "linepack.h"
#ifdef ESP_PLATFORM
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#else                                       /* the test on the Mac */
#define vTaskDelay(t) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
#define esp_get_free_heap_size() 0u
#endif
#include "msline.h"

#define VERSION "pan-1.6"

static volatile int have_pos;
static double pos_lat, pos_lon;
static int wx_due, time_due;
static unsigned wx_ms, time_ms, now;

/* ---------------------------------------------------------------- lines out */

/* A Garmin that greets with version 0.6 or newer gets the lines packed (linepack.h). Several lines that belong together go
 * out in one piece: every packet costs 54 bytes extra. Two tasks send, and both sides must see the same order: all of it
 * happens inside proto_lock(). */
static char wire[6 * (MSLINE_MAX + 2)];                            /* what goes out next */
static int wire_n;
static lp_t *packer;                                               /* 6 KB, from the first connection on */
static volatile int gar_new;                                       /* packed lines, and covers as $PIC */
static volatile int gar_big;                                       /* 0.7: keeps covers up to 12 KB (before: 8 KB) */

static void wire_out(void) { if (wire_n) proto_send(wire, wire_n); wire_n = 0; }

static void wire_line(const char *body)                            /* inside the lock */
{
    if (wire_n > (int)sizeof wire - LP_MAX - 4) wire_out();
    if (gar_new && packer) {
        int n = lp_pack(packer, body, (unsigned char *)wire + wire_n + 2);
        wire[wire_n] = LP_MARK; wire[wire_n + 1] = (char)n;
        wire_n += 2 + n;
        if (n) return;
        lp_start(packer);                                          /* did not fit: 1, 0 says "start afresh", then the line as text */
    }
    wire_n += msline_build(wire + wire_n, (int)sizeof wire - wire_n, body);
}

static void send_more(const char *body) { proto_lock(1); wire_line(body); proto_lock(0); }       /* goes out with the next send_body() */
static void send_body(const char *body) { proto_lock(1); wire_line(body); wire_out(); proto_lock(0); }

static void wire_start(int packed)                                 /* a new connection, or the Garmin said what it can read */
{
    proto_lock(1);
    wire_n = 0; gar_new = packed; if (!packed) gar_big = 0;
    if (packed && !packer) packer = malloc(sizeof *packer);
    if (packed && packer) { static const char afresh[2] = { LP_MARK, 0 }; lp_start(packer); proto_send(afresh, 2); }
    proto_lock(0);
}

/* appends ",text" with , * $ % and line breaks escaped, at most `max` bytes of text (whole UTF-8 characters) */
static void add_text(char *out, int size, const char *text, int max)
{
    int n = (int)strlen(out), k;
    if (n + 2 > size) return;
    if ((int)strlen(text) < max) max = (int)strlen(text);
    while (max > 0 && ((unsigned char)text[max] & 0xC0) == 0x80) max--;
    out[n++] = ',';
    for (k = 0; k < max && n < size - 4; k++) {
        unsigned char c = (unsigned char)text[k];
        if (c == ',' || c == '*' || c == '$' || c == '%' || c < 32) n += sprintf(out + n, "%%%02X", c);
        else out[n++] = (char)c;
    }
    out[n] = 0;
}

static void send_state(void)
{
    char b[96];
    int wlan = 0, internet = 0;
    proto_state(&wlan, &internet);
    snprintf(b, sizeof b, "ESP," VERSION ",%d,%d,%d,%u,%s,%s", wlan, internet, proto_rssi(), proto_ms() / 1000,
             proto_reset_reason(), proto_ip());
    send_body(b);
}

static void send_error(int id, const char *text)
{
    char b[120];
    snprintf(b, sizeof b, "ERR,%d", id);
    add_text(b, sizeof b, text, 60);
    send_body(b);
}

/* ---------------------------------------------------------------- JSON: read-only, on the text */

static const char *ws(const char *p) { while (*p && isspace((unsigned char)*p)) p++; return p; }

static const char *skip_string(const char *p)          /* at the opening quote -> after the closing one */
{
    for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
    return *p ? p + 1 : p;
}

static const char *skip_value(const char *p)
{
    int depth = 0;
    p = ws(p);
    do {
        if (*p == '"') { p = skip_string(p); continue; }
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') { if (!depth) return p; depth--; }
        else if (!depth && *p == ',') return p;
        if (*p) p++;
    } while (*p && (depth || (*p != ',' && *p != '}' && *p != ']')));
    return p;
}

static const char *json_get(const char *obj, const char *key)      /* value of obj[key], NULL = none */
{
    size_t n = strlen(key);
    const char *p;
    if (!obj) return NULL;
    p = ws(obj);
    if (*p != '{') return NULL;
    p = ws(p + 1);
    while (*p == '"') {
        const char *name = p + 1, *end = skip_string(p);
        int hit = (size_t)(end - 1 - name) == n && !strncmp(name, key, n);
        p = ws(end);
        if (*p != ':') return NULL;
        p = ws(p + 1);
        if (hit) return p;
        p = ws(skip_value(p));
        if (*p != ',') return NULL;
        p = ws(p + 1);
    }
    return NULL;
}

static const char *json_first(const char *arr)                     /* first element, NULL = none */
{
    const char *p;
    if (!arr) return NULL;
    p = ws(arr);
    if (*p != '[') return NULL;
    p = ws(p + 1);
    return *p && *p != ']' ? p : NULL;
}

static const char *json_next(const char *item)
{
    const char *p = ws(skip_value(item));
    if (*p != ',') return NULL;
    p = ws(p + 1);
    return *p ? p : NULL;
}

static int json_number(const char *v, double *out)                 /* 1 = it is a number */
{
    if (!v || !(*v == '-' || isdigit((unsigned char)*v))) return 0;
    *out = atof(v);
    return 1;
}

static void json_text(const char *v, char *out, int size)
{
    int n = 0;
    if (v && *v == '"') {
        for (v++; *v && *v != '"' && n < size - 4; v++) {
            unsigned c;
            if (*v != '\\') { out[n++] = *v; continue; }
            v++;
            if (!*v) break;
            if (*v != 'u') { out[n++] = *v == 'n' || *v == 't' || *v == 'r' ? ' ' : *v; continue; }
            if (sscanf(v + 1, "%4x", &c) != 1 || strlen(v) < 5) break;
            v += 4;
            if (c < 0x80) out[n++] = (char)c;
            else if (c < 0x800) { out[n++] = (char)(0xC0 | c >> 6); out[n++] = (char)(0x80 | (c & 63)); }
            else if (c < 0xD800 || c > 0xDFFF) { out[n++] = (char)(0xE0 | c >> 12); out[n++] = (char)(0x80 | (c >> 6 & 63)); out[n++] = (char)(0x80 | (c & 63)); }
        }
    }
    out[n] = 0;
}

/* ---------------------------------------------------------------- jobs */

static void url_text(char *out, int size, const char *text)
{
    int n = 0;
    for (; *text && n < size - 4; text++) {
        unsigned char c = (unsigned char)*text;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[n++] = (char)c;
        else n += sprintf(out + n, "%%%02X", c);
    }
    out[n] = 0;
}

static const char *wx_text(int code)                               /* WMO weather codes (Open-Meteo) */
{
    if (code == 0) return "Klar";
    if (code <= 2) return "Leicht bew\xC3\xB6lkt";
    if (code == 3) return "Bedeckt";
    if (code <= 48) return "Nebel";
    if (code <= 57) return "Nieselregen";
    if (code <= 67) return "Regen";
    if (code <= 77) return "Schnee";
    if (code <= 82) return "Regenschauer";
    if (code <= 86) return "Schneeschauer";
    return "Gewitter";
}

static void weather(char *body, int size)
{
    char url[200], b[96];
    double t, c;
    const char *cur;
    snprintf(url, sizeof url, "https://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f"
             "&current=temperature_2m,weather_code", pos_lat, pos_lon);
    if (proto_http(url, body, size) != 200) { wx_due = 1; return; }            /* again in a minute */
    cur = json_get(body, "current");
    if (!json_number(json_get(cur, "temperature_2m"), &t) || !json_number(json_get(cur, "weather_code"), &c)) return;
    snprintf(b, sizeof b, "WX,%.1f,%d", t, (int)c);
    add_text(b, sizeof b, wx_text((int)c), 40);
    send_body(b);
}

static void find_address(int id, const char *text, char *body, int size)
{
    char url[420], q[300];
    const char *h;
    int total = 0, n = 0, code;
    url_text(q, sizeof q, text);
    snprintf(url, sizeof url, "https://photon.komoot.io/api/?limit=8&lang=de&q=%s", q);
    if (have_pos) snprintf(url + strlen(url), sizeof url - strlen(url), "&lat=%.2f&lon=%.2f", pos_lat, pos_lon);
    code = proto_http(url, body, size);
    if (code != 200) { send_error(id, code > 0 ? "Suche antwortet nicht" : "Kein Internet"); return; }
    for (h = json_first(json_get(body, "features")); h; h = json_next(h)) total++;
    if (total > 8) total = 8;
    if (!total) { char b[32]; snprintf(b, sizeof b, "HIT,%d,0,0", id); send_body(b); return; }
    for (h = json_first(json_get(body, "features")); h && n < total; h = json_next(h)) {
        const char *pr = json_get(h, "properties"), *co = json_first(json_get(json_get(h, "geometry"), "coordinates"));
        char name[96], street[80], nr[16], zip[12], city[60], full[100], extra[300], b[MSLINE_MAX];
        double lat = 0, lon = 0;
        json_text(json_get(pr, "name"), name, sizeof name);
        json_text(json_get(pr, "street"), street, sizeof street);
        json_text(json_get(pr, "housenumber"), nr, sizeof nr);
        json_text(json_get(pr, "postcode"), zip, sizeof zip);
        json_text(json_get(pr, "city"), city, sizeof city);
        if (co) { json_number(co, &lon); json_number(json_next(co), &lat); }
        snprintf(full, sizeof full, "%s%s%s", street, nr[0] ? " " : "", nr);
        snprintf(extra, sizeof extra, "%s%s%s%s%s", name[0] && street[0] && strncmp(name, street, strlen(street)) ? full : "",
                 name[0] && street[0] && strncmp(name, street, strlen(street)) ? ", " : "", zip, zip[0] ? " " : "", city);
        n++;
        snprintf(b, sizeof b, "HIT,%d,%d,%d,%.5f,%.5f", id, n, total, lat, lon);
        add_text(b, sizeof b, name[0] ? name : full, 60);
        add_text(b, sizeof b, extra, 60);
        send_body(b);
    }
}

static void fuel_prices(int id, const char *kind, char *body, int size)
{
    char url[300];
    const char *s;
    double v;
    int total = 0, n = 0;
    if (!proto_tk()[0]) { send_error(id, "Kein Tankerk\xC3\xB6nig-Schl\xC3\xBCssel im ESP32"); return; }
    if (!have_pos) { send_error(id, "Noch keine Position"); return; }
    if (strcmp(kind, "e5") && strcmp(kind, "e10") && strcmp(kind, "diesel")) return;
    snprintf(url, sizeof url, "https://creativecommons.tankerkoenig.de/json/list.php?rad=5&sort=price&type=%s"
             "&lat=%.3f&lng=%.3f&apikey=%s", kind, pos_lat, pos_lon, proto_tk());
    {   /* once more after a failed connection; the error names what went wrong, so the log tells */
        int code = proto_http(url, body, size);
        if (code < 0) { vTaskDelay(pdMS_TO_TICKS(1500)); code = proto_http(url, body, size); }
        if (code != 200) {
            char e[80];
            snprintf(e, sizeof e, code < 0 ? "Tankerk\xC3\xB6nig: keine Verbindung (Speicher %u)" : "Tankerk\xC3\xB6nig: HTTP %d",
                     code < 0 ? (unsigned)esp_get_free_heap_size() : (unsigned)code);
            send_error(id, e);
            return;
        }
        if (strstr(body, "\"ok\":false")) {
            char e[100], m[64] = "";
            json_text(json_get(body, "message"), m, sizeof m);
            snprintf(e, sizeof e, "Tankerk\xC3\xB6nig: %s", m[0] ? m : "Fehler");
            send_error(id, e);
            return;
        }
    }
    for (s = json_first(json_get(body, "stations")); s; s = json_next(s)) if (json_number(json_get(s, "price"), &v)) total++;
    if (total > 8) total = 8;
    if (!total) { char b[32]; snprintf(b, sizeof b, "PRICE,%d,0,0", id); send_body(b); return; }
    for (s = json_first(json_get(body, "stations")); s && n < total; s = json_next(s)) {
        char name[60], b[MSLINE_MAX];
        double lat = 0, lon = 0;
        const char *open = json_get(s, "isOpen");
        if (!json_number(json_get(s, "price"), &v)) continue;
        json_text(json_get(s, "brand"), name, sizeof name);
        if (!name[0]) json_text(json_get(s, "name"), name, sizeof name);
        json_number(json_get(s, "lat"), &lat); json_number(json_get(s, "lng"), &lon);
        n++;
        snprintf(b, sizeof b, "PRICE,%d,%d,%d,%.5f,%.5f,%.3f", id, n, total, lat, lon, v);
        add_text(b, sizeof b, name, 40);
        strcat(b, open && *open == 't' ? ",1" : ",0");
        send_body(b);
    }
}

/* ---------------------------------------------------------------- traffic: TomTom incident details v5 and blitzer.de
 *
 * blitzer.de: the list behind its public map, as github.com/somansch/blitzer (MIT) reads it; unofficial, its terms do not
 * allow it (the owner's decision), and it blocks who asks too often: small boxes, minutes apart, an hour's rest after a no.
 *
 * TomTom:  * The answer can be several 100 KB, most of it road geometry. It is read piece by piece; from every line only the
 * first point and one about 150 m further on are kept (tells the Garmin road and direction, see src/ui.c). */

#define TRF_KEEP   16                                              /* = ESP_TRAFFIC of the shell */
#define TRF_LIMIT  1500000                                         /* bytes read at most per request */

typedef struct { double lat, lon, lat2, lon2, score; int kind, delay, length; char road[16], text[92]; } incident_t;
typedef struct {
    char *buf; int size, n;
    const char *key; void (*item)(const char *obj);
    int match, in_list, done;                                      /* looking for key:[ */
    int in_str, esc, depth, over;
    int co, co_depth, pairs, mark, frozen;                         /* inside "coordinates" */
    double lat1, lon1;
} thin_t;

typedef struct { incident_t i[TRF_KEEP]; int n; } list_t;
static list_t trf, blz;                                            /* TomTom, blitzer.de; nearest first */
static int trf_status, trf_bytes, trf_found, blz_status, blz_found;
static volatile double pos_course = -1;
static volatile int pos_kmh;
static int trf_due;
static unsigned trf_ms, trf_wait;
static double trf_lat, trf_lon;
static int blz_due, blz_cluster;
static unsigned blz_ms, blz_wait;
static double blz_lat, blz_lon;

static double metres(double lat1, double lon1, double lat2, double lon2)
{
    double y = (lat2 - lat1) * 111320, x = (lon2 - lon1) * 111320 * cos(lat1 * 0.0174532925);
    return sqrt(x * x + y * y);
}

static int trf_kind(int icon)                                      /* TomTom iconCategory -> $TRF kind */
{
    switch (icon) {
    case 1: return 3;                    /* accident */
    case 2: case 3: case 7: case 11: return 4;                     /* fog, danger, lane closed, flooding */
    case 5: return 7;                    /* ice */
    case 6: return 1;                    /* jam */
    case 8: return 10;                   /* road closed */
    case 9: return 2;                    /* roadworks */
    case 14: return 11;                  /* broken-down vehicle */
    default: return 0;
    }
}

static void clean_end(char *t)                                     /* cut inside a character? */
{
    int k;
    for (k = (int)strlen(t); k && (t[k - 1] & 0x80); k--) {
        unsigned char c = (unsigned char)t[k - 1];
        if (c >= 0xC0) { if ((int)strlen(t + k - 1) < (c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2)) t[k - 1] = 0; return; }
    }
}

/* the way ahead as the Garmin sends it ($RTE): traffic is asked for along it, and what lies on it comes first */
#define RTE_MAX 28
static double rte[2 * RTE_MAX], rte_in[2 * RTE_MAX];
static volatile int rte_n;

static double rte_dist(double lat, double lon)                     /* metres to the line through those points */
{
    double c = cos(lat * 0.0174532925) * 111320, best = 1e9;
    int k;
    for (k = 0; k + 1 < rte_n; k++) {
        double ax = (rte[2 * k + 1] - lon) * c, ay = (rte[2 * k] - lat) * 111320, ex = (rte[2 * k + 3] - rte[2 * k + 1]) * c,
               ey = (rte[2 * k + 2] - rte[2 * k]) * 111320, l = ex * ex + ey * ey, t = l > 0 ? -(ax * ex + ay * ey) / l : 0, d;
        if (t < 0) t = 0; else if (t > 1) t = 1;
        d = sqrt((ax + t * ex) * (ax + t * ex) + (ay + t * ey) * (ay + t * ey));
        if (d < best) best = d;
    }
    return best;
}

/* the nearest ones first; behind the car, and standing closures and roadworks, count as further away */
static void list_add(list_t *l, incident_t *t)
{
    double d = metres(pos_lat, pos_lon, t->lat, t->lon), course = pos_course;
    int k, at;
    if (course >= 0 && d > 300) {
        double y = t->lat - pos_lat, x = (t->lon - pos_lon) * cos(pos_lat * 0.0174532925), e = atan2(x, y) * 57.29578 - course;
        while (e > 180) e -= 360;
        while (e < -180) e += 360;
        if (fabs(e) > 100) d *= 3;
    }
    if (rte_n > 1) { if (rte_dist(t->lat, t->lon) > 900) d = d * 4 + 60000; }
    else if (t->kind == 2 || t->kind == 10) d *= 2;
    t->score = d;
    for (at = l->n; at > 0 && l->i[at - 1].score > d; at--) { }
    if (at >= TRF_KEEP) return;
    if (l->n < TRF_KEEP) l->n++;
    for (k = l->n - 1; k > at; k--) l->i[k] = l->i[k - 1];
    l->i[at] = *t;
}

static void trf_add(const char *o)                                 /* one thinned incident */
{
    const char *pr = json_get(o, "properties"), *co = json_get(json_get(o, "geometry"), "coordinates"), *a, *b;
    incident_t t;
    char from[48], to[48], what[40];
    double v, len = 0;
    int k;
    memset(&t, 0, sizeof t);
    if (!json_number(json_get(pr, "iconCategory"), &v) || !(t.kind = trf_kind((int)v))) return;
    a = json_first(co);
    if (a && *a == '[') { b = json_next(a); a = json_first(a); b = b ? json_first(b) : NULL; }
    else b = NULL;                                                 /* a single point */
    if (!json_number(a, &t.lon) || !json_number(json_next(a), &t.lat)) return;
    if (!b || !json_number(b, &t.lon2) || !json_number(json_next(b), &t.lat2)) { t.lat2 = t.lat; t.lon2 = t.lon; }
    if (json_number(json_get(pr, "delay"), &v)) t.delay = (int)(v + 30) / 60;
    json_number(json_get(pr, "length"), &len);
    t.length = (int)len;
    json_text(json_first(json_get(pr, "roadNumbers")), t.road, sizeof t.road);
    json_text(json_get(json_first(json_get(pr, "events")), "description"), what, sizeof what);
    json_text(json_get(pr, "from"), from, sizeof from);
    json_text(json_get(pr, "to"), to, sizeof to);
    if (len >= 1000) snprintf(t.text, sizeof t.text, "%s %d,%d km", what, (int)len / 1000, (int)len % 1000 / 100);
    else snprintf(t.text, sizeof t.text, "%s", what);
    k = (int)strlen(t.text);
    if (from[0]) snprintf(t.text + k, sizeof t.text - k, "%s%.36s", k ? ": " : "", from);
    k = (int)strlen(t.text);
    if (to[0] && strcmp(from, to) && k < 50) snprintf(t.text + k, sizeof t.text - k, " - %.30s", to);
    clean_end(t.text);
    trf_found++;
    list_add(&trf, &t);
}

static void thin_put(thin_t *t, char c)
{
    if (t->frozen) return;
    if (t->n < t->size - 1) t->buf[t->n++] = c; else t->over = 1;
}

static void thin_char(thin_t *t, char c)
{
    const char *key = t->key;
    if (t->done) return;
    if (!t->in_list) {
        if (!key[t->match]) { if (c == '[') t->in_list = 1; else if (c != ':' && !isspace((unsigned char)c)) t->match = 0; }
        else t->match = c == key[t->match] ? t->match + 1 : c == '"';
        return;
    }
    if (!t->depth) {
        if (c == ']') t->done = 1;
        if (c != '{') return;
        t->n = t->over = t->co = t->frozen = 0;
    }
    if (t->in_str) {
        thin_put(t, c);
        if (t->esc) t->esc = 0;
        else if (c == '\\') t->esc = 1;
        else if (c == '"') {
            t->in_str = 0;
            if (!t->co && t->n >= 13 && !memcmp(t->buf + t->n - 13, "\"coordinates\"", 13)) { t->co = 1; t->pairs = 0; }
        }
        return;
    }
    if (c == '"') { t->in_str = 1; if (t->co == 1) t->co = 0; }
    if (c == '{' || c == '[') {
        t->depth++;
        if (t->co == 1 && c == '[') { t->co = 2; t->co_depth = t->depth; }
        else if (t->co == 2 && t->depth == t->co_depth + 1) {
            if (++t->pairs > 2 && !t->frozen) t->n = t->mark;      /* the point before was too close */
            if (!t->frozen) t->mark = t->n;
        }
    } else if (c == '}' || c == ']') {
        t->depth--;
        if (t->co == 2 && t->depth < t->co_depth) { t->co = t->frozen = 0; }
    }
    thin_put(t, c);
    if (t->co == 2 && c == ']' && t->depth == t->co_depth && !t->frozen && !t->over) {  /* a point is complete */
        char *comma;
        t->buf[t->n] = 0;
        comma = strchr(t->buf + t->mark, ',');
        if (comma) {
            double lon = atof(t->buf + t->mark + 1), lat = atof(comma + 1);
            if (t->pairs == 1) { t->lat1 = lat; t->lon1 = lon; }
            else if (metres(t->lat1, t->lon1, lat, lon) >= 150) t->frozen = 1;
        }
    }
    if (!t->depth) { t->buf[t->n] = 0; if (!t->over) t->item(t->buf); }
}

static void up_add(const char *o);
static int up_n;
static int thin_part(void *arg, const char *data, int n, int size)
{
    (void)size;
    thin_t *t = arg;
    if (t->item == trf_add) trf_bytes += n;
    while (n-- > 0) thin_char(t, *data++);
    return !t->done && !(t->item == up_add && up_n >= 2);
}

static void trf_send(void)                                         /* both lists, merged */
{
    const incident_t *out[TRF_KEEP];
    int a = 0, b = 0, n = 0, k;
    while (n < TRF_KEEP && (a < trf.n || b < blz.n)) {
        if (b >= blz.n || (a < trf.n && trf.i[a].score <= blz.i[b].score)) { out[n++] = &trf.i[a++]; continue; }
        for (k = 0; k < trf.n; k++)                                /* TomTom has it too: it knows the direction */
            if (trf.i[k].kind == blz.i[b].kind && metres(trf.i[k].lat, trf.i[k].lon, blz.i[b].lat, blz.i[b].lon) < 200) break;
        if (k == trf.n) out[n++] = &blz.i[b];
        b++;
    }
    if (!n) { send_body("TRF,0,0"); return; }
    for (k = 0; k < n; k++) {
        const incident_t *t = out[k];
        char l[MSLINE_MAX - 5];
        int at;
        snprintf(l, sizeof l, "TRF,%d,%d,%.5f,%.5f,%d,%d", k + 1, n, t->lat, t->lon, t->kind, t->delay);
        add_text(l, sizeof l, t->road, 15);
        add_text(l, sizeof l - 33, t->text, 90);                   /* room for the second point and the length */
        at = (int)strlen(l);
        snprintf(l + at, sizeof l - at, ",%.5f,%.5f,%d", t->lat2, t->lon2, t->length < 99999 ? t->length : 99999);
        if (k + 1 < n) send_more(l); else send_body(l);
    }
}

static void traffic(char *body, int size)
{
    char url[620];
    thin_t t;
    double lat = pos_lat, lon = pos_lon, course = pos_course, dy, dx, c;
    int fast = pos_kmh >= 80;
    /* a box around the car, rounded to about 1 km (the exact position stays here): 10 km to each side, on fast
     * roads 20 km and moved 12 km ahead */
    c = cos(lat * 0.0174532925);
    if (c < 0.2) c = 0.2;
    if (fast && course >= 0) { lat += 0.108 * cos(course * 0.0174532925); lon += 0.108 * sin(course * 0.0174532925) / c; }
    dy = fast ? 0.18 : 0.09; dx = dy / c;
    if (rte_n > 1) {                                               /* a route: the box around its next 40 km */
        double s = pos_lat, n = pos_lat, w = pos_lon, e = pos_lon;
        int k;
        for (k = 0; k < rte_n; k++) {
            if (rte[2 * k] < s) s = rte[2 * k];
            if (rte[2 * k] > n) n = rte[2 * k];
            if (rte[2 * k + 1] < w) w = rte[2 * k + 1];
            if (rte[2 * k + 1] > e) e = rte[2 * k + 1];
        }
        lat = (s + n) / 2; lon = (w + e) / 2; dy = (n - s) / 2 + 0.02; dx = (e - w) / 2 + 0.02 / c;
    }
    snprintf(url, sizeof url, "https://api.tomtom.com/traffic/services/5/incidentDetails?key=%s&bbox=%.2f,%.2f,%.2f,%.2f"
             "&fields=%%7Bincidents%%7Bgeometry%%7Btype,coordinates%%7D,properties%%7BiconCategory,events%%7Bdescription%%7D,"
             "from,to,length,delay,roadNumbers%%7D%%7D%%7D&language=de-DE&categoryFilter=1,2,3,5,6,7,8,9,11,14&timeValidityFilter=present",
             proto_tt(), lon - dx, lat - dy, lon + dx, lat + dy);
    memset(&t, 0, sizeof t);
    t.buf = body; t.size = size; t.key = "\"incidents\""; t.item = trf_add;
    trf.n = trf_bytes = trf_found = trf_status = 0;
    trf_lat = pos_lat; trf_lon = pos_lon;
    if (!proto_quota()) { trf_wait = 3600000; return; }            /* asked again in an hour: a new day or month? */
    trf_status = proto_stream(url, NULL, thin_part, &t, TRF_LIMIT);
    /* wrong key or the month's free requests used up: an hour's rest; otherwise again in a minute */
    if (trf_status == 403 || trf_status == 401 || trf_status == 429) { trf_wait = 3600000; return; }
    if (trf_status != 200 || !t.in_list) { trf_wait = 60000; return; }
    trf_wait = 0;
    trf_send();
}

/* ---- blitzer.de */

static void blz_add(const char *o)
{
    static const struct { const char *type; int kind; const char *name; } types[] = {
        { "20", 9, "Stauende" }, { "21", 3, "Unfall" }, { "22", 2, "Tagesbaustelle" }, { "23", 5, "Hindernis" }, { "24", 7, "Rutschgefahr" },
        { "25", 4, "Sichtbehinderung" }, { "29", 11, "Defektes Fahrzeug" }, { "closure", 10, "Sperrung" }, { "0", 8, "Blitzer" },
        { "1", 8, "Mobiler Blitzer" }, { "2", 8, "Ampelblitzer" }, { "6", 8, "Abstandskontrolle" }, { "7", 8, "Blitzer-Anh\xC3\xA4nger" }, { "11", 8, "Ampelblitzer" }, { "ts", 8, "Blitzer-Anh\xC3\xA4nger" } };
    const char *v = json_get(o, "type"), *info = json_get(o, "info"), *ad = json_get(o, "address");
    char type[16], street[60], city[40], num[16];
    incident_t t;
    double len = 0, x;
    int k;
    memset(&t, 0, sizeof t);
    if (v && *v == '"') json_text(v, type, sizeof type);
    else if (json_number(v, &x)) snprintf(type, sizeof type, "%d", (int)x);
    else return;
    if (!json_number(json_get(o, "lat"), &t.lat)) { json_text(json_get(o, "lat"), num, sizeof num); t.lat = atof(num); }
    if (!json_number(json_get(o, "lng"), &t.lon)) { json_text(json_get(o, "lng"), num, sizeof num); t.lon = atof(num); }
    if (!t.lat || !t.lon) return;
    if (atoi(type) >= 1000) {                                      /* several reports drawn as one: ask for a smaller box */
        if (metres(pos_lat, pos_lon, t.lat, t.lon) < 2500) blz_cluster = 1;
        return;
    }
    for (k = 0; k < (int)(sizeof types / sizeof types[0]) && strcmp(types[k].type, type); k++) { }
    if (k == (int)(sizeof types / sizeof types[0])) return;
    t.kind = types[k].kind; t.lat2 = t.lat; t.lon2 = t.lon;
    for (k = 0; k < blz.n; k++) if (blz.i[k].lat == t.lat && blz.i[k].lon == t.lon && blz.i[k].kind == t.kind) return;   /* both boxes have it */
    for (k = 0; strcmp(types[k].type, type); k++) { }
    json_text(json_get(ad, "street"), street, sizeof street);
    json_text(json_get(ad, "city"), city, sizeof city);
    if (!street[0]) json_text(json_get(info, "reason"), street, sizeof street);
    if ((street[0] == 'A' || street[0] == 'B') && isdigit((unsigned char)street[street[1] == ' ' ? 2 : 1])) {
        int n = (int)strcspn(street, ",;/(");
        if (n < (int)sizeof t.road) { memcpy(t.road, street, n); t.road[n] = 0; }
    }
    snprintf(t.text, sizeof t.text, "%s", types[k].name);
    if (t.kind == 8) {                                             /* the speed limit goes where others have the delay */
        v = json_get(o, "vmax");
        if (json_number(v, &x)) t.delay = (int)x; else { json_text(v, num, sizeof num); t.delay = atoi(num); }
        if (t.delay < 10 || t.delay > 130 || !strcmp(type, "2") || !strcmp(type, "11")) t.delay = 0;
    } else if (t.kind == 9) {
        v = json_get(info, "delay");
        if (!json_number(v, &x)) { json_text(v, num, sizeof num); x = atof(num); }
        t.delay = (int)(x + 59) / 60;
        v = json_get(info, "length");
        if (!json_number(v, &len)) { json_text(v, num, sizeof num); len = atof(num); }
        if (len > 0 && len < 200) t.length = (int)(len * 1000);
        if (len >= 0.1 && len < 200) snprintf(t.text, sizeof t.text, "Stauende, %d,%d km", (int)len, (int)(len * 10) % 10);
    }
    k = (int)strlen(t.text);
    if (street[0]) snprintf(t.text + k, sizeof t.text - k, ": %s", street);
    k = (int)strlen(t.text);
    if (city[0] && k < 60) snprintf(t.text + k, sizeof t.text - k, ", %.30s", city);
    clean_end(t.text);
    blz_found++;
    list_add(&blz, &t);
}

static int blitzer_box(char *body, int size, double half, double ahead)      /* kilometres */
{
    char url[300];
    thin_t t;
    double lat = pos_lat, lon = pos_lon, course = pos_course, c = cos(lat * 0.0174532925);
    int status;
    if (c < 0.2) c = 0.2;
    if (course >= 0) { lat += ahead / 111.32 * cos(course * 0.0174532925); lon += ahead / 111.32 * sin(course * 0.0174532925) / c; }
    snprintf(url, sizeof url, "https://www.blitzer.de/karte/api/markers?type=0,1,2,6,7,11,ts,20,21,22,23,24,25,29,closure&box=%.2f,%.2f,%.2f,%.2f&z=18",
             lat - half / 111.32, lon - half / 111.32 / c, lat + half / 111.32, lon + half / 111.32 / c);
    memset(&t, 0, sizeof t);
    t.buf = body; t.size = size; t.key = "\"pois\""; t.item = blz_add;
    status = proto_stream(url, NULL, thin_part, &t, 200000);
    return status;                                                 /* an empty box has "pois":null: fine too */
}

static void blitzer(char *body, int size)
{
    blz.n = blz_found = blz_cluster = blz_status = 0;
    blz_lat = pos_lat; blz_lon = pos_lon;
    blz_status = blitzer_box(body, size, 5, pos_kmh >= 60 ? 3 : 1);
    if (blz_status == 200 && blz_cluster) blitzer_box(body, size, 1.6, 1);       /* a town: once more, close by */
    blz_wait = blz_status == 200 ? 0 : blz_status > 0 ? 3600000 : 60000;
    if (blz_status == 200) trf_send();
}

static int blz_wanted(void)
{
    unsigned age = now - blz_ms;
    if (!proto_blitzer() || !have_pos) return 0;
    if (blz_wait) return age >= blz_wait;
    if (blz_due) return 1;
    if (age < 120000) return 0;
    if (metres(blz_lat, blz_lon, pos_lat, pos_lon) > 3000) return 1;
    return age >= (pos_kmh >= 5 ? 300000u : 900000u);
}

void proto_traffic_key(void) { trf_wait = 0; trf_due = 1; }
void proto_traffic_info(int *status, int *bytes, int *found, int *bs, int *bf) { *status = trf_status; *bytes = trf_bytes; *found = trf_found; *bs = blz_status; *bf = blz_found; }

/* every 5 minutes while driving, every 20 standing, after 4 when the car is leaving the box: 12 to 15 an hour. proto_quota()
 * holds back when the 2500 free requests a month run short. */
static int trf_wanted(void)
{
    unsigned age = now - trf_ms;
    if (!proto_tt()[0] || !have_pos) return 0;
    if (trf_wait) return age >= trf_wait;
    if (trf_due) return age >= 20000 || !trf_ms;
    if (age < 240000) return 0;
    if (metres(trf_lat, trf_lon, pos_lat, pos_lon) > (pos_kmh >= 80 ? 12000 : 6000)) return 1;
    return age >= (pos_kmh >= 5 ? 300000u : 1200000u);
}

/* ---------------------------------------------------------------- music: what plays and its cover
 *
 * The Garmin reports the phone's title ($TRACK, from Bluetooth). Spotify (own app keys) names the exact song; without
 * keys, or when the phone plays something else, iTunes is searched by name. The cover goes out as $IMG lines. */

#define IMG_CHUNK  132                                             /* = ESP_IMG_CHUNK of the shell */
#define COVER_BYTES 8000                                           /* < ESP_PIC_MAX of a shell before 0.7 */
#define COVER_BIG 11000                                            /* < its ESP_PIC_MAX from 0.7 on (12288) */

typedef struct { char artist[64], title[100], album[64]; } track_t;
static track_t trk;                                                /* written by the link task */
static volatile unsigned trk_no, trk_ms;                           /* counts changes; when the last one came */
static char sp_token[700], sp_song[40];
static unsigned sp_until, sp_pause, sp_pause_ms;
static volatile int sp_tell;                                       /* the Garmin wants state and time, also for the same song */
static int sp_on_hold, sp_was_playing, now_id, music_tries;
static volatile int music_due, next_due, next_off;                 /* next_off: Spotify does not tell what comes next */
static volatile unsigned next_ms;
static unsigned music_ms, music_wait;

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* "Song" = "song" = "Song - Remastered 2011" = "Song (feat. X)", as in src/espcover.c */
static int same_title(const char *a, const char *b)
{
    int n = 0;
    while (*a && *b && lower((unsigned char)*a) == lower((unsigned char)*b)) { a++; b++; n++; }
    if (!*a && !*b) return 1;
    if (!n) return 0;
    if (!*a) a = b; else if (*b) return 0;
    return n >= 40 || !strncmp(a, " - ", 3) || !strncmp(a, " (", 2) || !strncmp(a, " [", 2);
}

/* does one artist text contain the other ("A" / "A, B" / "A & B")? */
static int same_artist(const char *a, const char *b)
{
    const char *t;
    size_t n;
    if (strlen(a) > strlen(b)) { t = a; a = b; b = t; }
    n = strlen(a);
    if (!n) return 0;
    for (; strlen(b) >= n; b++) {
        size_t k = 0;
        while (k < n && lower((unsigned char)a[k]) == lower((unsigned char)b[k])) k++;
        if (k == n) return 1;
    }
    return 0;
}

/* Covers for a Garmin that greets with version 0.6 or newer: $PIC,key,offset,bytes,size,title and behind the line the bytes
 * as they are (packed by cover.c), about 1000 at a time so that other lines fit in between. The key says which picture it
 * is. The Garmin keeps 24 of them and lists them after connecting ($HAVE): those only need $COV,key,title. $NEED,key: it
 * does not have it any more. Older ones get a JPEG in $IMG lines (base 64). */
#define PIC_PART   1000
#define HAVE       24                                              /* = ESP_PICS */
static volatile unsigned have[HAVE];
static volatile int have_at;

static unsigned pic_key(const char *url)
{
    unsigned h = 2166136261u;
    for (; *url; url++) h = (h ^ (unsigned char)*url) * 16777619u;
    h = (h >> 24 ^ h) & 0xFFFFFF;
    return h ? h : 1;
}
static int have_find(unsigned key) { int k; for (k = 0; k < HAVE; k++) if (have[k] == key) return k; return -1; }
static void have_add(unsigned key) { if (have_find(key) < 0) { have[have_at] = key; have_at = (have_at + 1) % HAVE; } }

static int send_pic(unsigned key, const unsigned char *data, int n, const char *title)        /* 0 = given up: another song */
{
    unsigned no = trk_no;
    int at, k;
    for (at = 0; at < n; at += k) {
        char b[MSLINE_MAX];
        k = n - at < PIC_PART ? n - at : PIC_PART;
        snprintf(b, sizeof b, "PIC,%X,%d,%d,%d", key, at, k, n);
        if (!at) add_text(b, sizeof b - 8, title, 90);
        proto_lock(1);
        wire_out();
        wire_line(b);
        memcpy(wire + wire_n, data + at, k);
        wire_n += k;
        wire_out();
        proto_lock(0);
        if (no != trk_no && !same_title(title, trk.title)) return 0;        /* the next song already, and not its cover */
    }
    return 1;
}

static void send_known(unsigned key, const char *title)
{
    char b[MSLINE_MAX];
    snprintf(b, sizeof b, "COV,%X", key);
    add_text(b, sizeof b - 8, title, 90);
    send_body(b);
}

static char now_text[MSLINE_MAX];                                  /* the last $NOW without its number */

static void now_line(void)
{
    char b[MSLINE_MAX];
    now_id = now_id % 30000 + 1;
    snprintf(b, sizeof b, "NOW,%d%s", now_id, now_text);
    send_body(b);
}

static int send_image(const unsigned char *data, int n)            /* older shells. 0 = given up: the phone plays another song */
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned no = trk_no;
    int at, line = 0, lines = (n + IMG_CHUNK - 1) / IMG_CHUNK;
    if (n <= 0) return 0;
    now_line();                                                    /* every picture has its own number */
    for (at = 0; at < n; at += IMG_CHUNK) {
        char b[MSLINE_MAX];
        int m = snprintf(b, sizeof b, "IMG,%d,%d,%d,%d,", now_id, ++line, lines, n), k;
        for (k = at; k < n && k < at + IMG_CHUNK; k += 3) {
            unsigned v = data[k] << 16 | (k + 1 < n ? data[k + 1] << 8 : 0) | (k + 2 < n ? data[k + 2] : 0);
            b[m++] = abc[v >> 18]; b[m++] = abc[v >> 12 & 63];
            b[m++] = k + 1 < n ? abc[v >> 6 & 63] : '=';
            b[m++] = k + 2 < n ? abc[v & 63] : '=';
        }
        b[m] = 0;
        if (line < lines) send_more(b); else send_body(b);
        if (no != trk_no) return 0;
    }
    return 1;
}

typedef struct { unsigned char *out; int max, n, side, quality, left, block; } load_t;

static void load_cover(void *arg)                                  /* while the connection is open */
{
    load_t *l = arg;
    proto_memory(&l->left, &l->block);
    if (l->side) { l->n = cover_shrink(proto_read, l->side, l->quality, l->out, l->max); return; }
    l->n = proto_read(l->out, l->max);                             /* side 0: goes out as it is */
    if (l->n == l->max || l->n < 4 || l->out[0] != 0xFF || l->out[l->n - 2] != 0xFF || l->out[l->n - 1] != 0xD9) l->n = 0;   /* more, or cut off */
}

static void tell(const char *text)                                 /* monitor, and debug.txt on the Garmin */
{
    char b[MSLINE_MAX] = "LOG";
    proto_log(text);
    add_text(b, sizeof b - 8, text, 190);
    send_body(b);
}

/* Both servers also give the (public) pictures without encryption: a secure connection took 35 KB and over a second each
 * time, and with the Garmin connected Bluetooth ran out of memory (log 2026-12-19) */
static void plain(char *out, int size, const char *url)
{
    const char *h = strncmp(url, "https://", 8) ? NULL : url + 8, *e = h ? strchr(h, '/') : NULL;
    int open = e && ((e - h == 9 && !strncmp(h, "i.scdn.co", 9)) || (e - h > 13 && !strncmp(e - 13, ".mzstatic.com", 13)));
    snprintf(out, size, "%s%s", open ? "http://" : "", open ? h : url);
}

static int send_loaded(unsigned key, load_t *l, const char *title)
{
    if (gar_new) return send_pic(key, l->out, l->n, title);
    if (l->out[0] == 'C')                                          /* packed: unpack it for the older shell, behind it in `body` */
        return send_image(l->out + l->n, cp_to_jpeg(l->out, l->n, l->out + l->n, PROTO_BODY - l->n));
    return send_image(l->out, l->n);
}

/* the cover in full size, 200 x 200 as the Garmin shows it. quick: bytes of the small one, which tell how busy the picture
 * is - fine texture hides a coarser coding, and would take 10 s to send (measured with photos: 460 B -> 4 KB, 600 B -> 9 KB).
 * From shell 0.7 on a finer coding: quality 46 looked soft in the car (2026-12-21). Measured with 7 pictures: 62 = 1.25 times
 * the bytes of 46, 70 = 1.45 times, 78 = 1.75 times; the Garmin sharpens a little after decoding, which costs no bytes */
static int load_big(const char *url, load_t *l, int quick)
{
    char from[210];
    int code;
    l->n = 0; l->side = 200; l->max = gar_big ? COVER_BIG : COVER_BYTES;
    if (gar_big) l->quality = !quick ? 72 : quick < 430 ? 85 : quick < 490 ? 78 : quick < 560 ? 70 : quick < 720 ? 62 : 55;
    else l->quality = !quick ? 62 : quick < 430 ? 78 : quick < 490 ? 70 : quick < 560 ? 57 : 46;
    plain(from, sizeof from, url);
    code = proto_pull(from, load_cover, l);
    if (code == 200 && !l->n && quick) {                           /* did not fit: once more, coarser */
        l->quality = gar_big && l->quality > 50 ? l->quality - 22 : 30;
        code = proto_pull(from, load_cover, l);
    }
    return code;
}

/* First a small, soft version of about half a KB, then the sharp one: Bluetooth does about 1 KB/s, so nothing goes out as
 * big as it came. 1 = something was shown */
static int send_cover(const char *url, const char *small, const char *title, char *body, int size)
{
    load_t l;
    char t[190], from[210];
    unsigned t0 = proto_ms(), t1, t2, t3, no = trk_no, key = pic_key(url);
    int code, quick = 0;
    if (gar_new && have_find(key) >= 0) { send_known(key, title); tell("Cover: war schon da"); return 1; }
    memset(&l, 0, sizeof l);
    l.out = (unsigned char *)body; l.max = size; l.side = 56; l.quality = 50;
    plain(from, sizeof from, small);
    if (from[0] && proto_pull(from, load_cover, &l) == 200 && l.n) { quick = l.n; send_loaded(key, &l, title); }
    t1 = proto_ms();
    if (no != trk_no) return 1;                                    /* already the next song */
    l.n = 0;
    code = load_big(url, &l, quick);
    t2 = proto_ms();
    if (l.n && no == trk_no) { if (send_loaded(key, &l, title)) have_add(key); }
    else if (!l.n && !quick && code == 200 && small[0]) {          /* a kind of JPEG the decoder does not know: the small one as it is */
        l.side = 0; l.max = 6000 < size ? 6000 : size;
        plain(from, sizeof from, small);
        if (proto_pull(from, load_cover, &l) == 200 && l.n) { quick = l.n; if (send_loaded(key, &l, title)) have_add(key); l.n = 0; }
    }
    t3 = proto_ms();
    snprintf(t, sizeof t, "Cover: klein %d B nach %u ms, gross HTTP %d, %d B, geladen in %u ms, gesendet in %u ms, Speicher %d/%d",
             quick, t1 - t0, code, l.n, t2 - t1, t3 - t2, l.left, l.block);
    tell(t);
    return l.n > 0 || (quick && code == 200);
}

static void send_now(const char *artist, const char *title, const char *album, int playing, long pos, long len)
{
    int n;
    now_text[0] = 0;                                               /* limits: the line must hold all of them */
    add_text(now_text, 64, artist, 60);
    add_text(now_text, 160, title, 90);
    add_text(now_text, MSLINE_MAX - 45, album, 60);
    n = (int)strlen(now_text);
    snprintf(now_text + n, sizeof now_text - n, ",%d,%ld,%ld", playing, pos, len);
    now_line();
}

static int spotify_login(char *body, int size)
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static char form[900];
    char pair[140], auth[220] = "Basic ", renewed[500];
    double v = 3600;
    int n, k, o = 6, code;
    n = snprintf(pair, sizeof pair, "%s:%s", proto_spotify(0), proto_spotify(1));
    if (n >= (int)sizeof pair) return 0;
    for (k = 0; k < n; k += 3) {
        unsigned w = (unsigned char)pair[k] << 16 | (k + 1 < n ? (unsigned char)pair[k + 1] << 8 : 0) | (k + 2 < n ? (unsigned char)pair[k + 2] : 0);
        auth[o++] = abc[w >> 18]; auth[o++] = abc[w >> 12 & 63];
        auth[o++] = k + 1 < n ? abc[w >> 6 & 63] : '='; auth[o++] = k + 2 < n ? abc[w & 63] : '=';
    }
    auth[o] = 0;
    strcpy(form, "grant_type=refresh_token&refresh_token=");
    url_text(form + strlen(form), (int)(sizeof form - strlen(form)), proto_spotify(2));
    code = proto_http_auth("https://accounts.spotify.com/api/token", auth, form, body, size);
    if (code >= 400 && code < 429) { sp_on_hold = 1; proto_log("Spotify: Anmeldung abgelehnt, Schluessel pruefen"); }
    if (code != 200) return 0;
    strcpy(sp_token, "Bearer ");
    json_text(json_get(body, "access_token"), sp_token + 7, sizeof sp_token - 7);
    if (!sp_token[7]) { sp_token[0] = 0; return 0; }
    json_number(json_get(body, "expires_in"), &v);
    sp_until = now + (unsigned)(v > 120 ? v - 60 : 60) * 1000;
    json_text(json_get(body, "refresh_token"), renewed, sizeof renewed);
    if (renewed[0] && strcmp(renewed, proto_spotify(2))) proto_spotify_token(renewed);
    return 1;
}

static void sp_images(const char *item, char *url, int size, char *small, int small_size)        /* the one of 300 pixels, and the smallest */
{
    const char *im;
    int best = 1 << 30;
    url[0] = small[0] = 0;
    for (im = json_first(json_get(json_get(item, "album"), "images")); im; im = json_next(im)) {
        double w = 1000;
        int d = json_number(json_get(im, "width"), &w) ? abs((int)w - 300) : 1000;
        if (w <= 100) json_text(json_get(im, "url"), small, small_size);
        if (d < best) { best = d; json_text(json_get(im, "url"), url, size); }
    }
}

/* 1 = done, 0 = Spotify plays nothing or something else, -1 = try again soon */
static int spotify(const track_t *t, char *body, int size)
{
    static char bad_song[40];
    static int bad_tries;
    char id[40], title[100], artist[64], album[64], url[200] = "", small[200] = "";
    const char *item, *im;
    double pos = 0, len = 0;
    int code, playing;
    if (!sp_token[0] || (int)(now - sp_until) >= 0) if (!spotify_login(body, size)) return sp_on_hold ? 0 : -1;
    code = proto_http_auth("https://api.spotify.com/v1/me/player/currently-playing?market=from_token", sp_token, NULL, body, size);
    if (code == 401) { sp_token[0] = 0; return -1; }
    if (code == 429) { sp_pause = 30000; sp_pause_ms = now; return 0; }
    if (code == 204) return 0;
    if (code != 200) return code < 0 ? -1 : 0;
    item = json_get(body, "item");
    json_text(json_get(item, "id"), id, sizeof id);
    json_text(json_get(item, "name"), title, sizeof title);
    if (!title[0] || (t->title[0] && !same_title(t->title, title))) return 0;
    im = json_get(body, "is_playing");
    playing = im && *im == 't';
    if (id[0] && !strcmp(id, sp_song) && playing == sp_was_playing && !sp_tell) return 1;
    sp_tell = 0;
    json_text(json_get(json_first(json_get(item, "artists")), "name"), artist, sizeof artist);
    json_text(json_get(json_get(item, "album"), "name"), album, sizeof album);
    json_number(json_get(body, "progress_ms"), &pos);
    json_number(json_get(item, "duration_ms"), &len);
    sp_images(item, url, sizeof url, small, sizeof small);
    /* the phone's own spelling of the title: the shell compares it */
    send_now(artist, t->title[0] ? t->title : title, album, playing, (long)pos, (long)len);
    sp_was_playing = playing;
    if (!strcmp(id, sp_song)) return 1;
    if (url[0] && !send_cover(url, small, t->title[0] ? t->title : title, body, size)) {
        if (strcmp(id, bad_song)) { strcpy(bad_song, id); bad_tries = 0; }
        if (++bad_tries < 6) return -1;                            /* it will not work: stop loading it for ever */
    }
    bad_song[0] = 0;
    strcpy(sp_song, id);
    if (gar_new && !next_off) { next_due = 1; next_ms = proto_ms(); }
    return 1;
}

/* The covers of the next two songs (Spotify's queue) go over while this one plays: then they are there when the song
 * starts. The answer is over 100 KB long; it is read piece by piece and given up after two songs. */
static struct { char title[100], url[100], small[100]; } up[2];
static void up_add(const char *o)
{
    if (up_n >= 2) return;
    json_text(json_get(o, "name"), up[up_n].title, sizeof up[0].title);
    sp_images(o, up[up_n].url, sizeof up[0].url, up[up_n].small, sizeof up[0].small);
    if (up[up_n].title[0] && up[up_n].url[0]) up_n++;
}

static void upcoming(char *body, int size)
{
    load_t l;
    thin_t t;
    unsigned no = trk_no, t0 = proto_ms(), t1;
    int code, k, sent = 0, bytes = 0;
    char b[120], from[120];
    if (!sp_token[0] || (int)(now - sp_until) >= 0 || next_off || !gar_new) return;
    memset(&t, 0, sizeof t);
    t.buf = body; t.size = size; t.key = "\"queue\""; t.item = up_add;
    up_n = 0;
    code = proto_stream("https://api.spotify.com/v1/me/player/queue", sp_token, thin_part, &t, 400000);
    if (code == 401) sp_token[0] = 0;
    if (code == 403 || code == 404) next_off = 1;                  /* not with this account */
    t1 = proto_ms();
    for (k = 0; k < up_n && no == trk_no; k++) {
        unsigned key = pic_key(up[k].url);
        if (have_find(key) >= 0) { send_known(key, up[k].title); continue; }
        memset(&l, 0, sizeof l);
        l.out = (unsigned char *)body; l.max = size; l.side = 56; l.quality = 50;
        plain(from, sizeof from, up[k].small);
        if (from[0]) proto_pull(from, load_cover, &l);
        if (load_big(up[k].url, &l, l.n) != 200 || !l.n || no != trk_no) break;
        if (send_pic(key, l.out, l.n, up[k].title)) { have_add(key); sent++; bytes += l.n; }
    }
    snprintf(b, sizeof b, "Naechste Cover: HTTP %d, %d Lieder in %u ms, %d gesendet, %d B in %u ms", code, up_n, t1 - t0, sent, bytes, proto_ms() - t1);
    tell(b);
}

static int itunes(const track_t *t, char *body, int size)          /* 1 = done (also: nothing found), -1 = try again */
{
    char url[520], q[170], term[330], found[200] = "", small[200], name[100], who[64], *p;
    const char *r;
    int code, pass;
    snprintf(q, sizeof q, "%s %s", t->artist, t->title);
    p = q + strlen(t->artist) + 1;                                 /* "(feat. X)", "- Remastered" only disturb the search */
    if (strstr(p, " (") && strstr(p, " (") > p) *strstr(p, " (") = 0;
    if (strstr(p, " - ") && strstr(p, " - ") > p) *strstr(p, " - ") = 0;
    url_text(term, sizeof term, q);
    snprintf(url, sizeof url, "https://itunes.apple.com/search?entity=song&limit=5&country=DE&term=%s", term);
    code = proto_http(url, body, size);
    if (code != 200) return -1;
    for (pass = 0; pass < 2 && !found[0]; pass++)                  /* title and artist, else the artist with a similar title */
        for (r = json_first(json_get(body, "results")); r && !found[0]; r = json_next(r)) {
            json_text(json_get(r, "trackName"), name, sizeof name);
            json_text(json_get(r, "artistName"), who, sizeof who);
            if (t->artist[0] && !same_artist(t->artist, who)) continue;
            if (pass ? strncmp(name, t->title, 4) || !t->artist[0] : !same_title(t->title, name)) continue;
            json_text(json_get(r, "artworkUrl100"), found, sizeof found);
        }
    if (!found[0]) { tell("Cover: bei iTunes nicht gefunden"); return 1; }
    strcpy(small, found);
    p = strstr(small, "100x100");
    if (p) memmove(p + 5, p + 7, strlen(p + 7) + 1), memcpy(p, "60x60", 5);
    p = strstr(found, "100x100");
    if (p) memcpy(p, "300x300", 7);
    send_now(t->artist, t->title, t->album, 1, 0, 0);
    return send_cover(found, small, t->title, body, size) ? 1 : -1;
}

static void music(char *body, int size)
{
    track_t t;
    int only = sp_tell;                                            /* the Garmin only asked for state and time */
    unsigned no;
    int r = 0, have_keys = proto_spotify(0)[0] && proto_spotify(1)[0] && proto_spotify(2)[0] && !sp_on_hold;
    do { no = trk_no; t = trk; } while (no != trk_no);             /* the link task may just be writing it */
    t.title[sizeof t.title - 1] = t.artist[sizeof t.artist - 1] = t.album[sizeof t.album - 1] = 0;
    if (sp_pause && now - sp_pause_ms < sp_pause) have_keys = 0; else sp_pause = 0;
    if (have_keys) r = spotify(&t, body, size);
    /* Spotify's service lags a little behind the phone: ask three times before guessing by name */
    if (only) { sp_tell = 0; if (r < 0 || r == 1 || no == trk_no) return; }
    if (have_keys && r != 1 && t.title[0] && music_tries < 2) { music_tries++; music_wait = 1000; music_due = 1; return; }
    if (r != 1 && t.title[0]) {
        r = itunes(&t, body, size);
        if (r < 0 && music_tries < 6) { music_tries++; music_wait = 10000; music_due = 1; return; }
    }
}

/* ---------------------------------------------------------------- song texts with times (lrclib.net, free, no key)
 *
 * The Garmin asks with $LYR,id,artist,title,seconds while its karaoke page is open. The answer is read piece by piece and
 * goes out line by line, nothing is kept: $LYR,id,n,start_ms,end_ms,text,words and at the end $LYR,id,0,count,kind
 * (count -1: no answer; kind 1 lines, 2 words, 3 without singing). `words`: three characters per word - its length in
 * bytes, then its start after the line's start in steps of 20 ms, as base 64 digits. */

static struct { char artist[64], title[100]; int len; volatile int id; } lyq;      /* written by the link task */
#define LY_TEXT 190                                                /* room for text and words in one line */
typedef struct {
    int id, mode, esc, uni, uni_n, high, skip_words, has_words, no_singing;      /* mode: 0 between, 1 syncedLyrics, 2 lyricsfile */
    char tail[24], in[260]; int tail_n, n;                         /* the last characters; the line being read */
    char text[LY_TEXT + 8], words[LY_TEXT + 8], word[96];
    int text_n, words_n, room, ms, end, in_lines, word_open, whole;
    int count;
} lyp_t;

static void ly_emit(lyp_t *l, int ms, int end, const char *text, const char *words)
{
    char b[MSLINE_MAX];
    if (ms < 0) return;
    snprintf(b, sizeof b, "LYR,%d,%d,%d,%d", l->id, ++l->count, ms, end);
    add_text(b, sizeof b - 8, text, LY_TEXT);
    if (words[0] && strlen(b) + strlen(words) + 8 < sizeof b) { strcat(b, ","); strcat(b, words); }
    send_more(b);
}

static void ly_flush(lyp_t *l)                                     /* the line of the word file is complete */
{
    while (l->text_n && l->text[l->text_n - 1] == ' ') l->text[--l->text_n] = 0;
    if (l->text_n) ly_emit(l, l->ms, l->end, l->text, l->words);
    l->text_n = l->words_n = l->room = 0; l->text[0] = l->words[0] = 0; l->word_open = 0; l->ms = l->end = -1; l->whole = 0;
}

/* a YAML value: plain, '...' ('' = ') or "..." */
static void yaml_text(const char *p, char *out, int size)
{
    int n = 0, q = *p == '\'' || *p == '"' ? *p : 0;
    if (q) p++;
    for (; *p && n < size - 1; p++) {
        if (q && *p == q) { if (q == '\'' && p[1] == q) p++; else break; }
        else if (q == '"' && *p == '\\' && p[1]) p++;
        out[n++] = *p;
    }
    while (n > 0 && ((unsigned char)out[n - 1] & 0x80) && *p && ((unsigned char)*p & 0xC0) == 0x80) n--;      /* no half letter */
    out[n] = 0;
}

static void ly_word(lyp_t *l, int ms)
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int n = (int)strlen(l->word), k, esc = n, at;
    if (n > 63) { for (n = 63; n > 0 && ((unsigned char)l->word[n] & 0xC0) == 0x80; n--) { } l->word[n] = 0; }
    for (k = 0; k < n; k++) if (strchr(",*$%", l->word[k])) esc += 2;
    if (!n) return;
    if (l->room + esc + 3 > LY_TEXT) {                             /* a long line: go on in a new one */
        int end = l->end;
        l->end = ms;
        ly_flush(l);
        l->ms = ms; l->end = end;
    }
    if (l->ms < 0) l->ms = ms;
    if (l->whole) { l->whole = 0; l->text_n = l->room = 0; }        /* so far the text of the whole line stood here */
    memcpy(l->text + l->text_n, l->word, n + 1);
    l->text_n += n; l->room += esc + 3;
    at = (ms - l->ms) / 20;
    at = at < 0 ? 0 : at > 4095 ? 4095 : at;
    l->words[l->words_n++] = abc[n]; l->words[l->words_n++] = abc[at >> 6]; l->words[l->words_n++] = abc[at & 63]; l->words[l->words_n] = 0;
}

static void ly_line(lyp_t *l)                                      /* one line of the text is in l->in */
{
    char *s = l->in;
    l->in[l->n] = 0; l->n = 0;
    if (l->mode == 1) {                                            /* [mm:ss.xx] text */
        int m = 0; double sec = 0; char *e = strchr(s, ']');
        if (s[0] != '[' || !e || sscanf(s, "[%d:%lf", &m, &sec) != 2) return;
        while (*++e == ' ') { }
        ly_emit(l, (int)((m * 60 + sec) * 1000 + 0.5), -1, e, "");
        return;
    }
    if (!strncmp(s, "lines:", 6)) { l->in_lines = 1; return; }
    if (!l->in_lines) return;
    if (!strncmp(s, "- text:", 7)) {
        ly_flush(l);
        for (s += 7; *s == ' '; s++) { }
        yaml_text(s, l->text, 150);
        l->text_n = (int)strlen(l->text); l->whole = 1;
    } else if (!strncmp(s, "  start_ms:", 11)) l->ms = atoi(s + 11);
    else if (!strncmp(s, "  end_ms:", 9)) l->end = atoi(s + 9);
    else if (!strncmp(s, "  - text:", 9)) {
        for (s += 9; *s == ' '; s++) { }
        yaml_text(s, l->word, sizeof l->word); l->word_open = 1;
    } else if (!strncmp(s, "    start_ms:", 13)) { if (l->word_open) ly_word(l, atoi(s + 13)); l->word_open = 0; }
    else if (s[0] && s[0] != ' ' && s[0] != '-') { ly_flush(l); l->in_lines = 0; }
}

static void ly_char(lyp_t *l, char c)
{
    if (c == '\n') ly_line(l);
    else if (c != '\r' && l->n < (int)sizeof l->in - 1) l->in[l->n++] = c;
}

static int ly_ends(const lyp_t *l, const char *what)
{
    int n = (int)strlen(what);
    return l->tail_n >= n && !memcmp(l->tail + l->tail_n - n, what, n);
}

static int ly_part(void *arg, const char *data, int n, int size)
{
    lyp_t *l = arg;
    (void)size;
    if (l->id != lyq.id) return 0;                                 /* the next song already */
    for (; n > 0; n--, data++) {
        char c = *data;
        if (l->mode) {                                             /* inside a JSON text */
            if (l->uni_n) {
                l->uni = l->uni * 16 + (c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
                if (--l->uni_n) continue;
                if (l->uni >= 0xD800 && l->uni < 0xDC00) { l->high = l->uni; continue; }
                if (l->uni >= 0xDC00 && l->uni < 0xE000) continue;      /* emoji: no letter for it in the font */
                if (l->uni < 0x80) ly_char(l, (char)l->uni);
                else if (l->uni < 0x800) { ly_char(l, (char)(0xC0 | l->uni >> 6)); ly_char(l, (char)(0x80 | (l->uni & 63))); }
                else { ly_char(l, (char)(0xE0 | l->uni >> 12)); ly_char(l, (char)(0x80 | (l->uni >> 6 & 63))); ly_char(l, (char)(0x80 | (l->uni & 63))); }
            } else if (l->esc) {
                l->esc = 0;
                if (c == 'u') { l->uni = 0; l->uni_n = 4; }
                else ly_char(l, c == 'n' ? '\n' : c == 't' ? ' ' : c == 'r' ? '\r' : c);
            } else if (c == '\\') l->esc = 1;
            else if (c == '"') {
                if (l->n) ly_line(l);
                if (l->mode == 2) ly_flush(l);
                l->mode = 0; l->tail_n = 0;
                if (l->count) return 0;                            /* got it: the rest is not needed */
            } else ly_char(l, c);
            continue;
        }
        if (c == ' ') continue;
        if (l->tail_n == (int)sizeof l->tail) { memmove(l->tail, l->tail + 1, sizeof l->tail - 1); l->tail_n--; }
        l->tail[l->tail_n++] = c;
        if (c == 'e') {
            if (ly_ends(l, "\"hasWordSync\":true")) l->has_words = 1;
            else if (ly_ends(l, "\"instrumental\":true")) l->no_singing = 1;
        } else if (c == '"') {
            if (ly_ends(l, "\"syncedLyrics\":\"") && !(l->has_words && !l->skip_words)) l->mode = 1;
            else if (ly_ends(l, "\"lyricsfile\":\"") && l->has_words && !l->skip_words) { l->mode = 2; l->ms = l->end = -1; }
        }
    }
    return 1;
}

static void lyrics(char *body, int size)
{
    lyp_t *l = (lyp_t *)(void *)body;                              /* the work space of the job: nothing extra in memory */
    static char artist[64], title[100], a[200], t[310], url[600];        /* off the stack: TLS needs it */
    char b[160], *p;
    int id, len, pass, code = 0, skip = 0, kind = 0, count = 0;
    unsigned t0 = proto_ms();
    if (size < (int)sizeof *l) return;
    id = lyq.id; len = lyq.len;
    snprintf(artist, sizeof artist, "%s", lyq.artist); snprintf(title, sizeof title, "%s", lyq.title);
    if (id != lyq.id || !title[0]) return;                         /* another request came in: its job follows */
    /* as the phone says it; then without the extras; then any length; at last a loose search, which also finds
     * "Titel (mit X)" under "Titel" and other spellings (it gives a list: the first one with times is taken) */
    for (pass = 0; pass < 4 && !count; pass++) {
        if (pass == 1) {
            int cut = 0;
            if ((p = strstr(title, " (")) || (p = strstr(title, " - ")) || (p = strstr(title, " ["))) { *p = 0; cut = 1; }
            if ((p = strstr(artist, ", ")) || (p = strstr(artist, " & ")) || (p = strstr(artist, " feat"))) { *p = 0; cut = 1; }
            if (!cut) continue;                                    /* the same question again: 2 s for nothing */
        }
        url_text(a, sizeof a, artist); url_text(t, sizeof t, title);
        snprintf(url, sizeof url, "https://lrclib.net/api/%s?artist_name=%s&track_name=%s", pass == 3 ? "search" : "get", a, t);
        if (pass < 2 && len > 0) snprintf(url + strlen(url), sizeof url - strlen(url), "&duration=%d", len);
        if (pass == 3) skip = 1;                                   /* from a list only the lines with times */
        memset(l, 0, sizeof *l);
        l->id = id; l->skip_words = skip;
        code = proto_stream(url, NULL, ly_part, l, 200000);
        if (id != lyq.id) return;
        count = l->count;
        if (count) kind = l->has_words && !skip ? 2 : 1;
        else if (code == 200 && l->no_singing && pass < 3) { kind = 3; break; }      /* a list: that may be another one */
        else if (code == 200 && l->has_words && !skip) { skip = 1; pass--; }      /* a word file of another kind: take the lines */
        else if (code != 200 && code != 404) break;                /* no connection, or asked too often */
    }
    if (code != 200 && code != 404 && !count) count = -1;
    snprintf(b, sizeof b, "LYR,%d,0,%d,%d", id, count, kind);
    send_body(b);
    snprintf(b, sizeof b, "Songtext: %d Zeilen, Art %d, HTTP %d, %u ms", count, kind, code, proto_ms() - t0);
    tell(b);
}

static int music_wanted(void)
{
    int keys = proto_spotify(0)[0] && proto_spotify(1)[0] && proto_spotify(2)[0] && !sp_on_hold;
    if (music_due) return now - trk_ms >= 400 && now - music_ms >= music_wait;   /* 0.4 s: artist and title come apart */
    return keys && !trk.title[0] && now - music_ms >= 15000;       /* the phone sends no title: ask Spotify now and then */
}

void proto_job(const job_t *job, char *body, int size)
{
    if (job->kind == JOB_FIND) find_address(job->id, job->text, body, size);
    else if (job->kind == JOB_FUEL) fuel_prices(job->id, job->text, body, size);
    else if (job->kind == JOB_WEATHER) weather(body, size);
    else if (job->kind == JOB_TRAFFIC) traffic(body, size);
    else if (job->kind == JOB_BLITZER) blitzer(body, size);
    else if (job->kind == JOB_MUSIC) music(body, size);
    else if (job->kind == JOB_LYRICS) lyrics(body, size);
    else if (job->kind == JOB_NEXT) upcoming(body, size);
}

/* ---------------------------------------------------------------- lines in */

static int split(char *line, char **f, int max)                    /* "TYPE,a,b" -> fields, %XX decoded */
{
    int n = 0, k;
    char *p = line;
    while (n < max) {
        char *c = strchr(p, ',');
        f[n++] = p;
        if (!c) break;
        *c = 0; p = c + 1;
    }
    for (k = 0; k < n; k++) {
        char *r = f[k], *w = f[k];
        while (*r) {
            if (r[0] == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
                char h[3] = { r[1], r[2], 0 };
                *w++ = (char)strtol(h, NULL, 16); r += 3;
            } else *w++ = *r++;
        }
        *w = 0;
    }
    return n;
}

static char fav[6][28], info[6][56];                               /* for the iPhone page */
const char *proto_fav(int k) { return k >= 0 && k < 6 ? fav[k] : ""; }
const char *proto_info(int k) { return k >= 0 && k < 6 ? info[k] : ""; }

int proto_key(const char *name, const char *arg)
{
    static const char *const known[] = { "play", "next", "prev", "stop", "voice", "map", "media", "home", "fav" };
    char b[160];
    int k;
    for (k = 0; k < 9 && strcmp(name, known[k]); k++) { }
    if (k == 9) return 0;
    snprintf(b, sizeof b, "KEY,%s", name);
    add_text(b, sizeof b, arg, 40);
    send_body(b);
    return 1;
}

void proto_connected(void)
{
    wire_start(0);
    memset(fav, 0, sizeof fav); memset(info, 0, sizeof info);
    wx_due = time_due = 1; wx_ms = now - 60000;
    rte_n = 0;                                                     /* the shell sends its route again */
    trf_due = now - trf_ms > 60000 || !trf_ms;                     /* a short break needs no new request */
    blz_due = now - blz_ms > 120000 || !blz_ms;
    if (!trf_due && !blz_due) trf_send();
    trk.title[0] = trk.artist[0] = trk.album[0] = 0;               /* the shell sends $TRACK again */
    memset((void *)have, 0, sizeof have); have_at = 0; next_due = next_off = 0;
    sp_song[0] = 0; sp_on_hold = 0; music_due = 0; music_ms = now - 12000;
    send_state();
}

void proto_line(char *line)
{
    char *f[26];
    int n;
    if (!msline_check(line)) return;
    n = split(line, f, 26);
    if (!strcmp(f[0], "PING")) send_state();
    else if (!strcmp(f[0], "HELLO")) {
        wire_start(n >= 3 && atof(f[2]) >= 0.55);
        gar_big = n >= 3 && atof(f[2]) >= 0.65;
        {   /* once for each break: why the ESP32 ended the last connection (the Garmin only sees "receive error") */
            static char told[64];
            const char *why = proto_last_drop();
            if (why[0] && strcmp(why, told)) { char b[96]; snprintf(b, sizeof b, "Letzte Trennung: %s", why); tell(b); snprintf(told, sizeof told, "%s", why); }
        }
        send_state();
    } else if (!strcmp(f[0], "PLAIN")) wire_start(0);              /* it cannot read the packed lines */
    else if (!strcmp(f[0], "HAVE")) { int k; for (k = 1; k < n; k++) have_add((unsigned)strtoul(f[k], NULL, 16)); }
    else if (!strcmp(f[0], "NEED") && n >= 2) {                    /* it was thrown out there: once more */
        int k = have_find((unsigned)strtoul(f[1], NULL, 16));
        if (k >= 0) { have[k] = 0; sp_song[0] = 0; if (trk.title[0]) music_due = 1; }
    }
    else if (!strcmp(f[0], "RESET")) proto_restart();
    else if (!strcmp(f[0], "PARK") && n >= 3) proto_park_store(atof(f[1]), atof(f[2]), n >= 4 ? f[3] : "");
    else if (!strcmp(f[0], "POS") && n >= 3) {
        pos_lat = atof(f[1]); pos_lon = atof(f[2]);
        if (n >= 4) pos_kmh = atoi(f[3]);
        if (n >= 5 && atoi(f[4]) >= 0) pos_course = atof(f[4]);
        have_pos = 1;
    } else if ((!strcmp(f[0], "FIND") || !strcmp(f[0], "FUEL")) && n >= 3) {
        job_t j;
        memset(&j, 0, sizeof j);
        j.kind = f[0][1] == 'I' ? JOB_FIND : JOB_FUEL;
        j.id = atoi(f[1]);
        strncpy(j.text, f[2], sizeof j.text - 1);
        if (!proto_queue(&j)) send_error(j.id, "ESP32 ist besch\xC3\xA4" "ftigt");
    } else if (!strcmp(f[0], "TRACK") && n >= 3) {
        if (strcmp(f[2], trk.title) || strcmp(f[1], trk.artist)) {
            if (strcmp(f[2], trk.title)) sp_song[0] = 0;
            snprintf(trk.artist, sizeof trk.artist, "%s", f[1]);
            snprintf(trk.title, sizeof trk.title, "%s", f[2]);
            snprintf(trk.album, sizeof trk.album, "%s", n >= 4 ? f[3] : "");
            trk_no++; trk_ms = now; music_tries = 0; next_due = 0; sp_tell = 0; music_wait = 0;
            music_due = trk.title[0] != 0;
        }
    } else if (!strcmp(f[0], "LYR") && n >= 5) {                   /* the karaoke page is open: words of this song, please */
        job_t j;
        snprintf(lyq.artist, sizeof lyq.artist, "%s", f[2]);
        snprintf(lyq.title, sizeof lyq.title, "%s", f[3]);
        lyq.len = atoi(f[4]); lyq.id = atoi(f[1]);
        memset(&j, 0, sizeof j);
        j.kind = JOB_LYRICS; j.id = lyq.id;
        if (!proto_queue(&j)) { char b[40]; snprintf(b, sizeof b, "LYR,%d,0,-1,0", lyq.id); send_body(b); }
    } else if (!strcmp(f[0], "MUS")) {                             /* the phone does not answer the Garmin: ask Spotify */
        if (proto_spotify(2)[0] && !music_due) { sp_tell = 1; music_tries = 2; music_wait = 0; music_due = 1; }
    } else if (!strcmp(f[0], "FAV")) {
        int k;
        for (k = 0; k < 6; k++) snprintf(fav[k], sizeof fav[k], "%s", k + 1 < n ? f[k + 1] : "");
    } else if (!strcmp(f[0], "INFO") && n >= 7) {
        int k;
        for (k = 0; k < 6; k++) snprintf(info[k], sizeof info[k], "%s", f[k + 1]);
    } else if (!strcmp(f[0], "RTE") && n >= 6) {
        static int got;
        int part = atoi(f[1]) - 1, parts = atoi(f[2]), k;
        if (part == 0) got = 0;
        for (k = 4; k + 1 < n && got < RTE_MAX; k += 2, got++) { rte_in[2 * got] = atof(f[k]); rte_in[2 * got + 1] = atof(f[k + 1]); }
        if (part + 1 == parts && got > 1) {
            rte_n = 0;
            memcpy(rte, rte_in, sizeof rte);
            rte_n = got;
            if (atoi(f[3])) trf_due = 1;                           /* a new route: what is on it? */
        }
    } else if (!strcmp(f[0], "DEST")) {
        if (n < 3) rte_n = 0;
        if (!proto_tt()[0] && !proto_blitzer()) send_body("TRF,0,0");
    }
}

/* the iPhone page sent a destination: a place (lat, lon, name) or a text the Garmin looks up in its map */
void proto_goto(double lat, double lon, const char *text)
{
    char b[160];
    if (lat != 0 || lon != 0) snprintf(b, sizeof b, "GOTO,%.6f,%.6f", lat, lon);
    else snprintf(b, sizeof b, "GOTO,,");
    add_text(b, sizeof b, text, 90);
    send_body(b);
}

void proto_tick(unsigned now_ms)
{
    static int told = -1;
    int wlan = 0, internet = 0;
    now = now_ms;
    proto_state(&wlan, &internet);
    if (2 * wlan + internet != told) { told = 2 * wlan + internet; send_state(); }      /* the Garmin shows every step at once */
    if ((time_due || now - time_ms > 600000) && proto_time()) {
        char b[32];
        snprintf(b, sizeof b, "TIME,%ld", proto_time());
        send_body(b);
        time_due = 0; time_ms = now;
    }
    if (wlan && have_pos && ((wx_due && now - wx_ms >= 60000) || now - wx_ms > 900000)) {
        job_t j;
        memset(&j, 0, sizeof j);
        j.kind = JOB_WEATHER;
        wx_due = 0; wx_ms = now;
        if (!proto_queue(&j)) wx_due = 1;
    }
    if (wlan && music_wanted()) {
        job_t j;
        memset(&j, 0, sizeof j);
        j.kind = JOB_MUSIC;
        music_due = 0; music_ms = now;                             /* before: the job may set it again */
        if (!proto_queue(&j)) music_due = 1;
    }
    if (wlan && next_due && !music_due && now - next_ms >= 1500) {
        job_t j;
        memset(&j, 0, sizeof j);
        j.kind = JOB_NEXT;
        if (proto_queue(&j)) next_due = 0;
    }
    if (wlan && trf_wanted()) {
        job_t j;
        memset(&j, 0, sizeof j);
        j.kind = JOB_TRAFFIC;
        if (proto_queue(&j)) { trf_due = 0; trf_ms = now; }
    }
    if (wlan && blz_wanted()) {
        job_t j;
        memset(&j, 0, sizeof j);
        j.kind = JOB_BLITZER;
        if (proto_queue(&j)) { blz_due = 0; blz_ms = now; }
    }
}
