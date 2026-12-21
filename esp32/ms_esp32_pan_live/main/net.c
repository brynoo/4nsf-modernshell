/* net - see net.h. Settings live in the NVS namespace "ms", the same one ms_esp32_live uses, so
 * hotspot and keys entered there stay valid. Serial monitor (115200): ssid=... pass=... tk=... tt=... show
 * spotify_id=... spotify_secret=... spotify_refresh=... (from esp32/spotify_login.py) */
#include "net.h"
#include "navidns.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "driver/gpio.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"

#include "msline.h"
#include "proto.h"
#include "web.h"
#include "radio.h"

#define TAG      "MS"
#define PORT     8097
#define CLIENTS  3                       /* the shell, its test page, one spare */
#define LED      GPIO_NUM_2

static char cfg_ssid[33], cfg_pass[65], cfg_tk[64], cfg_tt[64], cfg_sp[3][400];
static volatile bool wlan_up, internet, garmin_up;
static bool link_sleep = true;
static int tt_month, tt_day, blitzer_on = 0;   /* blitzer.de: off unless switched on with bl=1 */
static QueueHandle_t jobs;
static SemaphoreHandle_t send_lock;
static int live = -1;                    /* socket of the Garmin that speaks $ lines */
static unsigned lines_in, lines_out;
static int64_t flick_until;

static unsigned ms(void) { return (unsigned)(esp_timer_get_time() / 1000); }

static char last_drop[64];                       /* told to the Garmin on the next connection: its debug.txt has it then */
static unsigned live_since;
const char *proto_last_drop(void) { return last_drop; }

/* ---------------------------------------------------------------- settings */

static void load(nvs_handle_t h, const char *key, char *out, size_t size)
{
    if (nvs_get_str(h, key, out, &size) != ESP_OK) out[0] = 0;
}

static const char *const sp_key[3] = { "sp_id", "sp_secret", "sp_refresh" };

static void load_config(void)
{
    nvs_handle_t h;
    if (nvs_open("ms", NVS_READONLY, &h) != ESP_OK) return;
    load(h, "ssid", cfg_ssid, sizeof cfg_ssid);
    load(h, "pass", cfg_pass, sizeof cfg_pass);
    load(h, "tk", cfg_tk, sizeof cfg_tk);
    load(h, "tt", cfg_tt, sizeof cfg_tt);
    { char b[4]; load(h, "bl", b, sizeof b); blitzer_on = b[0] == '1'; }
    { char b[4]; load(h, "sleep", b, sizeof b); link_sleep = b[0] != '0'; }
    for (int k = 0; k < 3; k++) load(h, sp_key[k], cfg_sp[k], sizeof cfg_sp[k]);
    nvs_close(h);
}

static bool store(const char *key, const char *value)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open("ms", NVS_READWRITE, &h);
    if (e != ESP_OK) return false;
    e = nvs_set_str(h, key, value);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}

static void show(void)
{
    int status, bytes, found, blz, blz_n;
    proto_traffic_info(&status, &bytes, &found, &blz, &blz_n);
    printf("[status] WLAN=%s (Hotspot %s) Internet=%d Garmin=%d rein=%u raus=%u Speicher=%u kleinster=%u Block=%u Tankerkoenig=%s TomTom=%s (HTTP %d, %d Bytes, %d Meldungen, heute %d, Monat %d) blitzer.de=%s (HTTP %d, %d Meldungen) Spotify=%s\n",
           wlan_up ? "verbunden" : "nein", cfg_ssid[0] ? "eingestellt" : "fehlt", internet, garmin_up, lines_in, lines_out,
           (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size(),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), cfg_tk[0] ? "gesetzt" : "fehlt",
           cfg_tt[0] ? "gesetzt" : "fehlt", status, bytes, found, tt_day, tt_month, blitzer_on ? "an" : "aus", blz, blz_n,
           cfg_sp[0][0] && cfg_sp[1][0] && cfg_sp[2][0] ? "gesetzt" : "fehlt");
}

/* ---------------------------------------------------------------- WLAN */

static unsigned wlan_next, wlan_tries, wlan_linked;   /* linked: since when, waiting for an address */

