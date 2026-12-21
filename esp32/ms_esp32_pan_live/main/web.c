/* web - see web.h. Only reachable from devices on the iPhone hotspot (the ESP32 is a client there).
 * GET /            the page: music, route, destination, favourites, screens, the parking place
 * GET /ziel?q=...  or ?lat=..&lon=..&name=..  the Garmin looks the text up in its own map, or goes there
 * GET /taste?t=play|next|prev|stop|voice|map|media|home|fav[&n=name]   remote control ($KEY)
 * GET /park        straight to the parking place in Apple Maps */
#include "web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "net.h"
#include "proto.h"

#define TAG "MS"

static const char head[] =
    "<!DOCTYPE html><html lang=de><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<meta name=apple-mobile-web-app-capable content=yes><title>Navi</title><style>body{font:17px -apple-system,sans-serif;background:#111;color:#eee;margin:0;padding:20px}"
    "h1{font-size:24px;margin:0 0 14px}h2{font-size:16px;margin:0 0 8px;color:#aaa;font-weight:500}"
    "input,button,a.b{display:block;width:100%;box-sizing:border-box;font-size:18px;padding:14px;border-radius:12px;border:0;margin:10px 0}"
    "input{background:#333;color:#eee}button,a.b{background:#3ad0c8;color:#012;text-align:center;text-decoration:none;font-weight:600}"
    ".r{display:flex;gap:10px}.r a.b{flex:1;background:#30353d;color:#eee;padding:16px 4px;margin:5px 0}.r a.p{background:#3ad0c8;color:#012}a.x{background:#5a2626;color:#fff}"
    "p{color:#aaa}b.t{font-size:20px}.k{background:#1c1f24;padding:14px;border-radius:14px;margin:0 0 14px}</style></head><body><h1>Navi</h1>";

/* %XX and + in a query value */
static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && s[1] && s[2]) { char h[3] = { s[1], s[2], 0 }; *o++ = (char)strtol(h, NULL, 16); s += 2; }
        else *o++ = *s;
    }
    *o = 0;
}

/* text without < > & " for the page */
static void html_safe(char *out, int size, const char *in)
{
    int n = 0;
    for (; *in && n < size - 1; in++) out[n++] = strchr("<>&\"'", *in) ? ' ' : *in;
    out[n] = 0;
}

/* in pieces: the whole page never lies in memory at once */
static void put(httpd_req_t *r, const char *text) { if (text[0]) httpd_resp_sendstr_chunk(r, text); }
static void put_safe(httpd_req_t *r, const char *text) { char b[160]; html_safe(b, sizeof b, text); put(r, b); }

static void url_encode(char *out, int size, const char *in)
{
    int n = 0;
    for (; *in && n < size - 4; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) out[n++] = (char)c;
        else n += snprintf(out + n, size - n, "%%%02X", c);
    }
    out[n] = 0;
}

static esp_err_t page(httpd_req_t *r, const char *note)
{
    char b[260], park[12] = "";
    const char *p = net_park();
    double lat = 0, lon = 0;
    int k, up = net_garmin_up();
    if (p[0]) sscanf(p, "%lf %lf %8s", &lat, &lon, park);
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    put(r, head);
    if (note) { put(r, "<div class=k>"); put_safe(r, note); put(r, "</div>"); }
    if (!up) put(r, "<div class=k>Das Navi ist gerade nicht verbunden.<a class=b href='/'>Neu laden</a></div>");
    else {
        put(r, "<div class=k><h2>Musik</h2><b class=t>");
        put_safe(r, proto_info(4)[0] ? proto_info(4) : "Kein Titel");
        put(r, "</b><div class=r><a class=b href='/taste?t=prev'>Zur\xC3\xBC" "ck</a><a class='b p' href='/taste?t=play'>");
        put(r, proto_info(3)[0] == '1' ? "Pause" : "Play");
        put(r, "</a><a class=b href='/taste?t=next'>Weiter</a></div></div>");
        if (proto_info(0)[0]) {
            put(r, "<div class=k><h2>Route l\xC3\xA4uft</h2><b class=t>"); put_safe(r, proto_info(0));
            put(r, "</b><p>Noch "); put_safe(r, proto_info(2)); put(r, " km, Ankunft "); put_safe(r, proto_info(1));
            put(r, "</p><a class='b x' href='/taste?t=stop'>Route beenden</a></div>");
        }
    }
    put(r, "<div class=k><h2>Ziel ans Navi</h2><form action=/ziel><input name=q placeholder='Adresse oder Ort' autocomplete=off>"
           "<button>Los</button></form>");
    if (up) for (k = 0; k < 6 && proto_fav(k)[0]; k++) {
        char name[90];
        url_encode(name, sizeof name, proto_fav(k));
        snprintf(b, sizeof b, "%s<a class=b href='/taste?t=fav&n=%s'>", k % 2 ? "" : "<div class=r>", name);
        put(r, b); put_safe(r, proto_fav(k)); put(r, k % 2 || k == 5 || !proto_fav(k + 1)[0] ? "</a></div>" : "</a>");
    }
    put(r, "</div>");
    if (up) {
        put(r, "<div class=k><h2>Bildschirm am Navi</h2><div class=r><a class=b href='/taste?t=home'>Start</a><a class=b href='/taste?t=map'>Karte</a>"
               "<a class=b href='/taste?t=media'>Musik</a></div><div class=r><a class=b href='/taste?t=voice'>");
        put(r, proto_info(5)[0] == '0' ? "Ansagen einschalten" : "Ansagen ausschalten");
        put(r, "</a></div></div>");
    }
    if (lat != 0 || lon != 0) {
        snprintf(b, sizeof b, "<div class=k><h2>Zuletzt geparkt um %s</h2>"
                 "<a class=b href='https://maps.apple.com/?ll=%.6f,%.6f&q=Auto'>In Karten zeigen</a></div>", park, lat, lon);
        put(r, b);
    }
    put(r, "</body></html>");
    return httpd_resp_send_chunk(r, NULL, 0);
}

