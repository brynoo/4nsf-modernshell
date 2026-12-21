/* both ends of the PAN data link on the Mac: the Garmin side (src/esplink.c) talks to the ESP32
 * side (esp32/ms_esp32_pan_live/main/proto.c); the internet answers are fixed texts */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esplink.h"
#include "../esp32/ms_esp32_pan_live/main/proto.h"
#include "../esp32/ms_esp32_pan_live/main/cover.h"
#include "../esp32/ms_esp32_pan_live/main/coverpack.h"
#include "../esp32/ms_esp32_pan_live/main/msline.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#include "stb_image.h"

static int bad, checks, online = 1, net_down;
#define OK(c) do { checks++; if (!(c)) { bad++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static unsigned now = 100000;
static job_t queue[4];
static int queued;
static char last_url[700];

static int wire_bytes, locks;
void proto_lock(int on) { locks += on ? 1 : -1; }
void proto_send(const char *line, int n) { int k; wire_bytes += n; for (k = 0; k < n; ) { int m = 1 + (wire_bytes + k * 7) % 90; if (m > n - k) m = n - k; esp_rx(line + k, m, now); k += m; } }      /* in pieces, as TCP does */
void esp_send(const char *line, int n)
{
    char b[300];
    memcpy(b, line, n); b[n] = 0;
    b[strcspn(b, "\n")] = 0;
    proto_line(b);
}
int proto_queue(const job_t *j) { if (queued >= 4) return 0; queue[queued++] = *j; return 1; }
void proto_state(int *w, int *i) { *w = online; *i = online && !net_down; }
int proto_rssi(void) { return online ? -61 : 0; }
static int restarts;
void proto_restart(void) { restarts++; }
const char *proto_reset_reason(void) { return "Spannung"; }
const char *proto_ip(void) { return online ? "172.20.10.3" : ""; }
static double parked_lat, parked_lon;
void proto_park_store(double lat, double lon, const char *hhmm) { parked_lat = lat; parked_lon = lon; (void)hhmm; }
long proto_time(void) { return 1800000000; }
const char *proto_tk(void) { return "key"; }
static const char *tt = "";
const char *proto_tt(void) { return tt; }
static const char *sp[3] = { "", "", "" };
const char *proto_spotify(int w) { return sp[w]; }
static char new_token[100];
void proto_spotify_token(const char *r) { snprintf(new_token, sizeof new_token, "%s", r); }
void proto_log(const char *t) { (void)t; }
static const char *sp_answer;
static int sp_code = 200, asked_sp, asked_login, asked_itunes;
static char sent_form[300], sent_auth[300];
int proto_http_auth(const char *url, const char *auth, const char *form, char *body, int size)
{
    body[0] = 0;
    if (net_down) return -1;
    if (form) { asked_login++; snprintf(sent_form, sizeof sent_form, "%s", form); snprintf(sent_auth, sizeof sent_auth, "%s", auth);
                snprintf(body, size, "{\"access_token\":\"TOK\",\"expires_in\":3600,\"refresh_token\":\"neu\"}"); return 200; }
    asked_sp++; snprintf(last_url, sizeof last_url, "%s", url);
    if (strcmp(auth, "Bearer TOK")) return 401;
    snprintf(body, size, "%s", sp_answer);
    return sp_code;
}
static int bl_on, quota = 1, asked_bl;
int proto_blitzer(void) { return bl_on; }
int proto_quota(void) { return quota; }
unsigned proto_ms(void) { return now; }
const char *proto_last_drop(void) { return ""; }
void proto_memory(int *left, int *block) { *left = 50000; *block = 30000; }
static const char *cover; static int cover_size, cover_at, small_size;
int proto_read(unsigned char *buf, int n)
{
    if (n > cover_size - cover_at) n = cover_size - cover_at;
    memcpy(buf, cover + cover_at, n); cover_at += n;
    return n;
}
int cover_decode(cover_read_t read, cover_piece_t piece, void *arg)       /* in blocks of 16 x 16, like the one in the ROM */
{
    int w, h, c, x, y, k, ok = 1;
    static unsigned char jpeg[65536];
    unsigned char *px = stbi_load_from_memory(jpeg, read(jpeg, sizeof jpeg), &w, &h, &c, 3);
    if (!px) return 0;
    for (y = 0; y < h && ok; y += 16) for (x = 0; x < w && ok; x += 16) for (k = 0; k < 16 && y + k < h && ok; k++)
        ok = piece(arg, x, y + k, w - x < 16 ? w - x : 16, w, h, px + 3 * ((y + k) * w + x));
    stbi_image_free(px);
    return ok;
}
static const char *bl_answer;
static const char *ly_answer;
static int ly_code = 404, asked_ly, ly_piece = 5;
static const char *ly_list;                                 /* the answer of /api/search; NULL = as ly_answer */
static int stream_code = 200, stream_piece = 7;
static const char *stream_answer;
static const char *q_answer; static int asked_q, q_code = 200;
int proto_stream(const char *url, const char *auth, int (*part)(void *arg, const char *data, int n, int size), void *arg, int limit)
{
    int at = 0, n;
    (void)limit;
    snprintf(last_url, sizeof last_url, "%s", url);
    if (strstr(url, "/me/player/queue")) {
        asked_q++;
        if (!q_answer || strncmp(auth, "Bearer ", 7)) return 401;
        if (q_code != 200) return q_code;
        for (n = (int)strlen(q_answer); at < n; at += 100) if (!part(arg, q_answer + at, n - at < 100 ? n - at : 100, n)) break;
        return 200;
    }
    if (strstr(url, "lrclib")) {
        asked_ly++;
        if (ly_list && strstr(url, "/api/search")) { int k = (int)strlen(ly_list); part(arg, ly_list, k, k); return 200; }
        if (!ly_answer) return ly_code;
        for (n = (int)strlen(ly_answer); at < n; at += ly_piece) if (!part(arg, ly_answer + at, n - at < ly_piece ? n - at : ly_piece, n)) break;
        return 200;
    }
    n = (int)strlen(stream_answer);
    if (stream_code != 200) return stream_code;
    if (strstr(url, "blitzer")) {
        asked_bl++;
        for (n = (int)strlen(bl_answer); at < n; at += 100) if (!part(arg, bl_answer + at, n - at < 100 ? n - at : 100, n)) break;
        return 200;
    }
    while (at < n) { int k = n - at < stream_piece ? n - at : stream_piece; if (!part(arg, stream_answer + at, k, n)) break; at += k; }
    return 200;
}
int proto_pull(const char *url, void (*use)(void *arg), void *arg)
{
    static const char tiny[] = "\xFF\xD8\xFF\xE0 tiny \xFF\xD9";
    const char *keep = cover; int n = cover_size;
    snprintf(last_url, sizeof last_url, "%s", url);
    if (stream_code != 200) return stream_code;
    if ((unsigned char)cover[0] != 0xFF && (strstr(url, "60x60") || strstr(url, "scdn.co/c"))) { cover = tiny; cover_size = small_size = (int)sizeof tiny - 1; }
    cover_at = 0; use(arg);
    cover = keep; cover_size = n;
    return 200;
}
static const char *answer;
int proto_http(const char *url, char *body, int size)
{
    snprintf(last_url, sizeof last_url, "%s", url);
    if (strstr(url, "itunes")) asked_itunes++;
    if (net_down) return -1;
    snprintf(body, size, "%s", answer);
    return 200;
}
static void work(void) { static char body[PROTO_BODY]; int k; for (k = 0; k < queued; k++) proto_job(&queue[k], body, sizeof body); queued = 0; }

