/* bt - see bt.h */
#include "bt.h"
#include "espbt.h"
#include "platform_file.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bt_t bt;
int bt_name_swap = 0;                  /* setting: show "last first" instead of "first last" */

static bt_contact_t contact_store[BT_MAX_CONTACTS];
static unsigned connected_since_ms, pb_asked_ms, log_asked_ms, a2dp_asked_ms;
static int a2dp_tries, pb_download_asked;
static unsigned now_cache;

/* ---------------------------------------------------------------- small helpers */

static void copy(char *dst, size_t size, const char *src)
{
    if (!src) src = "";
    strncpy(dst, src, size - 1);
    dst[size - 1] = 0;
}

static int digits_in(const char *s)
{
    int n = 0;
    for (; s && *s; s++) if (*s >= '0' && *s <= '9') n++;
    return n;
}

/* looks like a phone number: mostly digits, +, spaces, dashes, brackets */
static int is_number(const char *s)
{
    int d = 0, other = 0;
    for (; s && *s; s++) {
        if (*s >= '0' && *s <= '9') d++;
        else if (!strchr("+ -/()*#.", *s)) other++;
    }
    return d >= 2 && other == 0;
}

/* digits only (and a leading +) for comparing numbers: "+49 171 / 123" -> "+49171123" */
static void normalize(const char *in, char *out, size_t size)
{
    size_t n = 0;
    for (; in && *in && n + 1 < size; in++)
        if ((*in >= '0' && *in <= '9') || (*in == '+' && n == 0)) out[n++] = *in;
    out[n] = 0;
}

/* compares the last 8 digits: "+49171..." and "0171..." are the same number */
static int same_number(const char *a, const char *b)
{
    char x[40], y[40];
    size_t lx, ly;
    normalize(a, x, sizeof x);
    normalize(b, y, sizeof y);
    lx = strlen(x); ly = strlen(y);
    if (lx < 4 || ly < 4) return lx && !strcmp(x, y);
    if (lx > 8) memmove(x, x + lx - 8, 9);
    if (ly > 8) memmove(y, y + ly - 8, 9);
    return !strcmp(x, y);
}

static const char *type_label(const char *t)
{
    char u[16];
    size_t k;
    for (k = 0; t[k] && k < sizeof u - 1; k++) u[k] = (char)toupper((unsigned char)t[k]);
    u[k] = 0;
    if (strstr(u, "CELL") || strstr(u, "MOB")) return "Mobil";
    if (strstr(u, "HOME")) return "Privat";
    if (strstr(u, "WORK")) return "Arbeit";
    if (strstr(u, "FAX")) return "Fax";
    return "";
}

/* upper-case ASCII sort key; German umlauts sorted like their base letter */
static void sort_key(const char *name, char *out, size_t size)
{
    const unsigned char *s = (const unsigned char *)name;
    size_t n = 0;
    while (*s && n + 1 < size) {
        int c = *s++;
        if (c == 0xC3 && *s) {          /* UTF-8 Latin-1 range */
            int d = *s++ + 0x40;
            if (d == 0xC4 || d == 0xE4) c = 'A';
            else if (d == 0xD6 || d == 0xF6) c = 'O';
            else if (d == 0xDC || d == 0xFC) c = 'U';
            else if (d == 0xDF) c = 'S';
            else if (d >= 0xC0 && d <= 0xC5) c = 'A';
            else if (d >= 0xC8 && d <= 0xCB) c = 'E';
            else if (d >= 0xE0 && d <= 0xE5) c = 'A';
            else if (d >= 0xE8 && d <= 0xEB) c = 'E';
            else c = 'Z' + 1;
        } else if (c >= 0x80) {
            while ((*s & 0xC0) == 0x80) s++;
            c = 'Z' + 1;
        } else
            c = toupper(c);
        out[n++] = (char)c;
    }
    out[n] = 0;
}

static int contact_cmp(const void *a, const void *b)
{
    const bt_contact_t *x = a, *y = b;
    int xa = isalpha((unsigned char)x->sort[0]), ya = isalpha((unsigned char)y->sort[0]);
    if (xa != ya) return ya - xa;       /* names with letters first, "#" group last */
    return strcmp(x->sort, y->sort);
}