static void on_wlan(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        wlan_up = internet = true;       /* internet: until a request says otherwise */
        wlan_tries = wlan_linked = 0;
        ESP_LOGI(TAG, "WLAN verbunden");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        wlan_linked = ms() | 1;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wlan_linked = 0;
        if (wlan_up || wlan_tries <= 1)
            ESP_LOGW(TAG, "WLAN getrennt (Grund %d)", ((wifi_event_sta_disconnected_t *)data)->reason);
        wlan_up = internet = false;
    }
}

static void wlan_config(void)
{
    wifi_config_t c = { 0 };
    memcpy(c.sta.ssid, cfg_ssid, strlen(cfg_ssid));
    memcpy(c.sta.password, cfg_pass, strnlen(cfg_pass, sizeof c.sta.password));
    c.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;                   /* newer iPhones offer WPA2 and WPA3 */
    esp_wifi_set_config(WIFI_IF_STA, &c);
    wlan_next = ms();
    wlan_tries = 0;
}

static void wlan_start(void)
{
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    esp_netif_create_default_wifi_sta();
    init.nvs_enable = 0;
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wlan, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wlan, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wlan_config();
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);  /* required next to Bluetooth: they share the antenna */
    esp_wifi_set_max_tx_power(56);       /* 14 dBm instead of 20: the iPhone is a metre away, and weak car sockets brown out on the peaks */
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp);
}

/* searching for the hotspot takes air time from Bluetooth: 5 s, 10 s, then every 30 s */
static void wlan_tick(void)
{
    if (wlan_up || !cfg_ssid[0] || (int)(ms() - wlan_next) < 0) return;
    if (wlan_linked) {                   /* in the hotspot, the address is still on its way */
        if (ms() - wlan_linked < 20000) return;
        wlan_linked = 0;
        esp_wifi_disconnect();
    }
    esp_wifi_connect();
    wlan_tries++;
    wlan_next = ms() + (wlan_tries < 3 ? 5000 * wlan_tries : 30000);
}

/* ---------------------------------------------------------------- proto.h: what it needs */

void proto_lock(int on) { if (on) xSemaphoreTakeRecursive(send_lock, portMAX_DELAY); else xSemaphoreGiveRecursive(send_lock); }

void proto_send(const char *line, int length)
{
    xSemaphoreTakeRecursive(send_lock, portMAX_DELAY);
    if (live >= 0) {
        int sent = send(live, line, length, 0);
        if (sent == length) { lines_out++; flick_until = esp_timer_get_time() + 150000; }
        else {                           /* half a line is worse than a new connection */
            snprintf(last_drop, sizeof last_drop, "Senden: %d von %d Bytes, errno %d, Speicher %u", sent, length, errno, (unsigned)esp_get_free_heap_size());
            ESP_LOGW(TAG, "%s", last_drop);
            shutdown(live, SHUT_RDWR);
        }
    }
    xSemaphoreGiveRecursive(send_lock);
}

int proto_http(const char *url, char *body, int size) { return proto_http_auth(url, NULL, NULL, body, size); }

/* Spotify is asked for every song: these two keep their session, the next handshake is then much shorter */
static struct { const char *host; esp_http_client_handle_t h; } kept[2] = { { "https://api.spotify.com/", NULL }, { "https://i.scdn.co/", NULL } };

static esp_http_client_handle_t http_begin(const char *url, int *slot)
{
    esp_http_client_config_t c = {
        .url = url, .timeout_ms = 8000, .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 1024, .buffer_size_tx = 2048, .user_agent = "Mozilla/5.0 (compatible)",
    };
    for (*slot = 1; *slot >= 0; --*slot) if (!strncmp(url, kept[*slot].host, strlen(kept[*slot].host))) break;
    if (*slot < 0) return esp_http_client_init(&c);
    if (kept[*slot].h) { esp_http_client_set_url(kept[*slot].h, url); return kept[*slot].h; }
    c.save_client_session = true;
    return kept[*slot].h = esp_http_client_init(&c);
}

static void http_end(esp_http_client_handle_t h, int slot, bool ok)
{
    if (slot >= 0 && ok) { esp_http_client_close(h); return; }
    if (slot >= 0) kept[slot].h = NULL;                      /* after a failure: start afresh */
    esp_http_client_cleanup(h);
}