int main(void)
{
    int k;
    esp_init();
    OK(!esp_connected(now));
    esp_relink();
    proto_connected();
    esp_tick(now, 1, 50.12345, 8.54321, 30, 90);
    OK(esp_connected(now)); OK(esp.wlan == 1 && esp.internet == 1); OK(!strcmp(esp.version, "pan-1.6"));
    OK(esp.rssi == -61 && esp.up_s >= 0);
    esp_restart_module(); OK(restarts == 1);        /* the settings page asks the ESP32 to restart */
    OK(!strcmp(esp.reset_why, "Spannung") && !strcmp(esp.ip, "172.20.10.3"));
    esp_send_park(50.5, 8.25, 14, 5); OK(parked_lat == 50.5 && parked_lon == 8.25);     /* the car parked */
    proto_goto(0, 0, "Bahnhofstra\xC3\x9F" "e 3, Ort"); esp_tick(now, 1, 50.12345, 8.54321, 30, 90);
    OK(esp.goto_new && esp.goto_lat == 0 && !strcmp(esp.goto_text, "Bahnhofstra\xC3\x9F" "e 3, Ort"));
    esp.goto_new = 0;
    proto_goto(50.25, 8.5, "Caf\xC3\xA9"); esp_tick(now, 1, 50.12345, 8.54321, 30, 90);
    OK(esp.goto_new && esp.goto_lat == 50.25 && esp.goto_lon == 8.5 && !strcmp(esp.goto_text, "Caf\xC3\xA9"));
    esp.goto_new = 0;
    proto_tick(now);
    OK(esp.time_unix == 1800000000);
    OK(queued == 1 && queue[0].kind == JOB_WEATHER);
    answer = "{\"latitude\":50.1,\"current_units\":{\"temperature_2m\":\"\xC2\xB0" "C\"},\"current\":{\"time\":\"x\",\"temperature_2m\":-3.4,\"weather_code\":2}}";
    work();
    OK(esp.wx_valid && esp.wx_temp_tenths == -34 && esp.wx_code == 2); OK(!strcmp(esp.wx_text, "Leicht bew\xC3\xB6lkt"));
    OK(strstr(last_url, "latitude=50.12&longitude=8.54&") != NULL);      /* rounded position */

    answer = "{ \"type\" : \"FeatureCollection\", \"features\" : [ {\"properties\":{\"osm_id\":1,\"name\":\"Caf\\u00e9 \\\"Mitte\\\", 50%\",\"street\":\"Hauptstra\xC3\x9F" "e\",\"housenumber\":\"5\",\"postcode\":\"12345\",\"city\":\"Ort\",\"extent\":[1,[2,3],{\"a\":\"]\"}]},\"geometry\":{\"type\":\"Point\",\"coordinates\":[8.5,50.25]}} ,\n"
             "{\"geometry\":{\"coordinates\":[-1.25,51]},\"properties\":{\"street\":\"Weg\",\"city\":\"Dorf\"}}]}";
    esp_find("Caf\xC3\xA9, Ort");
    OK(esp.find_busy); work();
    OK(!esp.find_busy && esp.hit_count == 2);
    OK(strstr(last_url, "q=Caf%C3%A9%2C%20Ort&") != NULL);
    OK(!strcmp(esp.hits[0].name, "Caf\xC3\xA9 \"Mitte\", 50%")); OK(!strcmp(esp.hits[0].extra, "Hauptstra\xC3\x9F" "e 5, 12345 Ort"));
    OK(esp.hits[0].lat == 50.25 && esp.hits[0].lon == 8.5);
    OK(!strcmp(esp.hits[1].name, "Weg") && !strcmp(esp.hits[1].extra, "Dorf") && esp.hits[1].lon == -1.25);
    answer = "{\"features\":[]}"; esp_find("x"); work(); OK(!esp.find_busy && !esp.hit_count);
    for (k = 0; k < 400; k += 37) { char cut[401]; snprintf(cut, k + 1, "%s", "{\"features\":[{\"properties\":{\"name\":\"abc\\u00"); answer = cut; esp_find("y"); work(); OK(!esp.find_busy || esp.error[0]); }

    answer = "{\"ok\":true,\"stations\":[{\"name\":\"A\",\"brand\":\"ARAL\",\"lat\":50.1,\"lng\":8.6,\"price\":1.759,\"isOpen\":true},{\"name\":\"B\",\"brand\":\"\",\"lat\":50,\"lng\":8,\"price\":null,\"isOpen\":false},{\"name\":\"Frei\",\"brand\":\"\",\"lat\":50,\"lng\":8,\"price\":1.8,\"isOpen\":false}]}";
    esp_fuel("e5"); work();
    OK(!esp.fuel_busy && esp.price_count == 2 && esp.prices[0].price_milli == 1759 && esp.prices[0].open);
    OK(!strcmp(esp.prices[1].name, "Frei") && !esp.prices[1].open);

    net_down = 1; esp_find("z"); work(); OK(!esp.find_busy && !strcmp(esp.error, "Kein Internet"));
    now += 46000; OK(!esp_connected(now));
    esp_tick(now, 0, 0, 0, 0, 0); OK(esp_connected(now) && !esp.internet);          /* $PING is answered */

    /* traffic: the answer comes in pieces; long lines are cut to two points */
    {
        static char big[400000];
        int n, st, by, fo, bs, bf, pieces[] = { 1, 7, 1024 }, p;
        net_down = 0; queued = 0; proto_tick(now); for (k = 0, n = 0; k < queued; k++) n += queue[k].kind == JOB_TRAFFIC;
        OK(n == 0);                                          /* no key: no request */
        tt = "geheim"; proto_traffic_key(); queued = 0; proto_tick(now);
        for (k = 0, n = 0; k < queued; k++) n += queue[k].kind == JOB_TRAFFIC;
        OK(n == 1);
        n = sprintf(big, "{\"incidents\":[{\"type\":\"Feature\",\"geometry\":{\"type\":\"LineString\",\"coordinates\":[");
        for (k = 0; k < 9000; k++) n += sprintf(big + n, "%s[8.%07d,50.1300000]", k ? "," : "", 5500000 + k * 100);
        n += sprintf(big + n, "]},\"properties\":{\"iconCategory\":6,\"from\":\"Kreuz \\\"Nord]\\\"\",\"to\":\"S\\u00fcd, Mitte\",\"length\":3250.5,\"delay\":610,"
                     "\"roadNumbers\":[\"A3\",\"E42\"],\"events\":[{\"description\":\"Stockender Verkehr\"}]}}");
        n += sprintf(big + n, ",{\"properties\":{\"iconCategory\":8,\"from\":\"Weg\",\"to\":\"Weg\",\"length\":80,\"delay\":null,\"roadNumbers\":[],\"events\":[{\"description\":\"Gesperrt\"}]},"
                     "\"geometry\":{\"coordinates\":[[8.5441,50.1235],[8.5442,50.1236]],\"type\":\"LineString\"}}");
        n += sprintf(big + n, ",{\"properties\":{\"iconCategory\":4},\"geometry\":{\"type\":\"Point\",\"coordinates\":[8.5,50.1]}}");
        for (k = 0; k < 40; k++) n += sprintf(big + n, ",{\"geometry\":{\"type\":\"Point\",\"coordinates\":[8.9,50.%d]},\"properties\":{\"iconCategory\":9,\"from\":\"\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4\xC3\xA4,,,,,,,,,,,,,,,,\",\"to\":\"%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%\"}}", 20 + k);
        sprintf(big + n, "]}");
        stream_answer = big;
        for (p = 0; p < 3; p++) {
            stream_piece = pieces[p]; work(); proto_traffic_info(&st, &by, &fo, &bs, &bf);
            OK(st == 200 && fo == 42); OK(esp.trf_count == 16);
            OK(esp.trf[0].kind == 10 && !strcmp(esp.trf[0].text, "Gesperrt: Weg") && !esp.trf[0].road[0]);
            OK(esp.trf[1].kind == 1 && esp.trf[1].delay_min == 10 && !strcmp(esp.trf[1].road, "A3"));
            OK(!strcmp(esp.trf[1].text, "Stockender Verkehr 3,2 km: Kreuz \"Nord]\" - S\xC3\xBC" "d, Mitte"));
            OK(esp.trf[1].lon == 8.55 && esp.trf[1].lon2 > 8.5519 && esp.trf[1].lon2 < 8.5523 && esp.trf[1].lat2 == 50.13);
            OK(esp.trf[15].kind == 2 && esp.trf[15].lat2 == esp.trf[15].lat);
            queue[0].kind = JOB_TRAFFIC; queued = 1;
        }
        queued = 0;
        OK(strstr(last_url, "bbox=8.40,50.03,8.68,50.21&") != NULL || (printf("%s\n", last_url), 0));     /* 1 km steps, not the position */
        OK(strlen(last_url) < 560 && !strpbrk(last_url, "{} "));
        now += 200000; proto_tick(now); for (k = 0, n = 0; k < queued; k++) n += queue[k].kind == JOB_TRAFFIC; OK(n == 0); queued = 0;
        now += 150000; proto_tick(now); for (k = 0, n = 0; k < queued; k++) n += queue[k].kind == JOB_TRAFFIC; OK(n == 1);
        stream_code = 429; work(); OK(esp.trf_count == 16);               /* the old list stays */
        for (k = 0; k < 11; k++) { now += 300000; proto_tick(now); } for (k = 0, n = 0; k < queued; k++) n += queue[k].kind == JOB_TRAFFIC; OK(n == 0);
        queued = 0; now += 600000; proto_tick(now); for (k = 0, n = 0; k < queued; k++) n += queue[k].kind == JOB_TRAFFIC; OK(n == 1);
        stream_code = 200;
        for (k = 0; k < 500; k += 13) { static char cut[501]; snprintf(cut, k + 1, "%s", big + strlen(big) - 500); stream_answer = cut; queue[0].kind = JOB_TRAFFIC; queued = 1; work(); }
        for (k = 0; k < 900; k += 17) { static char cut[901]; snprintf(cut, k + 1, "%s", big); stream_answer = cut; queue[0].kind = JOB_TRAFFIC; queued = 1; work(); }
        stream_answer = "{\"incidents\":[]}"; queue[0].kind = JOB_TRAFFIC; queued = 1; work(); OK(esp.trf_count == 0);
    }
    /* music: title from the phone, cover from iTunes or Spotify */
    {
        static char jpg[20011];
        int len, t0;
        for (k = 0; k < (int)sizeof jpg; k++) jpg[k] = (char)(k * 7 + k / 251);
        cover = jpg; cover_size = sizeof jpg; queued = 0; tt = "";
#define STEP(ms) do { now += (ms); proto_tick(now); work(); } while (0)
        answer = "{\"resultCount\":2,\"results\":[{\"artistName\":\"Andere\",\"trackName\":\"Lied, eins\",\"artworkUrl100\":\"https://x/wrong/100x100bb.jpg\"},"
                 "{\"artistName\":\"Band & Gast\",\"trackName\":\"Lied, eins\",\"artworkUrl100\":\"https://x/right/100x100bb.jpg\"}]}";
        esp_set_track("Band", "Lied, eins (feat. Gast)", "Platte"); now += 6000; esp_tick(now, 0, 0, 0, 0, 0);
        STEP(1000);
        OK(asked_itunes == 1 && !asked_sp); OK(!strcmp(last_url, "https://x/right/60x60bb.jpg"));
        OK(esp.img_ready_id && !strcmp(esp.img_title, "Lied, eins (feat. Gast)") && !strcmp(esp.now_artist, "Band"));
        { const unsigned char *c = esp_cover(&len); OK(c && len == small_size);   /* the big one cannot be decoded: the small one stays */ }
        OK(esp.img_bad == 0);
        STEP(20000); OK(asked_itunes == 1);                                /* the same song: no more requests */
        /* Spotify: lags one song behind, then matches */
        sp[0] = "id"; sp[1] = "sec"; sp[2] = "a/b"; t0 = esp.img_ready_id;
        sp_answer = "{\"is_playing\":true,\"item\":{\"id\":\"1\",\"name\":\"Alt\"}}";
        cover_size = 1000;
        esp_set_track("Band", "Neu", "Platte"); now += 6000; esp_tick(now, 0, 0, 0, 0, 0);
        STEP(1000); OK(asked_login == 1 && asked_sp == 1 && asked_itunes == 1 && esp.img_ready_id == t0);
        OK(!strcmp(sent_form, "grant_type=refresh_token&refresh_token=a%2Fb") && !strcmp(sent_auth, "Basic aWQ6c2Vj") && !strcmp(new_token, "neu"));
        sp_answer = "{\"progress_ms\":5000,\"is_playing\":true,\"item\":{\"album\":{\"images\":[{\"width\":640,\"url\":\"https://i.scdn.co/a\"},{\"width\":300,\"url\":\"https://i.scdn.co/b\"},{\"width\":64,\"url\":\"https://i.scdn.co/c\"}],\"name\":\"Platte\"},"
                    "\"artists\":[{\"name\":\"Band\"}],\"duration_ms\":200000,\"id\":\"2\",\"name\":\"Neu - Remastered 2011\"}}";
        STEP(100); OK(asked_sp == 1); STEP(500); OK(asked_sp == 1); STEP(600);
        OK(asked_sp == 2 && !strcmp(last_url, "http://i.scdn.co/c") && esp.img_ready_id != t0 && !strcmp(esp.img_title, "Neu"));
        OK(esp.now_playing && esp.now_len_ms == 200000 && asked_itunes == 1);
        /* the phone plays something Spotify does not know: after three tries iTunes */
        answer = "{\"results\":[]}"; esp_set_track("X", "Radio", ""); now += 6000; esp_tick(now, 0, 0, 0, 0, 0);
        STEP(1000); STEP(3000); STEP(3000); OK(asked_sp == 5 && asked_itunes == 2); STEP(30000); OK(asked_itunes == 2);
        /* very long texts still fit into the line */
        { char a[64], t[96]; memset(a, ',', 63); a[63] = 0; memset(t, '%', 95); t[95] = 0; sp[0] = "";
          esp_set_track(a, t, a); now += 6000; esp_tick(now, 0, 0, 0, 0, 0); STEP(1000); }
        /* a cover that breaks off is fetched again */
        answer = "{\"results\":[{\"artistName\":\"B\",\"trackName\":\"Drei\",\"artworkUrl100\":\"https://x/100x100bb.jpg\"}]}"; stream_code = -1; t0 = esp.img_ready_id;
        esp_set_track("B", "Drei", ""); now += 6000; esp_tick(now, 0, 0, 0, 0, 0); STEP(1000); OK(esp.img_ready_id == t0);
        stream_code = 200; STEP(11000); OK(esp.img_ready_id != t0 && !strcmp(esp.img_title, "Drei"));
    }
    /* the iPhone page as a remote control, and what it shows */
    {
        static const char *const f[] = { "Training", "Oma, B\xC3\xB6rse" };
        char key[12], arg[48];
        unsigned n;
        int no;
        OK(!esp_take_key(key, arg, sizeof arg));
        OK(proto_key("play", "") && proto_key("fav", "Oma, B\xC3\xB6rse") && !proto_key("format", ""));
        OK(esp_take_key(key, arg, sizeof arg) && !strcmp(key, "play") && !arg[0]);
        OK(esp_take_key(key, arg, sizeof arg) && !strcmp(key, "fav") && !strcmp(arg, "Oma, B\xC3\xB6rse") && !esp_take_key(key, arg, sizeof arg));
        for (no = 0; no < 9; no++) proto_key("next", "");                  /* nobody fetches them: no overflow */
        for (n = 0; esp_take_key(key, arg, sizeof arg); n++) { } OK(n == 4);
        esp_send_favs(f, 2); OK(!strcmp(proto_fav(0), "Training") && !strcmp(proto_fav(1), f[1]) && !proto_fav(2)[0] && !proto_fav(6)[0]);
        esp_send_favs(f, 1); OK(!proto_fav(1)[0]);
        esp_send_info("Training", "7:41", 12, 1, "Neu", 0);
        OK(!strcmp(proto_info(0), "Training") && !strcmp(proto_info(1), "7:41") && !strcmp(proto_info(2), "12") && proto_info(3)[0] == '1' && !strcmp(proto_info(4), "Neu") && proto_info(5)[0] == '0');
        { char lang[200]; int k; for (k = 0; k < 198; k += 2) memcpy(lang + k, "\xC3\xBC", 2); lang[198] = 0;
          esp_send_info(lang, "17:41", 1200, 0, lang, 1); OK(proto_info(5)[0] == '1' && strlen(proto_info(4)) % 2 == 0 && strlen(proto_info(4)) > 20); }
        /* the phone went silent: state and time of the same song from Spotify, without its cover again */
        sp[0] = "id"; net_down = 0; stream_code = 200;
        sp_answer = "{\"progress_ms\":5000,\"is_playing\":true,\"item\":{\"artists\":[{\"name\":\"Band\"}],\"duration_ms\":200000,\"id\":\"77\",\"name\":\"Still\"}}";
        esp_set_track("", "", ""); now += 61000; esp_tick(now, 0, 0, 0, 0, 0);
        esp_set_track("", "", ""); esp_tick(now, 0, 0, 0, 0, 0);      /* no title counts after a minute (esplink.c); the shell calls this at every tick */
        proto_tick(now); work(); now += 1000; proto_tick(now); work();
        OK(!strcmp(esp.now_title, "Still") && esp.now_pos_ms == 5000);
        sp_answer = "{\"progress_ms\":9000,\"is_playing\":true,\"item\":{\"artists\":[{\"name\":\"Band\"}],\"duration_ms\":200000,\"id\":\"77\",\"name\":\"Still\"}}";
        no = esp.now_no; esp_ask_music(); now += 500; proto_tick(now); work();
        OK(esp.now_no == no + 1 && esp.now_pos_ms == 9000);
        sp[0] = "";
    }
    /* song texts: times per line, per word, and none */
    {
        const esp_lyric_t *l = esp_lyr;
        if (getenv("LYFILE")) {                                    /* a real answer from a file: counts only, no text shown */
            static char big[600000];
            FILE *f = fopen(getenv("LYFILE"), "rb");
            int c, w = 0, longest = 0, bad = 0;
            big[fread(big, 1, sizeof big - 1, f)] = 0; fclose(f);
            ly_answer = big; ly_piece = 1024; asked_ly = 0;
            esp_lyrics("A", "B", 100); work();
            for (c = 0; c < esp.lyr_count; c++) {
                w += l[c].words; if ((int)strlen(l[c].text) > longest) longest = (int)strlen(l[c].text);
                for (k = 1; k < l[c].words; k++) bad += l[c].at[k] <= l[c].at[k - 1] || l[c].ms20[k] < l[c].ms20[k - 1];
                bad += c && l[c].ms < l[c - 1].ms;
                bad += l[c].words && l[c].at[l[c].words - 1] >= strlen(l[c].text);
            }
            printf("real text: %d lines, %d words, kind %d, longest %d, first at %d ms, last at %d ms, bad %d, bad lines %d\n", esp.lyr_count, w, esp.lyr_kind, longest, l[0].ms, l[esp.lyr_count - 1].ms, bad, esp.bad_lines);
            return bad != 0;
        }
        for (ly_piece = 1; ly_piece < 40; ly_piece += 13) {
            asked_ly = 0; queued = 0;
            ly_answer = "{\"id\":1,\"instrumental\":false,\"hasWordSync\":false,\"plainLyrics\":\"x \\\"syncedLyrics\\\":\\\" y\",\"syncedLyrics\":\"[00:01.50] Eins, zwei\\n[00:04.00] \\n[01:02.25] \\\"Dr\\u00fcben\\\" * 5 %\",\"lyricsfile\":\"lines:\\n- text: falsch\"}";
            k = esp_lyrics("Band & Gast", "Lied (Live)", 200); OK(esp.lyr_busy && queued == 1); work();
            OK((asked_ly == 1 && !strcmp(last_url, "https://lrclib.net/api/get?artist_name=Band%20%26%20Gast&track_name=Lied%20%28Live%29&duration=200")) || (printf("%s\n", last_url), 0));
            OK(esp.lyr_id == k && !esp.lyr_busy && esp.lyr_count == 3 && esp.lyr_kind == 1);
            OK(l[0].ms == 1500 && !strcmp(l[0].text, "Eins, zwei") && l[1].ms == 4000 && !l[1].text[0] && l[2].ms == 62250 && !strcmp(l[2].text, "\"Dr\xC3\xBC" "ben\" * 5 %"));
            /* word by word */
            ly_answer = "{\"hasWordSync\":true,\"syncedLyrics\":\"[00:01.00] nicht das\",\"lyricsfile\":\"version: '1.0'\\nlines:\\n- text: Ha-llo, 'Welt'\\n  start_ms: 1000\\n  end_ms: 3000\\n  words:\\n"
                        "  - text: Ha-\\n    start_ms: 1000\\n  - text: 'llo, '\\n    start_ms: 1400\\n  - text: '''Welt'''\\n    start_ms: 2010\\n- text: ohne Worte\\n  start_ms: 5000\\n  end_ms: 6000\\nplain: |\\n  xx\\n\"}";
            esp_lyrics("B", "C", 0); work();
            OK(esp.lyr_count == 2 && esp.lyr_kind == 2 && !strcmp(l[0].text, "Ha-llo, 'Welt'") && l[0].words == 3 && l[0].end_ms == 3000);
            OK(l[0].at[1] == 3 && l[0].at[2] == 8 && l[0].ms20[0] == 0 && l[0].ms20[1] == 20 && l[0].ms20[2] == 50);
            OK(!l[1].words && !strcmp(l[1].text, "ohne Worte") && l[1].ms == 5000 && !strstr(last_url, "duration"));
            /* a word file nobody understands: the lines are taken */
            ly_answer = "{\"hasWordSync\":true,\"syncedLyrics\":\"[00:01.00] doch das\",\"lyricsfile\":\"neu: 2\"}";
            esp_lyrics("B", "C", 9); work(); OK(esp.lyr_count == 1 && esp.lyr_kind == 1 && !strcmp(l[0].text, "doch das"));
            /* not found as the phone writes it: without the extras, then any length */
            ly_answer = NULL; ly_code = 404; asked_ly = 0; esp_lyrics("A, B", "Lied - Remastered 2011", 99); work();
            OK(asked_ly == 4 && !strcmp(last_url, "https://lrclib.net/api/search?artist_name=A&track_name=Lied") && !esp.lyr_count && !esp.lyr_kind && !esp.lyr_busy);
            /* nothing to cut off: the same question is not asked twice */
            asked_ly = 0; esp_lyrics("A", "Lied", 99); work(); OK(asked_ly == 3);
            /* found only by the loose search: the first one in the list with times, never an instrumental before it */
            ly_list = "[{\"instrumental\":true,\"syncedLyrics\":null},{\"syncedLyrics\":\"[00:02.00] Zwei\\n[00:05.00] Drei\"},{\"syncedLyrics\":\"[00:01.00] falsch\"}]";
            asked_ly = 0; esp_lyrics("Band", "Titel (mit Gast)", 120); work();
            OK(asked_ly == 4 && esp.lyr_count == 2 && esp.lyr_kind == 1 && !strcmp(l[0].text, "Zwei") && l[1].ms == 5000);
            ly_list = NULL;
            ly_answer = "{\"instrumental\":true,\"syncedLyrics\":null}"; esp_lyrics("A", "B", 1); work(); OK(esp.lyr_kind == 3 && !esp.lyr_count);
            ly_answer = NULL; ly_code = 429; asked_ly = 0; esp_lyrics("A", "B", 1); work(); OK(asked_ly == 1 && esp.lyr_kind == -1);
        }
        {   /* a very long line of words goes on in a second one, nothing is lost */
            static char big[9000];
            int n = sprintf(big, "{\"hasWordSync\":true,\"lyricsfile\":\"lines:\\n- text: lang\\n  start_ms: 100\\n  end_ms: 9000\\n  words:\\n"), sum = 0;
            for (k = 0; k < 60; k++) n += sprintf(big + n, "  - text: 'w,\xC3\xA4%02d '\\n    start_ms: %d\\n", k, 100 + k * 100);
            strcpy(big + n, "\"}"); ly_answer = big; esp_lyrics("A", "B", 1); work();
            for (k = 0; k < esp.lyr_count; k++) sum += l[k].words;
            OK(sum == 60 && esp.lyr_count > 1 && l[1].ms == 100 + l[0].words * 100 && !esp.lyr_busy && l[esp.lyr_count - 1].end_ms == 9000 && l[0].end_ms == l[1].ms);
        }
        esp_lyrics("A", "B", 1); queued = 0; { char b[80]; const char *f[] = { "9999", "1", "5", "6", "alt" }; int m = esp_build(b, sizeof b, "LYR", f, 5); b[m - 1] = 0; esp_line(b, now); } OK(!esp.lyr_count);
    }
    /* a route: the box lies around it, and what is on it comes first */
    {
        double p[] = { 50.12, 8.54, 50.16, 8.62, 50.20, 8.70, 50.24, 8.78, 50.25, 8.80, 50.26, 8.82, 50.27, 8.84, 50.28, 8.86, 50.30, 8.90 };
        tt = "KEY"; queued = 0; proto_connected(); queued = 0; now += 3700000; esp_relink(); esp_tick(now, 1, 50.12, 8.54, 60, 90);
        esp_set_destination(1, 50.30, 8.90); esp_tick(now + 10, 1, 50.12, 8.54, 60, 90);
        esp_send_route(p, 9, 1);
        stream_code = 200;
        stream_answer = "{\"incidents\":[{\"type\":\"Feature\",\"geometry\":{\"type\":\"LineString\",\"coordinates\":[[8.55,50.10],[8.56,50.10]]},\"properties\":{\"iconCategory\":8,\"length\":300.5,\"delay\":0}},"
            "{\"type\":\"Feature\",\"geometry\":{\"type\":\"LineString\",\"coordinates\":[[8.78,50.24],[8.785,50.2425]]},\"properties\":{\"iconCategory\":6,\"length\":4200.0,\"delay\":900}}]}";
        queued = 0; proto_tick(now + 20); for (k = 0; k < queued; k++) if (queue[k].kind == JOB_TRAFFIC) { queue[0] = queue[k]; queued = 1; break; }
        work();
        OK(strstr(last_url, "bbox=8.51,50.10,8.93,50.32&") != NULL || (printf("%s\n", last_url), 0));
        OK(esp.trf_count == 2 && esp.trf[0].kind == 1 && esp.trf[0].length_m == 4200 && esp.trf[0].delay_min == 15 && esp.trf[1].length_m == 300);
        esp_set_destination(0, 0, 0); esp_tick(now + 30, 0, 0, 0, 0, 0);
        stream_answer = "{\"incidents\":[]}"; queue[0].kind = JOB_TRAFFIC; queued = 1; work(); OK(esp.trf_count == 0);
        tt = "";
    }
    /* blitzer.de beside TomTom */
    {
        esp_traffic_t *m = esp.trf;
        int n = 0;
        bl_on = 1; tt = ""; queued = 0; proto_connected(); queued = 0; now += 3700000;
        esp_relink(); esp_tick(now, 1, 50.12345, 8.54321, 100, 90);
        bl_answer = "{\"grid\":[],\"message\":\"\",\"pois\":[{\"id\":\"1\",\"lat\":50.124,\"lng\":8.56,\"type\":1,\"vmax\":\"50\",\"info\":{\"confirmed\":1},\"address\":{\"city\":\"Ort\",\"street\":\"Hauptstra\\u00dfe\"}},"
            "{\"id\":\"2\",\"lat\":\"50.1234\",\"lng\":\"8.57\",\"type\":\"20\",\"vmax\":\"0\",\"info\":{\"length\":\"3.4\",\"delay\":\"610\"},\"address\":{\"street\":\"A3, Richtung S\"}},"
            "{\"id\":\"3\",\"lat\":50.12,\"lng\":8.4,\"type\":\"closure\",\"info\":{\"reason\":\"Ort, Weg\\ngesperrt\"},\"polyline\":\"ck]h_Iuo_\\\\\",\"address\":[]},"
            "{\"id\":\"\",\"lat\":50.124,\"lng\":8.55,\"type\":1000,\"info\":{},\"address\":{}},{\"id\":\"9\",\"lat\":50.1,\"lng\":8.5,\"type\":\"vwd\"}]}";
        asked_bl = 0; proto_tick(now); for (k = 0; k < queued; k++) n += queue[k].kind == JOB_BLITZER;
        OK(n == 1); work();
        OK(asked_bl == 2);                                                 /* a cluster nearby: once more, smaller */
        OK(esp.trf_count == 3 && m[0].kind == 8 && m[0].delay_min == 50 && !strcmp(m[0].text, "Mobiler Blitzer: Hauptstra\xC3\x9F" "e, Ort"));
        OK(m[1].kind == 9 && m[1].delay_min == 11 && !strcmp(m[1].road, "A3") && !strncmp(m[1].text, "Stauende, 3,4 km: A3", 20));
        OK(m[2].kind == 10 && m[2].lat2 == m[2].lat);
        for (k = 0; k < 11; k++) { now += 10000; proto_tick(now); } work(); OK(asked_bl == 2);      /* not before two minutes */
        /* type 7: cameras on a trailer ("partly fixed") */
        bl_answer = "{\"pois\":[{\"id\":\"5\",\"lat\":50.124,\"lng\":8.56,\"type\":7,\"vmax\":50,\"info\":{\"partly_fixed\":1},\"address\":{\"city\":\"Ort\",\"street\":\"Weg\"}}]}";
        queue[0].kind = JOB_BLITZER; queued = 1; work();
        OK(esp.trf_count == 1 && m[0].kind == 8 && m[0].delay_min == 50 && !strcmp(m[0].text, "Blitzer-Anh\xC3\xA4nger: Weg, Ort"));
        bl_answer = "{\"grid\":[],\"pois\":null}"; now += 200000; proto_tick(now); work(); OK(asked_bl == 4 && esp.trf_count == 0);
        now += 1300000; tt = "key"; quota = 0; proto_traffic_key(); last_url[0] = 0; queued = 0; proto_tick(now); work();
        OK(!strstr(last_url, "tomtom"));                                   /* budget used up: not asked */
        bl_on = 0;
    }
    /* a real picture: smaller, still the same picture */
    {
        FILE *f = fopen("test/cover300.jpg", "rb");
        static unsigned char in[60000], out[PROTO_BODY], jpg[60000];
        int n = f ? (int)fread(in, 1, sizeof in, f) : 0, w, h, c, m, y, x, got, q; long diff = 0;
        unsigned char *a, *b;
        if (f) fclose(f);
        OK(n > 0);
        cover = (const char *)in; cover_size = n; answer = "{\"results\":[{\"artistName\":\"B\",\"trackName\":\"Vier\",\"artworkUrl100\":\"https://x/v/100x100bb.jpg\"}]}";
#define SHRINK(side, q, max) (cover_at = 0, cover_shrink)(proto_read, side, q, out, max)
        m = SHRINK(56, 50, sizeof out); OK(m > 200 && m < 800); printf("cover: %d bytes, preview %d,", n, m);
        m = SHRINK(200, 72, sizeof out); OK(m > 1000 && m < 5000); q = cp_to_jpeg(out, m, jpg, sizeof jpg); OK(q > m); printf(" screen size %d (as JPEG %d)\n", m, q);
        a = stbi_load_from_memory(in, n, &w, &h, &c, 3); b = stbi_load_from_memory(jpg, q, &w, &h, &c, 3); OK(a && b && w == 200 && h == 200);
        for (y = 4; y < 196; y += 4) for (x = 4; x < 196; x += 4) for (c = 0; c < 3; c++) { int i, j, s = 0, t = 0;      /* 4 x 4 pixels = 6 x 6 of the original */
            for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) t += b[3 * ((y + i) * 200 + x + j) + c];
            for (i = 0; i < 6; i++) for (j = 0; j < 6; j++) s += a[3 * ((y * 3 / 2 + i) * 300 + x * 3 / 2 + j) + c];
            diff += abs(s / 36 - t / 16); }
        OK(diff / 6912 < 3); printf("mean difference %.2f\n", diff / 6912.0);
        for (x = 3; x < m; x += 7) { static unsigned char bad_[PROTO_BODY]; memcpy(bad_, out, m); bad_[x] ^= 0x55; cp_to_jpeg(bad_, m, jpg, sizeof jpg); cp_to_jpeg(out, x, jpg, sizeof jpg); cp_to_jpeg(out, m, jpg, x); }      /* damaged, cut off, no room: no crash */
        OK(!SHRINK(200, 65, 100)); OK(!(cover_size = n / 2, SHRINK(200, 65, sizeof out))); OK(!(cover_size = 1, SHRINK(56, 60, sizeof out))); OK(!(cover_size = n, SHRINK(448, 60, sizeof out)));
        cover_size = n; sp[0] = ""; k = esp.img_ready_id; y = esp.now_no; esp_set_track("B", "Vier", ""); now += 6000; esp_tick(now, 0, 0, 0, 0, 0); STEP(1000);
        esp_cover(&got); OK(got > 2000 && got < 5000); printf("sent: %d bytes\n", got); OK(esp.img_ready_id == k + 2 && !strcmp(esp.img_title, "Vier") && esp.now_no == y + 1);   /* a quick small one, then screen size */
        OK(!strcmp(last_url, "https://x/v/300x300bb.jpg") && strstr(esp.note, "gross HTTP 200")); printf("%s\n", esp.note);
        /* the same picture for another song: only its number */
        answer = "{\"results\":[{\"artistName\":\"B\",\"trackName\":\"Fuenf\",\"artworkUrl100\":\"https://x/v/100x100bb.jpg\"}]}"; x = esp.pic_hits;
        esp_set_track("B", "Fuenf", ""); now += 6000; esp_tick(now, 0, 0, 0, 0, 0); STEP(1000); OK(esp.img_ready_id == k + 2 && esp.pic_hits == x + 1);
        /* thrown out on the Garmin: asked for again */
        for (m = 0; m < ESP_PICS; m++) esp_pics[m].size = 0;
        esp_set_track("B", "Vier", ""); answer = "{\"results\":[{\"artistName\":\"B\",\"trackName\":\"Vier\",\"artworkUrl100\":\"https://x/v/100x100bb.jpg\"}]}";
        now += 6000; esp_tick(now, 0, 0, 0, 0, 0); STEP(1000); OK(esp.pic_misses == 1); STEP(1000); OK(esp.img_ready_id == k + 4 && esp.pic_misses == 1);
        /* a new connection: the Garmin says what it has */
        esp_relink(); proto_connected(); esp_tick(now += 1000, 0, 0, 0, 0, 0); x = esp.pic_hits; STEP(1000); OK(esp.img_ready_id == k + 4 && esp.pic_hits == x + 1);
        /* Spotify's queue: the next two covers come while this song plays */
#define SONG(name, pic) "{\"album\":{\"available_markets\":[\"AT\",\"DE\"],\"images\":[{\"width\":640,\"url\":\"https://i.scdn.co/a" pic "\"},{\"width\":300,\"url\":\"https://i.scdn.co/b" pic "\"},{\"width\":64,\"url\":\"https://i.scdn.co/c" pic "\"}],\"name\":\"P [x]\"},\"artists\":[{\"name\":\"Band\"}],\"duration_ms\":200000,\"id\":\"" name "\",\"name\":\"" name "\"}"
        q_answer = "{ \"currently_playing\" : " SONG("Eins", "1") ", \"queue\" : [ " SONG("Zwei", "2") " , " SONG("Drei", "3") " , " SONG("Vier", "4") " ] }";
        sp[0] = "id"; sp_answer = "{\"progress_ms\":5000,\"is_playing\":true,\"item\":" SONG("Eins", "1") "}"; asked_q = 0; k = esp.img_ready_id;
        esp_set_track("Band", "Eins", "P"); now += 6000; esp_tick(now, 0, 0, 0, 0, 0); STEP(1000); OK(esp.img_ready_id == k + 2 && !asked_q);
        STEP(1000); OK(!asked_q); STEP(1000); OK(asked_q == 1 && esp.img_ready_id == k + 4 && !strcmp(esp.img_title, "Drei") && !strcmp(last_url, "http://i.scdn.co/b3")); printf("%s\n", esp.note);
        STEP(30000); OK(asked_q == 1);
        x = esp.pic_hits; sp_answer = "{\"progress_ms\":0,\"is_playing\":true,\"item\":" SONG("Zwei", "2") "}"; q_code = 403;
        esp_set_track("Band", "Zwei", "P"); now += 6000; esp_tick(now, 0, 0, 0, 0, 0); STEP(1000); OK(esp.img_ready_id == k + 4 && esp.pic_hits == x + 1);
        STEP(2000); OK(asked_q == 2); sp_answer = "{\"progress_ms\":0,\"is_playing\":true,\"item\":" SONG("Drei", "3") "}";
        esp_set_track("Band", "Drei", "P"); now += 6000; esp_tick(now, 0, 0, 0, 0, 0); STEP(1000); STEP(3000); OK(asked_q == 2 && esp.pic_hits == x + 2);      /* not allowed: not asked again */
        /* a shell from before gets $IMG with a JPEG */
        { char l[40]; proto_connected(); msline_build(l, sizeof l, "HELLO,ms,0.5"); l[strlen(l) - 1] = 0; proto_line(l); k = esp.img_ready_id;
          esp_send("$TRACK,Band,Drei,P*20\n", 22); STEP(1000); { const unsigned char *d = esp_cover(&got); OK(esp.img_ready_id != k && d && d[0] == 0xFF && got > 3000 && esp.img_bad == 0); } }
        sp[0] = "";
    }
    OK(esp.bad_lines == 0);
    printf("panproto_test: %d checks, %d failed\n", checks, bad);
    return bad != 0;
}