/* ---------------------------------------------------------------- state */

void bt_init(void)
{
    memset(&bt, 0, sizeof bt);
    bt.contacts = contact_store;
    bt.signal = bt.battery = -1;
    bt.reconnect_enabled = 1;
}

int bt_connected(void) { return bt.hfp >= HFP_CONNECTED; }
int bt_in_call(void)   { return bt.hfp >= HFP_OUTGOING; }
int bt_ringing(void)   { return bt.hfp == HFP_INCOMING; }

/* ---------------------------------------------------------------- actions */

void bt_dial(const char *number)
{
    char n[32];
    normalize(number, n, sizeof n);
    if (!n[0] || !bt_connected()) return;
    copy(bt.call_number, sizeof bt.call_number, number);
    copy(bt.call_name, sizeof bt.call_name, bt_name_for(number));
    bt.hfp = HFP_OUTGOING;              /* optimistic: the stack confirms with PROFILE_STATE 4 */
    bt.muted = 0; bt.audio_on_phone = 0;
    btp_dial(n);
}

void bt_answer(void)  { if (bt_ringing()) btp_answer(); }
void bt_reject(void)  { if (bt_ringing()) btp_reject(); }
void bt_hangup(void)  { if (bt_in_call()) btp_hangup(); }
void bt_redial(void)  { if (bt_connected() && !bt_in_call()) btp_redial(); }
void bt_dtmf(char c)  { if (bt.hfp == HFP_ACTIVE) btp_dtmf(c); }

void bt_toggle_mute(void)
{
    if (!bt_in_call()) return;
    bt.muted = !bt.muted;
    btp_mute(bt.muted);
}

void bt_toggle_private(void)
{
    if (!bt_in_call()) return;
    bt.audio_on_phone = !bt.audio_on_phone;
    btp_audio_to_phone(bt.audio_on_phone);
}

void bt_load_phonebook(int force)
{
    if (!bt_connected()) return;
    if (force) {                        /* fetch from the phone again */
        bt.pb_state = 1; bt.pb_progress = 0; pb_download_asked = 1; bt.pb_downloading = 1;
        pb_asked_ms = now_cache; bt.pb_since_ms = now_cache;
        btp_phonebook_download();
    } else if (bt.pb_state == 0) {
        btp_phonebook_read();           /* what BTCore already stored */
    }
}

void bt_load_calllog(int force)
{
    if (!bt_connected()) return;
    if (force || bt.log_state == 0) {
        bt.log_state = 1; bt.log_count = 0;
        log_asked_ms = now_cache;
        btp_calllog_download();
    }
}

/* addresses come as "88:F1:55:…" from us and in the stack's own spelling from the paired list:
 * compare the hex digits only */
static int same_addr(const char *a, const char *b)
{
    int n = 0;
    if (!a || !b) return 0;
    for (;;) {
        while (*a && !isxdigit((unsigned char)*a)) a++;
        while (*b && !isxdigit((unsigned char)*b)) b++;
        if (!*a || !*b) return !*a && !*b && n == 12;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++; n++;
    }
}

int bt_is_module(const char *name, const char *addr)
{
    return espbt_name_matches(name) || (bt.module_addr[0] && same_addr(addr, bt.module_addr));
}

int bt_found_is_module(int index)
{
    return index >= 0 && index < bt.found_count && bt_is_module(bt.found[index].name, bt.found[index].addr);
}

static char preferred[18];               /* the phone the driver chose last: auto-reconnect goes there */

void bt_connect_paired(int index)
{
    if (index < 0 || index >= bt.paired_count) return;
    bt.user_disconnected = 0;
    bt.reconnect_attempts = 0;
    copy(preferred, sizeof preferred, bt.paired[index].addr);
    if (bt_connected() && !bt.paired[index].connected) btp_disconnect(bt.addr);   /* switch phones */
    btp_connect(index, 1);
}

void bt_disconnect(void)
{
    if (!bt_connected()) return;
    bt.user_disconnected = 1;
    btp_disconnect(bt.addr);
}