/* after an action back to the start page: loading the page again must not press the button again */
static esp_err_t back(httpd_req_t *r, const char *where)
{
    httpd_resp_set_status(r, "303 See Other");
    httpd_resp_set_hdr(r, "Location", where);
    return httpd_resp_send(r, NULL, 0);
}

static esp_err_t on_root(httpd_req_t *r)
{
    char q[16];
    if (httpd_req_get_url_query_str(r, q, sizeof q) != ESP_OK) return page(r, NULL);
    return page(r, !strcmp(q, "ok") ? "Geschickt. Das Navi sucht das Ziel und startet die Route." : !strcmp(q, "weg") ? "Das Navi ist gerade nicht verbunden." : NULL);
}

static esp_err_t on_key(httpd_req_t *r)
{
    char q[160], t[12] = "", n[90] = "";
    if (httpd_req_get_url_query_str(r, q, sizeof q) != ESP_OK || httpd_query_key_value(q, "t", t, sizeof t) != ESP_OK) return back(r, "/");
    if (httpd_query_key_value(q, "n", n, sizeof n) == ESP_OK) url_decode(n);
    if (!net_garmin_up()) return back(r, "/?weg");
    if (!proto_key(t, n)) return back(r, "/");
    vTaskDelay(pdMS_TO_TICKS(900));                  /* the Garmin reports its new state meanwhile */
    return back(r, !strcmp(t, "fav") ? "/?ok" : "/");
}

static esp_err_t on_ziel(httpd_req_t *r)
{
    char q[300], v[200], name[100];
    double lat = 0, lon = 0;
    name[0] = 0;
    if (httpd_req_get_url_query_str(r, q, sizeof q) != ESP_OK) return page(r, "Kein Ziel angegeben.");
    if (httpd_query_key_value(q, "lat", v, sizeof v) == ESP_OK) { url_decode(v); lat = atof(v); }
    if (httpd_query_key_value(q, "lon", v, sizeof v) == ESP_OK) { url_decode(v); lon = atof(v); }
    if (httpd_query_key_value(q, "name", v, sizeof v) == ESP_OK || httpd_query_key_value(q, "q", v, sizeof v) == ESP_OK) {
        url_decode(v);
        snprintf(name, sizeof name, "%s", v);
    }
    if (lat < -90 || lat > 90 || lon < -180 || lon > 180) lat = lon = 0;
    if (!name[0] && lat == 0 && lon == 0) return page(r, "Kein Ziel angegeben.");
    if (!net_garmin_up()) return back(r, "/?weg");
    proto_goto(lat, lon, name[0] ? name : "Ziel vom iPhone");
    ESP_LOGI(TAG, "web: destination sent to the Garmin");
    return back(r, "/?ok");
}

static esp_err_t on_park(httpd_req_t *r)
{
    const char *p = net_park();
    double lat = 0, lon = 0;
    char url[96];
    if (p[0]) sscanf(p, "%lf %lf", &lat, &lon);
    if (lat == 0 && lon == 0) return page(r, "Noch kein Parkplatz gemerkt.");
    snprintf(url, sizeof url, "https://maps.apple.com/?ll=%.6f,%.6f&q=Auto", lat, lon);
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", url);
    return httpd_resp_send(r, NULL, 0);
}

void web_start(void)
{
    httpd_handle_t h = NULL;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    static const httpd_uri_t u[] = {
        { .uri = "/", .method = HTTP_GET, .handler = on_root },
        { .uri = "/ziel", .method = HTTP_GET, .handler = on_ziel },
        { .uri = "/taste", .method = HTTP_GET, .handler = on_key },
        { .uri = "/park", .method = HTTP_GET, .handler = on_park },
    };
    int k;
    c.stack_size = 6144;
    c.max_open_sockets = 2;                 /* lwIP has 14 sockets: the Garmin link and radio need theirs */
    c.lru_purge_enable = true;
    if (httpd_start(&h, &c) != ESP_OK) { ESP_LOGW(TAG, "web: not started"); return; }
    ESP_LOGI(TAG, "web: page ready");
    for (k = 0; k < 4; k++) httpd_register_uri_handler(h, &u[k]);
}