int proto_http_auth(const char *url, const char *auth, const char *form, char *body, int size)
{
    int code = -1, n = 0, slot;
    unsigned t0 = ms();
    esp_http_client_handle_t h;
    body[0] = 0;
    if (!wlan_up || !(h = http_begin(url, &slot))) return -1;
    if (auth) esp_http_client_set_header(h, "Authorization", auth);
    if (form) {
        esp_http_client_set_method(h, HTTP_METHOD_POST);
        esp_http_client_set_header(h, "Content-Type", "application/x-www-form-urlencoded");
    }
    if (esp_http_client_open(h, form ? strlen(form) : 0) == ESP_OK
        && (!form || esp_http_client_write(h, form, strlen(form)) == (int)strlen(form)) && esp_http_client_fetch_headers(h) >= 0) {
        n = esp_http_client_read_response(h, body, size - 1);
        code = esp_http_client_get_status_code(h);
        if (n < 0) { n = 0; code = -1; }
        body[n] = 0;
    }
    http_end(h, slot, code > 0);
    internet = code > 0;
    ESP_LOGI(TAG, "Abruf: HTTP %d, %d Bytes in %u ms, frei %u", code, n, ms() - t0, (unsigned)esp_get_free_heap_size());
    return code;
}

int proto_stream(const char *url, const char *auth, int (*part)(void *arg, const char *data, int n, int size), void *arg, int limit)
{
    static char piece[1024];
    int code = -1, n, total = 0, size, slot;
    unsigned t0 = ms();
    esp_http_client_handle_t h;
    if (!wlan_up || !(h = http_begin(url, &slot))) return -1;
    if (auth) esp_http_client_set_header(h, "Authorization", auth);
    if (esp_http_client_open(h, 0) == ESP_OK && esp_http_client_fetch_headers(h) >= 0) {
        code = esp_http_client_get_status_code(h);
        size = esp_http_client_is_chunked_response(h) ? -1 : (int)esp_http_client_get_content_length(h);
        while (code == 200 && total < limit) {
            n = esp_http_client_read(h, piece, sizeof piece);
            if (n < 0) { code = -1; break; }                 /* cut off: not a complete answer */
            if (!n) { if (!esp_http_client_is_complete_data_received(h)) code = -1; break; }
            total += n;
            if (!part(arg, piece, n, size)) break;
        }
    }
    http_end(h, slot, code > 0);
    internet = code > 0;
    ESP_LOGI(TAG, "Abruf: HTTP %d, %d Bytes in %u ms, frei %u", code, total, ms() - t0, (unsigned)esp_get_free_heap_size());
    return code;
}

static esp_http_client_handle_t pulling;
static bool pull_end;                                        /* the answer ended while being read */
int proto_read(unsigned char *buf, int n)
{
    int done = 0, k;
    while (pulling && done < n && (k = esp_http_client_read(pulling, (char *)buf + done, n - done)) > 0) done += k;
    if (done < n) pull_end = true;
    return done;
}

int proto_pull(const char *url, void (*use)(void *arg), void *arg)
{
    int code = -1, slot;
    esp_http_client_handle_t h;
    if (!wlan_up || !(h = http_begin(url, &slot))) return -1;
    if (esp_http_client_open(h, 0) == ESP_OK && esp_http_client_fetch_headers(h) >= 0) {
        code = esp_http_client_get_status_code(h);
        if (code == 200) {
            pulling = h; pull_end = false;
            use(arg);
            pulling = NULL;
            if (pull_end && !esp_http_client_is_complete_data_received(h)) code = -1;      /* cut off: worth another try */
        }
    }
    http_end(h, slot, code > 0);
    internet = code > 0;
    return code;
}

/* TomTom gives 2500 free requests a month. At most 120 a day and 2300 a month, counted in the flash. Without the time of
 * day (no NTP yet) the old count goes on. */