void bt_forget(int index)
{
    if (index < 0 || index >= bt.paired_count) return;
    if (bt.paired[index].connected && bt_connected()) {
        bt.user_disconnected = 1;            /* no reconnect to a phone that is being removed */
        btp_disconnect(bt.addr);
    }
    if (!strcmp(preferred, bt.paired[index].addr)) preferred[0] = 0;
    btp_forget(index);                       /* the core handles its messages in order: after the disconnect */
    btp_refresh_paired();
}

static int search_pending;              /* "Suchen" tapped before the stack was ready */
static unsigned search_until_ms;        /* the search counts as running until then */
#define SEARCH_MS 45000                 /* fallback only: the module inquires ~20 s, then resolves names, then says end */

void bt_search(int on)
{
    bt.searching = on;
    if (on) { bt.found_count = 0; search_until_ms = now_cache + SEARCH_MS; }
    if (on && !bt.ready) { search_pending = 1; plat_log("bt search: waits for the stack"); return; }
    search_pending = 0;
    btp_search(on);
}

void bt_pair_found(int index)
{
    if (index < 0 || index >= bt.found_count) return;
    plat_log("bt pair: found %d%s", index, bt_found_is_module(index) ? " (the ESP32 data module)" : "");
    bt.searching = 0;
    btp_search(0);
    btp_pair(index);
}

void bt_pair_reply(int accept)
{
    if (!bt.pair_request) return;
    btp_pair_reply(bt.pair_request, accept);
    bt.pair_request = 0;
}

void bt_set_visible(int on)
{
    bt.visible = on;
    btp_visible(on);
}

void bt_music_key(int key)
{
    if (!bt.avrcp && !bt.a2dp) return;
    if (key == BT_KEY_PLAY) btp_music_allow();
    btp_avrcp(key);
    btp_track_soon();
    if (key == BT_KEY_PLAY || key == BT_KEY_PAUSE) { bt_set_play(key == BT_KEY_PLAY ? 1 : 2); bt.key_ms = now_cache | 1; }
}

/* ---------------------------------------------------------------- periodic */

/* paired phones only: the ESP32 data module (espbt.h) is paired too, but it does no hands-free
 * or music, so auto-reconnect must never spend its tries on it */
int bt_phone_count(void)
{
    int k, n = 0;
    for (k = 0; k < bt.paired_count; k++) n += !bt.paired[k].module;
    return n;
}

int bt_phone_at(int nth)                     /* index in bt.paired of the nth phone */
{
    int k;
    for (k = 0; k < bt.paired_count; k++)
        if (!bt.paired[k].module && nth-- == 0) return k;
    return 0;
}

void bt_tick(unsigned now)
{
    now_cache = now;
    if (!bt.available || !bt.ready) return;
    if (search_pending) { search_pending = 0; if (bt.searching) { search_until_ms = now + SEARCH_MS; btp_search(1); } }
    if (bt.searching && !search_pending && (int)(now - search_until_ms) >= 0) {
        plat_log("bt search: %d s over, %d found", SEARCH_MS / 1000, bt.found_count);
        bt.searching = 0;
        btp_search(0);
    }

    /* reconnect: the stock phone app gives up after 3 tries 10 s apart (ApplicationSettings.xml);
     * an iPhone is often not ready that early after the ignition. We keep trying, with a growing
     * pause, for about 10 minutes, unless the driver disconnected on purpose. */
    if (!bt_connected() && bt_phone_count() > 0 && bt.reconnect_enabled && !bt.user_disconnected && !bt.searching) {
        if (bt.hfp != HFP_CONNECTING && (int)(now - bt.reconnect_next_ms) >= 0 && bt.reconnect_attempts < 40) {
            /* each try pages for up to ~5 s; the pauses in between are when the ESP32 can reach us */
            static const unsigned pause_s[] = { 8, 10, 15, 15, 20, 20, 30, 30 };
            int k = bt.reconnect_attempts < 8 ? bt.reconnect_attempts : 7;
            /* every other try goes to the phone chosen last, the tries in between walk through all
             * paired phones: a chosen phone that is not in the car must not block the others */
            int idx = bt_phone_at(0), j;
            for (j = 0; j < bt.paired_count && preferred[0]; j++)
                if (!bt.paired[j].module && !strcmp(bt.paired[j].addr, preferred)) idx = j;
            if (bt.reconnect_attempts & 1) idx = bt_phone_at((bt.reconnect_attempts / 2) % bt_phone_count());
            plat_log("bt reconnect try %d -> device %d", bt.reconnect_attempts, idx);
            btp_connect(idx, 1);
            bt.reconnect_attempts++;
            bt.reconnect_next_ms = now + pause_s[k] * 1000;
        }
    }

    if (bt_connected()) {
        /* iPhones often bring up hands-free only; ask for music (A2DP) a little later, twice at most */
        if (!bt.a2dp && a2dp_tries < 2 && now - connected_since_ms > 4000 && now - a2dp_asked_ms > 8000) {
            int k;
            for (k = 0; k < bt.paired_count; k++)
                if (bt.paired[k].connected) break;
            if (k < bt.paired_count) {
                btp_connect(k, 2);
                a2dp_tries++;
                a2dp_asked_ms = now;
            }
        }
        /* phonebook: first what the stack stored, a fresh download only if that is empty */
        if (bt.pb_state == 0 && now - connected_since_ms > 20000) {     /* not while the unit is busy starting */
            bt.pb_state = 1;
            pb_asked_ms = now; bt.pb_since_ms = now; bt.pb_downloading = 0;
            btp_phonebook_read();
        }
        if (bt.pb_state == 1 && now - pb_asked_ms > 120000) {
            plat_log("contacts: no answer for 120 s, %d contacts so far (on the iPhone: Bluetooth > (i) > Kontakte synchronisieren?)", bt.contact_count);
            bt.pb_state = bt.contact_count ? 2 : 3;   /* no answer: keep what we have */
        }
        if (bt.log_state == 0 && now - connected_since_ms > 6000)
            bt_load_calllog(0);
        if (bt.log_state == 1 && now - log_asked_ms > 60000)
            bt.log_state = 2;
    }
}

/* ---------------------------------------------------------------- events */

void bt_on_ready(void)
{
    int was = bt.ready;
    bt.ready = 1;
    bt.available = 1;
    /* the stack restarts its radio after we attached (INITIAL_COMPLETE ~20 s later): a search
     * asked before that is lost, so ask again */
    if (was && bt.searching) { plat_log("bt search: again after the stack restart"); search_until_ms = now_cache + SEARCH_MS; btp_search(1); }
    bt.reconnect_next_ms = now_cache + 2000;
    /* the stack set its own stored scan mode at start-up; make sure the unit stays reachable
     * for the ESP32 (it connects to us) */
    btp_visible(bt.visible);
    btp_stack_reconnect_off();
    btp_refresh_paired();
}

/* The stock phone app keeps its own music volume. It is 0 after the start, and with 0 it mutes the chip again at every
 * start of the sound (PhoneApplication.exe 0x19f3ac). Only message 24 [7, volume] changes it; the stock media player
 * used to send that, and it no longer runs. A value equal to the kept one is ignored there, so a repeat differs by 1. */
static unsigned vol_ms;
static int vol_tries;
void bt_on_volume(int v)
{
    bt.volume = v;
    if (v > 1) vol_tries = 0;
}
int bt_volume_due(unsigned now)
{
    if (!bt.a2dp || bt.volume > 1) return 0;          /* 1 = the phone app's "play" while its own value is still 0 */
    if (vol_tries && now - vol_ms < (vol_tries < 5 ? 1500u : 10000u)) return 0;
    vol_ms = now;
    return BT_MUSIC_VOLUME - (vol_tries++ & 1);
}