int proto_quota(void)
{
    time_t t = proto_time();
    struct tm d = { 0 };
    char text[40];
    int mon = 0, day = 0, nm = 0, nd = 0;
    nvs_handle_t h;
    if (nvs_open("ms", NVS_READONLY, &h) == ESP_OK) { load(h, "ttcount", text, sizeof text); nvs_close(h); sscanf(text, "%d %d %d %d", &mon, &nm, &day, &nd); }
    if (t) {
        gmtime_r(&t, &d);
        if (d.tm_mon + 1 != mon) { mon = d.tm_mon + 1; nm = 0; }
        if (d.tm_yday + 1 != day) { day = d.tm_yday + 1; nd = 0; }
    }
    tt_month = nm; tt_day = nd;
    if (nm >= 2300 || nd >= 120) { ESP_LOGW(TAG, "TomTom: Pause, %d heute, %d im Monat", nd, nm); return 0; }
    tt_month++; tt_day++;
    snprintf(text, sizeof text, "%d %d %d %d", mon, nm + 1, day, nd + 1);
    store("ttcount", text);
    return 1;
}

int proto_queue(const job_t *job) { return xQueueSend(jobs, job, 0) == pdTRUE; }
void proto_state(int *w, int *i) { *w = wlan_up; *i = wlan_up && internet; }

int proto_rssi(void)
{
    wifi_ap_record_t ap;
    return wlan_up && esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

/* why it started: brownout (too little current from the car socket) is the one that matters */
const char *proto_reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "Strom-an";
    case ESP_RST_BROWNOUT: return "Spannung";
    case ESP_RST_PANIC: return "Absturz";
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return "Watchdog";
    case ESP_RST_SW: return "Neustart";
    case ESP_RST_EXT: return "Reset-Pin";
    case ESP_RST_DEEPSLEEP: return "Schlaf";
    default: return "unbekannt";
    }
}

const char *proto_ip(void)
{
    static char ip[20];
    esp_netif_ip_info_t info;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    ip[0] = 0;
    if (wlan_up && sta && esp_netif_get_ip_info(sta, &info) == ESP_OK && info.ip.addr)
        snprintf(ip, sizeof ip, IPSTR, IP2STR(&info.ip));
    return ip;
}

/* the last parking place, for the iPhone page (kept over a restart) */
static char park_text[48];
void proto_park_store(double lat, double lon, const char *hhmm)
{
    if (lat < -90 || lat > 90 || lon < -180 || lon > 180 || (lat == 0 && lon == 0)) return;
    snprintf(park_text, sizeof park_text, "%.6f %.6f %.5s", lat, lon, hhmm ? hhmm : "");
    store("park", park_text);
    proto_log("park: kept");
}
const char *net_park(void)
{
    if (!park_text[0]) {
        nvs_handle_t h;
        if (nvs_open("ms", NVS_READONLY, &h) == ESP_OK) { load(h, "park", park_text, sizeof park_text); nvs_close(h); }
    }
    return park_text;
}

void proto_restart(void)
{
    proto_log("restart: asked for by the Garmin");
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}
long proto_time(void) { time_t t = time(NULL); return t > 1700000000 ? (long)t : 0; }
const char *proto_tk(void) { return cfg_tk; }
const char *proto_tt(void) { return cfg_tt; }
int proto_blitzer(void) { return blitzer_on; }
unsigned proto_ms(void) { return ms(); }
void proto_memory(int *left, int *block) { *left = (int)esp_get_free_heap_size(); *block = (int)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT); }
const char *proto_spotify(int which) { return cfg_sp[which]; }
void proto_log(const char *text) { ESP_LOGI(TAG, "%s", text); }
void proto_spotify_token(const char *refresh)
{
    if (strlen(refresh) < sizeof cfg_sp[2] && store("sp_refresh", refresh)) strcpy(cfg_sp[2], refresh);
}

/* ---------------------------------------------------------------- tasks */

static void service_task(void *arg)
{
    static char body[PROTO_BODY];
    job_t j;
    unsigned last = 0;
    for (;;) {
        if (xQueueReceive(jobs, &j, pdMS_TO_TICKS(500)) == pdTRUE) proto_job(&j, body, sizeof body);
        wlan_tick();
        if (ms() - last > 30000) { last = ms(); show(); }
    }
}

typedef struct { int fd; bool live; msline_rx_t rx; char ping[8]; int ping_len; } client_t;

static void drop(client_t *c, const char *why)
{
    xSemaphoreTakeRecursive(send_lock, portMAX_DELAY);
    if (c->fd == live) {
        live = -1; garmin_up = false; ESP_LOGW(TAG, "Garmin getrennt (%s)", why);
        snprintf(last_drop, sizeof last_drop, "%s nach %u s, Speicher %u", why, (unsigned)(ms() - live_since) / 1000, (unsigned)esp_get_free_heap_size());
    }
    close(c->fd);
    xSemaphoreGiveRecursive(send_lock);
    c->fd = -1;
}