void bt_on_profile(int profile, const unsigned char addr[6], int state, unsigned now)
{
    now_cache = now;
    if (profile == 1) {
        int was = bt.hfp;
        if (addr) memcpy(bt.addr, addr, 6);
        bt.hfp = state;
        if (state >= HFP_CONNECTED && was < HFP_CONNECTED) {
            connected_since_ms = now;
            bt.reconnect_attempts = 0;
            a2dp_tries = 0; a2dp_asked_ms = 0; pb_download_asked = 0;
        }
        if (state < HFP_CONNECTED && was >= HFP_CONNECTED) {
            bt.a2dp = bt.avrcp = bt.streaming = 0;
            bt.pb_state = 0; bt.log_state = 0;
            bt.reconnect_next_ms = now + 3000;
            bt.signal = bt.battery = -1;
        }
        if (state == HFP_ACTIVE && !bt.call_start_ms) bt.call_start_ms = now ? now : 1;
        if (state <= HFP_CONNECTED) {
            if (was >= HFP_OUTGOING) btp_sound_claim(0);
            bt.call_start_ms = 0;
            bt.call_number[0] = bt.call_name[0] = 0;
            bt.muted = bt.audio_on_phone = 0;
            if (was >= HFP_OUTGOING) bt.log_state = 0;  /* refresh the recent calls */
        } else if (was <= HFP_CONNECTED) {
            btp_sound_claim(1);
            btp_mic_apply(0);            /* after the phone app's own setting, so ours holds for this call */
        }
    } else if (profile == 2) {
        if (!bt.a2dp && state >= 3) { bt.volume = -1; vol_tries = 0; }
        bt.a2dp = state >= 3;
        if (!bt.a2dp) bt.streaming = 0;
    } else if (profile == 3) {
        bt.avrcp = state >= 3;
    }
}

void bt_on_connected(const char *name, const unsigned char addr[6])
{
    int k;
    if (name && *name) copy(bt.name, sizeof bt.name, name);
    if (addr) memcpy(bt.addr, addr, 6);
    for (k = 0; k < bt.paired_count; k++)
        bt.paired[k].connected = name && !strcmp(bt.paired[k].name, name);
}

void bt_on_disconnected(void)
{
    int k;
    bt.hfp = bt.paired_count ? HFP_READY : HFP_NONE;
    bt.a2dp = bt.avrcp = bt.streaming = 0;
    for (k = 0; k < bt.paired_count; k++) bt.paired[k].connected = 0;
    bt.pb_state = 0; bt.log_state = 0;
    bt.reconnect_next_ms = now_cache + 3000;
}

void bt_on_caller(const char *number, const char *name)
{
    copy(bt.call_number, sizeof bt.call_number, number);
    if (name && *name) copy(bt.call_name, sizeof bt.call_name, name);
    else copy(bt.call_name, sizeof bt.call_name, bt_name_for(number));
}

static int pb_seen, pb_no_number;

void bt_on_contacts_begin(void)
{
    bt.contact_count = 0;
    pb_seen = pb_no_number = 0;
}

void bt_on_contact(const char *f[12], int pairs, const char *a[], const char *b[])
{
    bt_contact_t *c;
    const char *first = f[0] ? f[0] : "", *second = f[1] ? f[1] : "";
    int k;

    pb_seen++;
    if (bt.contact_count >= BT_MAX_CONTACTS) return;
    c = &contact_store[bt.contact_count];
    memset(c, 0, sizeof *c);

    /* name: the first two fields 🟡 (vCard N = last;first). Setting "Namen tauschen" swaps. */
    if (*first && *second) {
        if (bt_name_swap) snprintf(c->name, sizeof c->name, "%s %s", first, second);
        else snprintf(c->name, sizeof c->name, "%s %s", second, first);
    } else if (*first || *second)
        copy(c->name, sizeof c->name, *first ? first : second);
    else
        for (k = 2; k < 4; k++)
            if (f[k] && *f[k] && !is_number(f[k])) { copy(c->name, sizeof c->name, f[k]); break; }

    for (k = 0; k < pairs && c->count < BT_MAX_NUMBERS; k++) {
        const char *num = is_number(a[k]) ? a[k] : is_number(b[k]) ? b[k] : NULL;
        const char *typ = num == a[k] ? b[k] : a[k];
        int j, dup = 0;
        if (!num) continue;
        if (!strcmp(type_label(typ ? typ : ""), "Fax")) continue;
        for (j = 0; j < c->count; j++) dup |= same_number(c->number[j], num);
        if (dup) continue;
        copy(c->number[c->count], sizeof c->number[0], num);
        copy(c->type[c->count], sizeof c->type[0], type_label(typ ? typ : ""));
        c->count++;
    }
    if (!c->count) { pb_no_number++; return; }   /* nothing to call */
    if (!c->name[0]) copy(c->name, sizeof c->name, c->number[0]);
    sort_key(c->name, c->sort, sizeof c->sort);
    bt.contact_count++;
}