static void feed(client_t *c, const char *data, int n)
{
    char line[MSLINE_MAX + 8];
    for (int k = 0; k < n; k++) {
        char ch = data[k];
        if (!c->live) {                  /* the shell's test page sends PING without $ */
            if (c->ping_len < (int)sizeof c->ping - 1) c->ping[c->ping_len++] = ch;
            if (c->ping_len == 5 && !memcmp(c->ping, "PING\n", 5)) {
                send(c->fd, "MSPAN-OK\n", 9, 0);
                c->ping_len = 0;
                ESP_LOGI(TAG, "PAN-Test beantwortet");
                continue;
            }
        }
        if (!msline_rx(&c->rx, ch, line, sizeof line)) continue;
        if (!c->live) {
            c->live = true;
            xSemaphoreTakeRecursive(send_lock, portMAX_DELAY);
            if (live >= 0) { shutdown(live, SHUT_RDWR); snprintf(last_drop, sizeof last_drop, "neue Verbindung statt der alten"); }   /* an old one the Garmin gave up */
            live = c->fd; live_since = ms();
            garmin_up = true;
            xSemaphoreGiveRecursive(send_lock);
            ESP_LOGI(TAG, "Garmin verbunden, Datenkanal steht");
            proto_connected();
        }
        if (c->fd != live) continue;
        lines_in++;
        flick_until = esp_timer_get_time() + 150000;
        proto_line(line);
    }
}

/* ---------------------------------------------------------------- "navi.local" for Safari (navidns.h) */

static int nd_fd = -1, nd_left;
static uint32_t nd_ip;                   /* host order; 0 = no address in the hotspot */
static unsigned nd_at;

static void nd_send(const unsigned char *b, int n, const struct sockaddr_in *to)
{
    struct sockaddr_in all = { .sin_family = AF_INET, .sin_port = htons(ND_PORT), .sin_addr.s_addr = htonl(ND_GROUP) };
    sendto(nd_fd, b, n, 0, (const struct sockaddr *)(to ? to : &all), sizeof all);
}