void bt_on_contacts_end(int ok)
{
    qsort(contact_store, bt.contact_count, sizeof contact_store[0], contact_cmp);
    plat_log("contacts: %d rows read, %d kept, %d without a usable number (ok %d)", pb_seen, bt.contact_count, pb_no_number, ok);
    if (bt.contact_count) bt.pb_state = 2;
    else if (ok && !pb_download_asked && bt_connected()) {
        /* store empty: fetch from the phone once */
        pb_download_asked = 1;
        bt.pb_state = 1; bt.pb_downloading = 1; bt.pb_progress = 0;
        pb_asked_ms = now_cache; bt.pb_since_ms = now_cache;
        btp_phonebook_download();
    } else
        bt.pb_state = ok ? 2 : 3;
}

/* "20131205T183012" or "2013-12-05 18:30" -> "05.12. 18:30"; other texts as they are */
static void short_time(const char *in, char *out, size_t size)
{
    int y, mo, d, h, mi;
    if (sscanf(in, "%4d%2d%2dT%2d%2d", &y, &mo, &d, &h, &mi) == 5 ||
        sscanf(in, "%4d-%2d-%2d %2d:%2d", &y, &mo, &d, &h, &mi) == 5 ||
        sscanf(in, "%4d/%2d/%2d %2d:%2d", &y, &mo, &d, &h, &mi) == 5)
        snprintf(out, size, "%02d.%02d. %02d:%02d", d, mo, h, mi);
    else
        copy(out, size, in);
}

static int looks_like_time(const char *s)
{
    return s && digits_in(s) >= 8 && (strchr(s, 'T') || strchr(s, ':') || strchr(s, '-') || strchr(s, '/'));
}

void bt_on_calllog(int type, const char *s1, const char *s2, const char *s3)
{
    const char *s[3];
    const char *num = NULL, *when = NULL, *name = NULL;
    bt_call_t *e;
    int k;

    s[0] = s1; s[1] = s2; s[2] = s3;
    if (bt.log_count >= BT_MAX_LOG) return;
    for (k = 0; k < 3; k++) if (!when && looks_like_time(s[k])) when = s[k];
    for (k = 0; k < 3; k++) if (!num && s[k] != when && is_number(s[k])) num = s[k];
    for (k = 0; k < 3; k++) if (!name && s[k] && *s[k] && s[k] != when && s[k] != num) name = s[k];
    if (!num && !name) return;

    e = &bt.log[bt.log_count++];
    memset(e, 0, sizeof *e);
    e->type = type >= 0 && type <= 2 ? type : CALL_IN;
    copy(e->number, sizeof e->number, num);
    copy(e->name, sizeof e->name, name && *name ? name : bt_name_for(num));
    if (when) short_time(when, e->when, sizeof e->when);
}

void bt_on_calllog_end(void)
{
    bt.log_state = 2;
}

void bt_on_paired(int count, const char names[][48], const char addrs[][18])
{
    int k;
    if (count > BT_MAX_PAIRED) count = BT_MAX_PAIRED;
    for (k = 0; k < count; k++) {
        copy(bt.paired[k].name, sizeof bt.paired[k].name, names[k]);
        copy(bt.paired[k].addr, sizeof bt.paired[k].addr, addrs[k]);
        bt.paired[k].module = bt_is_module(names[k], addrs[k]);
        bt.paired[k].connected = !bt.paired[k].module && bt_connected() && bt.name[0] && !strcmp(bt.name, names[k]);
    }
    bt.paired_count = count;
    if (bt.hfp == HFP_NONE && count) bt.hfp = HFP_READY;
}

void bt_on_found(int index, const unsigned char addr[6])
{
    bt_device_t *d;
    if (index < 0 || index >= BT_MAX_FOUND) return;
    d = &bt.found[index];
    memset(d, 0, sizeof *d);
    snprintf(d->addr, sizeof d->addr, "%02X:%02X:%02X:%02X:%02X:%02X",
             addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
    copy(d->name, sizeof d->name, d->addr);
    if (index >= bt.found_count) bt.found_count = index + 1;
}

void bt_on_found_name(int index, const char *name)
{
    if (index < 0 || index >= bt.found_count || !name || !*name) return;
    copy(bt.found[index].name, sizeof bt.found[index].name, name);
}

void bt_on_search_end(void)
{
    if (bt.searching) plat_log("bt search: stack says end after %u ms, %d found",
                               now_cache - (search_until_ms - SEARCH_MS), bt.found_count);
    bt.searching = 0;
}

void bt_on_pair_request(int kind, const char *name, const char *code)
{
    bt.pair_request = kind;
    copy(bt.pair_name, sizeof bt.pair_name, name && *name ? name : "Ger\xC3\xA4t");
    copy(bt.pair_code, sizeof bt.pair_code, code);
}

void bt_on_pair_result(int ok)
{
    bt.pair_request = 0;
    if (ok) {
        bt.user_disconnected = 0;
        btp_refresh_paired();
        /* a new pairing may be the ESP32: ask for its data line in 3 s, not after the back-off
         * that the "nothing paired yet" tries built up (up to 5 min, device log 2026-12-12) */
        if (!espbt.connected) { espbt.tries = 0; espbt.next_try_ms = now_cache + 3000; }
    }
}

void bt_on_track(const char *title, const char *artist, const char *album, int len_ms)
{
    if (title && strcmp(title, bt.track_title)) { bt.track_pos_ms = 0; bt.pos_at_ms = now_cache; }      /* a new song */
    if (title) copy(bt.track_title, sizeof bt.track_title, title);
    if (artist) copy(bt.track_artist, sizeof bt.track_artist, artist);
    if (album) copy(bt.track_album, sizeof bt.track_album, album);
    if (len_ms >= 0) bt.track_len_ms = len_ms;
}

int bt_position_ms(unsigned now)
{
    int p = bt.track_pos_ms;
    if (bt.play_state == 1 && (int)(now - bt.pos_at_ms) > 0) p += (int)(now - bt.pos_at_ms);
    if (bt.track_len_ms > 0 && p > bt.track_len_ms) p = bt.track_len_ms;
    return p;
}

void bt_set_play(int state)
{
    bt.track_pos_ms = bt_position_ms(now_cache);
    bt.pos_at_ms = now_cache;
    bt.play_state = state;
}

/* for 5 s after our own key an answer that says the opposite is one from before it */
static void take_state(int state)
{
    if (state < 0 || state == bt.play_state) return;
    if (bt.key_ms && now_cache - bt.key_ms < 5000) return;
    bt_set_play(state);
}

void bt_on_play_state(int state, int pos_ms)
{
    static int last = -1;
    bt.answer_ms = now_cache | 1;
    take_state(state);
    /* some phones always send the same number: then our own count goes on */
    if (pos_ms >= 0 && pos_ms != last) { last = pos_ms; bt.track_pos_ms = pos_ms; bt.pos_at_ms = now_cache; }
}

void bt_on_play_other(int state, int pos_ms, int len_ms)
{
    take_state(state);
    if (len_ms <= 0) return;                           /* found by name only: nothing known about the time */
    bt.track_len_ms = len_ms;
    bt.track_pos_ms = pos_ms; bt.pos_at_ms = now_cache;
}

int bt_silent(unsigned now) { return bt.answer_ms && !bt_answers(now); }
int bt_answers(unsigned now) { return bt.answer_ms && (int)(now - bt.answer_ms) < 20000; }       /* asked every 6 s in the middle of a song */

/* ---------------------------------------------------------------- lookups */

const char *bt_name_for(const char *number)
{
    int k, j;
    if (!number || !*number) return "";
    for (k = 0; k < bt.contact_count; k++)
        for (j = 0; j < contact_store[k].count; j++)
            if (same_number(contact_store[k].number[j], number))
                return contact_store[k].name;
    return "";
}

int bt_contact_index_for_letter(char letter)
{
    int k;
    for (k = 0; k < bt.contact_count; k++) {
        char c = contact_store[k].sort[0];
        if (letter == '#') { if (!isalpha((unsigned char)c)) return k; }
        else if (isalpha((unsigned char)c) && c >= letter) return k;
    }
    return bt.contact_count ? bt.contact_count - 1 : 0;
}