static void nd_tick(void)                /* from the link task: follows the hotspot address */
{
    esp_netif_ip_info_t info;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    uint32_t ip = wlan_up && sta && esp_netif_get_ip_info(sta, &info) == ESP_OK ? ntohl(info.ip.addr) : 0;
    if (ip != nd_ip) {
        if (nd_fd >= 0) close(nd_fd);
        nd_fd = -1; nd_ip = ip;
        if (ip) {
            struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(ND_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
            struct ip_mreq m = { .imr_multiaddr.s_addr = htonl(ND_GROUP), .imr_interface.s_addr = htonl(ip) };
            struct in_addr out = { .s_addr = htonl(ip) };
            unsigned char ttl = 255;
            int yes = 1;
            nd_fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (nd_fd >= 0) setsockopt(nd_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
            if (nd_fd < 0 || bind(nd_fd, (struct sockaddr *)&a, sizeof a) < 0 || setsockopt(nd_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) < 0) {
                ESP_LOGW(TAG, "navi.local geht nicht: errno %d", errno);
                if (nd_fd >= 0) close(nd_fd);
                nd_fd = -1;                  /* the next address tries again */
                return;
            }
            setsockopt(nd_fd, IPPROTO_IP, IP_MULTICAST_IF, &out, sizeof out);     /* the hotspot, not the Garmin's Bluetooth */
            setsockopt(nd_fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
            nd_left = 2; nd_at = ms();
            ESP_LOGI(TAG, "iPhone-Seite: http://navi.local (" IPSTR ")", IP2STR(&info.ip));
        }
    }
    if (nd_fd >= 0 && nd_left && (int)(ms() - nd_at) >= 0) {
        unsigned char b[ND_MAX];
        nd_send(b, nd_announce(nd_ip, b), NULL);
        nd_left--; nd_at = ms() + 1000;
    }
}

static void nd_read(void)
{
    static unsigned char q[512];
    unsigned char b[ND_MAX];
    struct sockaddr_in from;
    socklen_t len = sizeof from;
    int n = recvfrom(nd_fd, q, sizeof q, 0, (struct sockaddr *)&from, &len), m, unicast, legacy;
    if (n <= 0) return;
    legacy = ntohs(from.sin_port) != ND_PORT;
    m = nd_answer(q, n, nd_ip, legacy, b, &unicast);
    if (m) nd_send(b, m, legacy || unicast ? &from : NULL);
}

static void link_task(void *arg)
{
    static client_t cl[CLIENTS];
    static unsigned seen[CLIENTS];
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    int server = -1, yes = 1;
    unsigned last = 0;
    for (int k = 0; k < CLIENTS; k++) cl[k].fd = -1;
    server = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    if (server < 0 || bind(server, (struct sockaddr *)&a, sizeof a) < 0 || listen(server, 2) < 0) {
        ESP_LOGE(TAG, "Server startet nicht: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Server wartet auf Port %d", PORT);
    for (;;) {
        struct timeval tv = { .tv_usec = 200000 };
        fd_set rd;
        int top = server;
        FD_ZERO(&rd); FD_SET(server, &rd);
        for (int k = 0; k < CLIENTS; k++) if (cl[k].fd >= 0) { FD_SET(cl[k].fd, &rd); if (cl[k].fd > top) top = cl[k].fd; }
        nd_tick();
        if (nd_fd >= 0) { FD_SET(nd_fd, &rd); if (nd_fd > top) top = nd_fd; }
        if (select(top + 1, &rd, NULL, NULL, &tv) > 0) {
            if (nd_fd >= 0 && FD_ISSET(nd_fd, &rd)) nd_read();
            if (FD_ISSET(server, &rd)) {
                struct sockaddr_in from;
                socklen_t len = sizeof from;
                int fd = accept(server, (struct sockaddr *)&from, &len), k = 0;
                while (k < CLIENTS && cl[k].fd >= 0) k++;
                /* only the Bluetooth side may talk to us, not other devices in the hotspot */
                if (fd >= 0 && (k == CLIENTS || (ntohl(from.sin_addr.s_addr) & 0xFFFFFF00) != 0xC0A86400)) close(fd);
                else if (fd >= 0) {
                    struct timeval st = { .tv_sec = 20 };       /* 3 KB may wait in front of it, at 1 KB/s */
                    memset(&cl[k], 0, sizeof cl[k]);
                    cl[k].fd = fd; seen[k] = ms();
                    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &st, sizeof st);
                    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
                    continue;            /* rd belongs to the old sockets */
                }
            }
            for (int k = 0; k < CLIENTS; k++) if (cl[k].fd >= 0 && FD_ISSET(cl[k].fd, &rd)) {
                static char buf[512];
                int n = recv(cl[k].fd, buf, sizeof buf, 0);
                if (n <= 0) { drop(&cl[k], n ? "Fehler" : "beendet"); continue; }
                seen[k] = ms();
                feed(&cl[k], buf, n);
            }
        }
        for (int k = 0; k < CLIENTS; k++)    /* the shell pings every 5 s, with music every 15 */
            if (cl[k].fd >= 0 && ms() - seen[k] > 60000) drop(&cl[k], "60 s still");
        if (garmin_up && ms() - last >= 200) { last = ms(); proto_tick(last); }
    }
}

static void console_task(void *arg)
{
    static char in[480];
    int n = 0;
    for (;;) {
        int c = getchar();
        char *eq;
        if (c == EOF) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        if (c != '\n' && c != '\r') { if (n < (int)sizeof in - 1) in[n++] = (char)c; continue; }
        in[n] = 0; n = 0;
        if (!in[0]) continue;
        if (!strcmp(in, "show")) { show(); continue; }
        if (!strcmp(in, "test")) { job_t j = { .kind = JOB_MUSIC }; proto_queue(&j); continue; }       /* ask Spotify now */
        if (!strcmp(in, "sleep=0") || !strcmp(in, "sleep=1")) { store("sleep", in + 6); printf("Bluetooth schlaeft %s, ab dem Neustart\n", in[6] == '1' ? "in Pausen" : "nie"); continue; }
        if (!strcmp(in, "bl=0") || !strcmp(in, "bl=1")) { blitzer_on = in[3] == '1'; store("bl", in + 3); printf("blitzer.de %s\n", blitzer_on ? "an" : "aus"); continue; }
        eq = strchr(in, '=');
        if (eq) {
            char *value = eq + 1, *to = NULL;
            const char *key = in;
            size_t size = 0;
            *eq = 0;
            if (!strcmp(in, "ssid")) { to = cfg_ssid; size = sizeof cfg_ssid; }
            else if (!strcmp(in, "pass")) { to = cfg_pass; size = sizeof cfg_pass; }
            else if (!strcmp(in, "tk")) { to = cfg_tk; size = sizeof cfg_tk; }
            else if (!strcmp(in, "tt")) { to = cfg_tt; size = sizeof cfg_tt; }
            else if (!strcmp(in, "spotify_id")) { to = cfg_sp[0]; size = 100; key = sp_key[0]; }
            else if (!strcmp(in, "spotify_secret")) { to = cfg_sp[1]; size = 100; key = sp_key[1]; }
            else if (!strcmp(in, "spotify_refresh")) { to = cfg_sp[2]; size = sizeof cfg_sp[2]; key = sp_key[2]; }
            if (to && strlen(value) < size && store(key, value)) {
                strcpy(to, value);
                printf("gespeichert: %s\n", in);
                if (to == cfg_tt) proto_traffic_key();
                if (to == cfg_ssid || to == cfg_pass) { esp_wifi_disconnect(); wlan_config(); }
                continue;
            }
        }
        printf("? Befehle: ssid=NAME  pass=PASSWORT  tk=TANKERKOENIG  tt=TOMTOM  spotify_id=  spotify_secret=  spotify_refresh=  bl=0/1 (blitzer.de)  sleep=0/1 (Bluetooth-Sparmodus)  test  show\n");
    }
}

bool net_garmin_up(void) { return garmin_up; }
bool net_link_sleep(void) { return link_sleep; }

/* radio.c: what it needs */
bool radio_internet(void) { return wlan_up; }
bool radio_peer_ok(unsigned addr) { return (addr & 0xFFFFFF00) == 0xC0A86400; }      /* only the Bluetooth side */
void radio_log(const char *text, int value) { ESP_LOGI(TAG, "%s %d (frei %u)", text, value, (unsigned)esp_get_free_heap_size()); }
void radio_rate(int kbs, int wait_internet_ms, int wait_garmin_ms)
{
    ESP_LOGI(TAG, "Radio: %d KB/s, in 20 s gewartet: Internet %d ms, Garmin %d ms", kbs, wait_internet_ms, wait_garmin_ms);
}
long long radio_us(void) { return esp_timer_get_time(); }
void radio_flicker(void) { flick_until = esp_timer_get_time() + 150000; }

/* fast = no hotspot, slow = waiting for the Garmin, double flash = Garmin but no internet, on = all
 * good, flicker = data */
void net_led(bool bluetooth_up)
{
    unsigned t = ms();
    bool on;
    if (esp_timer_get_time() < flick_until) on = t / 40 % 2;
    else if (garmin_up || bluetooth_up) on = wlan_up && internet ? garmin_up : t % 2000 < 120 || (t % 2000 > 300 && t % 2000 < 420);
    else on = wlan_up ? t / 1000 % 2 : t / 100 % 2;
    gpio_set_level(LED, on);
}

void net_start(void)
{
    gpio_reset_pin(LED);
    gpio_set_direction(LED, GPIO_MODE_OUTPUT);
    jobs = xQueueCreate(4, sizeof(job_t));
    send_lock = xSemaphoreCreateRecursiveMutex();
    load_config();
    vTaskDelay(pdMS_TO_TICKS(1500));     /* Bluetooth is up already: not both start peaks at once (brownout on weak sockets) */
    wlan_start();
    web_start();
    if (!cfg_ssid[0]) printf("Kein Hotspot eingestellt: ssid=NAME und pass=PASSWORT eingeben\n");
    xTaskCreate(link_task, "link", 5120, NULL, 6, NULL);
    xTaskCreate(radio_task, "radio", 4608, NULL, 5, NULL);
    xTaskCreate(service_task, "service", 8192, NULL, 4, NULL);
    xTaskCreate(console_task, "console", 4096, NULL, 2, NULL);
}
