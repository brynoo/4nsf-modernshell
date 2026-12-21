/* bt_ce - the unit's Bluetooth stack for the shell (Windows CE).
 *
 * Loads \My Flash Disk\BT\nfBT.dll (the client DLL the stock phone app uses), registers its
 * 59 callbacks and maps them to bt.c. Requests are the DLL's exports; the DLL turns them into
 * window messages to BTCore.exe. Nothing here writes files; pairing data stays in the module
 * and in BTCore's own files, as with the stock phone app.
 *
 * Checked in the DLL (docs/architecture.md): callback order = argument order of RegisterCallBack
 * (the DLL stores them permuted, the dispatcher uses the same slots); phonebook row = 12
 * CString fields, an int count and up to 30 CString pairs (0x124 bytes); AVRCPCmd 1..5 go to
 * the module as pass-through keys (meaning of each 🟡), 8 / 9 = volume.
 * Not seen on a unit yet 🟡: argument types of several callbacks (taken from the stock phone
 * app's log strings), field order inside a phonebook row, call-log text order.
 *
 * Callbacks: the DLL imports CreateWindowExW and gets BTCore's answers as window messages, so
 * they most likely run on the thread that called RegisterCallBack (our window thread) 🟡.
 * They only change plain fields of `bt` and post WM_BT; drawing happens in the timer. */
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include "platform_file.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bt.h"
#include "espbt.h"
#include "espnet.h"
#include "ui.h"

#define WM_BT (WM_APP + 2)

static HMODULE nf;
static HWND notify_window;
static int pb_total, log_total, log_next;
static DWORD paired_refresh_at, avrcp_poll_at, avrcp_read_at, core_check_at;
static unsigned avrcp_polls, avrcp_events, attr_cbs, pb_rows_total, pb_batches;
static volatile int pan_state;
static volatile int pan_test_result;
static volatile int pan_test_mode;
static volatile LONG pan_profile_seen;
static volatile LONG pan_probe_running;
static HANDLE pan_profile_event;
static int stack_complete;                /* INITIAL_COMPLETE seen: the module is done starting */

typedef DWORD (WINAPI *get_adapters_info_fn)(PIP_ADAPTER_INFO, PULONG);
typedef DWORD (WINAPI *get_best_route_fn)(DWORD, DWORD, PMIB_IPFORWARDROW);
typedef DWORD (WINAPI *get_interface_info_fn)(PIP_INTERFACE_INFO, PULONG);
typedef DWORD (WINAPI *ip_renew_address_fn)(PIP_ADAPTER_INDEX_MAP);
static DWORD pan_adapter_index;

enum { PAN_TEST_DHCP = 1, PAN_TEST_TCP = 2 };

static void pan_set_profile_state(int state)
{
    pan_state = state;
    espnet_allow(state == 3);
    if (state == 3) {
        pan_profile_seen = 1;
        if (pan_test_result == 1 && pan_profile_event)
            SetEvent(pan_profile_event);
    }
}

static void pan_log_adapters(const char *phase)
{
    HMODULE module = LoadLibraryW(L"iphlpapi.dll");
    get_adapters_info_fn get_adapters_info;
    get_best_route_fn get_best_route;
    BYTE buffer[16384];
    ULONG size = sizeof buffer;
    DWORD result;
    PIP_ADAPTER_INFO adapter;
    int count = 0;

    if (!module) {
        plat_log("pan ndis %s: iphlpapi load failed %lu", phase, (unsigned long)GetLastError());
        return;
    }
    get_adapters_info = (get_adapters_info_fn)GetProcAddress(module, L"GetAdaptersInfo");
    if (!get_adapters_info) {
        plat_log("pan ndis %s: GetAdaptersInfo export unavailable", phase);
        FreeLibrary(module);
        return;
    }
    result = get_adapters_info((PIP_ADAPTER_INFO)buffer, &size);
    if (result != ERROR_SUCCESS) {
        plat_log("pan ndis %s: GetAdaptersInfo failed %lu (buffer %lu)",
                 phase, (unsigned long)result, (unsigned long)size);
        FreeLibrary(module);
        return;
    }
    pan_adapter_index = 0;
    for (adapter = (PIP_ADAPTER_INFO)buffer; adapter && count < 8; adapter = adapter->Next) {
        if (strcmp(adapter->Description, "GRM_Miniport1") == 0) pan_adapter_index = adapter->Index;
        plat_log("pan ndis %s: adapter %d index=%lu type=%lu \"%s\" ip=%s mask=%s gateway=%s dhcp=%lu",
                 phase, count, (unsigned long)adapter->Index, (unsigned long)adapter->Type,
                 adapter->Description,
                 adapter->IpAddressList.IpAddress.String,
                 adapter->IpAddressList.IpMask.String,
                 adapter->GatewayList.IpAddress.String,
                 (unsigned long)adapter->DhcpEnabled);
        count++;
    }
    if (!count) plat_log("pan ndis %s: no adapters returned", phase);
    else if (adapter) plat_log("pan ndis %s: additional adapters omitted", phase);
    get_best_route = (get_best_route_fn)GetProcAddress(module, L"GetBestRoute");
    if (!get_best_route) {
        plat_log("pan route %s: GetBestRoute export unavailable", phase);
    } else {
        MIB_IPFORWARDROW route;
        struct in_addr next_hop;
        result = get_best_route(inet_addr("192.168.100.1"), 0, &route);
        if (result != NO_ERROR) {
            plat_log("pan route %s: lookup failed %lu", phase, (unsigned long)result);
        } else {
            next_hop.s_addr = route.dwForwardNextHop;
            plat_log("pan route %s: interface=%lu next-hop=%s metric=%lu",
                     phase, (unsigned long)route.dwForwardIfIndex,
                     inet_ntoa(next_hop), (unsigned long)route.dwForwardMetric1);
        }
    }
    FreeLibrary(module);
}

static int pan_has_dhcp_address(void)
{
    HMODULE module = LoadLibraryW(L"iphlpapi.dll");
    get_adapters_info_fn get_adapters_info;
    BYTE buffer[16384];
    ULONG size = sizeof buffer;
    DWORD result, address;
    PIP_ADAPTER_INFO adapter;
    int found = 0;

    if (!module) {
        plat_log("pan dhcp check: iphlpapi load failed %lu", (unsigned long)GetLastError());
        return 0;
    }
    get_adapters_info = (get_adapters_info_fn)GetProcAddress(module, L"GetAdaptersInfo");
    if (!get_adapters_info) {
        plat_log("pan dhcp check: GetAdaptersInfo export unavailable");
        FreeLibrary(module);
        return 0;
    }
    result = get_adapters_info((PIP_ADAPTER_INFO)buffer, &size);
    if (result != ERROR_SUCCESS) {
        plat_log("pan dhcp check: GetAdaptersInfo failed %lu", (unsigned long)result);
        FreeLibrary(module);
        return 0;
    }
    for (adapter = (PIP_ADAPTER_INFO)buffer; adapter; adapter = adapter->Next) {
        PIP_ADDR_STRING ip;
        if (strcmp(adapter->Description, "GRM_Miniport1") != 0) continue;
        pan_adapter_index = adapter->Index;          /* needed for the DHCP request and the fixed address */
        for (ip = &adapter->IpAddressList; ip && !found; ip = ip->Next) {
            address = inet_addr(ip->IpAddress.String);
            found = address != INADDR_NONE &&
                    (ntohl(address) & 0xFFFFFF00UL) == 0xC0A86400UL;
        }
        break;
    }
    FreeLibrary(module);
    return found;
}

static void pan_renew_dhcp(void)
{
    HMODULE module = LoadLibraryW(L"iphlpapi.dll");
    get_interface_info_fn get_interface_info;
    ip_renew_address_fn renew_address;
    BYTE buffer[4096];
    ULONG size = sizeof buffer;
    DWORD result;
    PIP_INTERFACE_INFO interfaces;
    LONG i;

    if (!module) {
        plat_log("pan dhcp renew: iphlpapi load failed %lu", (unsigned long)GetLastError());
        return;
    }
    if (!pan_adapter_index) {
        plat_log("pan dhcp renew: GRM_Miniport1 index unavailable");
        FreeLibrary(module);
        return;
    }
    get_interface_info = (get_interface_info_fn)GetProcAddress(module, L"GetInterfaceInfo");
    renew_address = (ip_renew_address_fn)GetProcAddress(module, L"IpRenewAddress");
    if (!get_interface_info || !renew_address) {
        plat_log("pan dhcp renew: required IP Helper export unavailable");
        FreeLibrary(module);
        return;
    }
    result = get_interface_info((PIP_INTERFACE_INFO)buffer, &size);
    if (result != NO_ERROR) {
        plat_log("pan dhcp renew: GetInterfaceInfo failed %lu (buffer %lu)",
                 (unsigned long)result, (unsigned long)size);
        FreeLibrary(module);
        return;
    }
    interfaces = (PIP_INTERFACE_INFO)buffer;
    if (interfaces->NumAdapters < 0 ||
        (ULONG)interfaces->NumAdapters > (sizeof buffer - sizeof interfaces->NumAdapters) /
                                        sizeof interfaces->Adapter[0]) {
        plat_log("pan dhcp renew: invalid interface count %ld", interfaces->NumAdapters);
        FreeLibrary(module);
        return;
    }
    for (i = 0; i < interfaces->NumAdapters; i++) {
        if (interfaces->Adapter[i].Index == pan_adapter_index) {
            result = renew_address(&interfaces->Adapter[i]);
            plat_log("pan dhcp renew: interface %lu call result %lu; lease checked separately",
                     (unsigned long)pan_adapter_index, (unsigned long)result);
            FreeLibrary(module);
            return;
        }
    }
    plat_log("pan dhcp renew: interface index %lu not found", (unsigned long)pan_adapter_index);
    FreeLibrary(module);
}

/* No lease although the link is up: give the adapter a fixed address in the ESP32's network. It is
 * not stored anywhere (AddIPAddress lasts until the next restart) and is taken away after the test
 * when the link ends. .200 is far from the start of the ESP32's DHCP range (.2). */
static ULONG pan_static_context;
static int pan_static_ip(int on)
{
    typedef DWORD (WINAPI *add_fn)(DWORD, DWORD, DWORD, PULONG, PULONG);
    typedef DWORD (WINAPI *del_fn)(ULONG);
    HMODULE module = LoadLibraryW(L"iphlpapi.dll");
    add_fn add;
    del_fn del;
    ULONG instance = 0;
    DWORD result = ERROR_NOT_SUPPORTED;
    if (!module) return 0;
    add = (add_fn)GetProcAddress(module, L"AddIPAddress");
    del = (del_fn)GetProcAddress(module, L"DeleteIPAddress");
    if (on && add && pan_adapter_index && !pan_static_context) {
        result = add(inet_addr("192.168.100.200"), inet_addr("255.255.255.0"), pan_adapter_index,
                     &pan_static_context, &instance);
        if (result != NO_ERROR) pan_static_context = 0;
        plat_log("pan fixed address: result %lu", (unsigned long)result);
    } else if (!on && del && pan_static_context) {
        result = del(pan_static_context);
        pan_static_context = 0;
        plat_log("pan fixed address removed: result %lu", (unsigned long)result);
    }
    FreeLibrary(module);
    return result == NO_ERROR;
}

typedef void (*v_v)(void);
typedef void (*v_i)(int);
typedef void (*v_ii)(int, int);
typedef void (*v_iii)(int, int, int);
typedef void (*v_s)(const wchar_t *);
typedef int  (*i_v)(void);
typedef void (*v_ib)(int, BYTE *);
typedef void (*v_paired)(int, wchar_t *, wchar_t *, BYTE *);

static struct {
    v_v PowerOn, Answer, Reject, Terminate, ReDial, GetPhoneBookTotal, GetCallHistoryTotal, GetAllActiveDevice;
    v_v SendCmd_GetAvrcpSongInfo, SendCmd_GetAvrcpElementAttr;
    v_s Dial, SetPinCode;
    v_i DTMF, Mute, AudioTransfer, GetPhoneBookDownLoad, CallHistoryDownload, DeletePairedDeviceAt;
    v_i InquiryDevice, PairRemoteDevice, SSPconfirmation, SetVisibility, SetAutoReconnect;
    v_ii GetPhoneBookDatas, GetCallHistoryDataAt, EstablishSLCPairedDeviceAt, SendCmd_SetAvrcpNotification;
    v_iii AVRCPCmd;
    v_ib Disconnect, SppSend;
    i_v GetPairedDeviceTotal;
    i_v GetAvrcpElementAttrCount, GetAvrcpSongState, GetAvrcpSongLength, GetAvrcpSongPos;
    v_i GetAvrcpElementAttrByIndex;
    v_paired GetPairedDeviceAt;
    v_v GPRSConnect, GPRSHandup;
    v_ib SetActiveDevice;
} f;

/* ---------------------------------------------------------------- text */

/* UTF-16 (from the DLL) -> UTF-8; tolerates NULL and bad pointers */
static const char *u8(const wchar_t *w, char *out, int size)
{
    int n = 0, k;
    out[0] = 0;
    if (!w || IsBadReadPtr(w, 2)) return out;
    for (k = 0; w[k] && k < 512 && n + 4 < size; k++) {
        unsigned c = w[k];
        if (c >= 0xFFF0) break;              /* the core pads names with U+FFF5 / U+FFFF */
        if (c < 0x80) out[n++] = (char)c;
        else if (c < 0x800) { out[n++] = (char)(0xC0 | c >> 6); out[n++] = (char)(0x80 | (c & 0x3F)); }
        else { out[n++] = (char)(0xE0 | c >> 12); out[n++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[n++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[n] = 0;
    return out;
}

static void w16(const char *s, wchar_t *out, int size)
{
    int n = 0;
    while (*s && n + 1 < size) out[n++] = (unsigned char)*s++;   /* numbers and ASCII only */
    out[n] = 0;
}

static void changed(void) { if (notify_window) PostMessageW(notify_window, WM_BT, 0, 0); }

static const unsigned char *addr_ok(const void *p) { return p && !IsBadReadPtr(p, 6) ? (const unsigned char *)p : NULL; }

/* ---------------------------------------------------------------- callbacks (argument order of RegisterCallBack) */

static void cb_power(int state) { plat_log("bt power %d", state); bt.power = state; changed(); }

static void cb_inquiry_add(int idx, const BYTE *addr, DWORD *cod)
{
    (void)cod;
    plat_log("bt search: found %d (%02X:%02X:%02X:..)", idx & 0xFF,
             addr_ok(addr) ? addr[0] : 0, addr_ok(addr) ? addr[1] : 0, addr_ok(addr) ? addr[2] : 0);
    if (addr_ok(addr)) bt_on_found(idx & 0xFF, addr);
    changed();
}

static void cb_inquiry_name(int idx, const wchar_t *name)
{
    char b[96];
    u8(name, b, sizeof b);
    plat_log("bt search: name %d \"%s\"", idx, b);
    bt_on_found_name(idx, b);
    changed();
}

/* The stack's own auto-reconnect (BTCore "MultiReconnect", started by SET_AUTO_RECONNECT 1, timer
 * 6 s) pages the last phone every 2-3 s for as long as it is not there (device log 2026-12-12:
 * hands-free state 2/1 flapping for minutes). While it pages, the module hardly listens, so the
 * ESP32 cannot reach us, and a search finds nothing. So the shell keeps it off and reconnects the
 * phone itself, with pauses (bt.c). SET_AUTO_RECONNECT 0 kills the timer, stops the reconnect
 * thread and is saved by BTCore in BTEnv.txt (AutoConnect=). The VW phone app may switch it on
 * again (it has its own BTAutoReconnect setting; assumption): when the phone starts connecting
 * without the shell asking, it is sent again, at most every 2 minutes. */
static unsigned own_connect_ms, stack_off_ms;
static int stack_off_sent;
static void stack_reconnect_off(const char *why)
{
    unsigned now = GetTickCount();
    if (!f.SetAutoReconnect) return;
    if (stack_off_sent && now - stack_off_ms < 120000) return;
    stack_off_sent = 1; stack_off_ms = now;
    f.SetAutoReconnect(0);
    plat_log("bt stack auto-reconnect off (%s)", why);
}
static void hold_auto_reconnect(int hold) { if (hold) stack_reconnect_off("search"); }
void btp_stack_reconnect_off(void) { stack_off_sent = 0; stack_reconnect_off("stack ready"); }

static void cb_inquiry_end(void) { plat_log("bt search: end"); hold_auto_reconnect(0); bt_on_search_end(); changed(); }
static void cb_pair_status(int status) { plat_log("bt pair status %d", status); bt_on_pair_result(status == 0); paired_refresh_at = GetTickCount() + 1500; changed(); }

static void cb_connected(int which, const wchar_t *name, const BYTE *addr, const BYTE *cod)
{
    plat_log("bt connected: which %d", which);
    char b[96];
    (void)cod;
    if ((which & 0xFF) == 4 || (which & 0xFF) == 15) {   /* wParam = profile (BTCore 0x1c7b8): SPP / PAN = the ESP32, not the phone */
        espbt_on_state(1, addr_ok(addr), GetTickCount());
        changed();
        return;
    }
    bt_on_connected(u8(name, b, sizeof b), addr_ok(addr));
    paired_refresh_at = GetTickCount() + 1000;
    changed();
}

static void cb_disconnected(int id, const BYTE *addr)
{
    plat_log("bt disconnected: id %d", id);
    if ((id & 0xFF) == 15 || espbt_is_esp_addr(addr_ok(addr))) {   /* the ESP32 went away, the phone is still there */
        if ((id & 0xFF) == 15 || pan_state != 3) espbt_on_state(0, NULL, GetTickCount());   /* another profile may end while PAN stays */
        changed();
        return;
    }
    if ((id & 0xFF) == 1 || (id & 0xFF) == 0) bt_on_disconnected();
    changed();
}

static void cb_deleted(int a, int b) { plat_log("bt deleted %d %d", a, b); paired_refresh_at = GetTickCount() + 500; changed(); }

/* The stack hands the whole list over in one call on our window thread: 108 contacts froze the screen for 2.4 s
 * (device log 2026-12-16). So: 12 at a time, the next ones when nobody is touching the screen. The next request
 * always starts behind what came, whatever the stack takes the second number for. */
#define PB_BATCH 12
static unsigned pb_next_at, pb_asked, pb_mark;         /* pb_asked: waiting for a batch since */
static int pb_from, pb_whole;                          /* pb_whole: batches do not work here, the old way */
static void pb_all_at_once(const char *why)
{
    plat_log("bt phonebook: %s, the whole list at once", why);
    pb_whole = 1; pb_next_at = 0; pb_asked = 0;
    pb_rows_total = 0; pb_batches = 0;
    bt_on_contacts_begin();
    if (f.GetPhoneBookDatas) f.GetPhoneBookDatas(0, pb_total);
}

static void pb_next(unsigned now)
{
    if (pb_asked && now - pb_asked > 8000) { pb_all_at_once("no answer to a part"); return; }
    if (!pb_next_at || (int)(now - pb_next_at) < 0 || now - ui.touch_ms < 1500) return;
    pb_next_at = 0;
    pb_from = (int)pb_rows_total;
    pb_asked = now | 1;
    if (f.GetPhoneBookDatas) f.GetPhoneBookDatas(pb_from, pb_from + PB_BATCH > pb_total ? pb_total : pb_from + PB_BATCH);
}

static void cb_pb_total(int total)
{
    plat_log("bt phonebook total %d (stored by BTCore)", total);
    pb_total = total; pb_rows_total = 0; pb_batches = 0;
    bt.pb_total = total; bt.pb_rows = 0;
    bt_on_contacts_begin();
    if (pb_total > BT_MAX_CONTACTS) pb_total = BT_MAX_CONTACTS;
    pb_asked = 0;
    if (total > 0 && f.GetPhoneBookDatas) {
        if (pb_whole) f.GetPhoneBookDatas(0, pb_total);
        else pb_next_at = GetTickCount() | 1;
    }
    else bt_on_contacts_end(1);
    changed();
}

/* one row = 12 CString, int count, 30 x (CString, CString); a CString is one pointer to its text */
typedef struct { const wchar_t *field[12]; int count; const wchar_t *pair[30][2]; } pb_row_t;

static void cb_pb_rows(int n, int temp, const pb_row_t *rows)
{
    static char text[12][96], a_txt[8][48], b_txt[8][48];
    int k, j;
    (void)temp;
    if (n < 0) n = 0;
    if (n > BT_MAX_CONTACTS) n = BT_MAX_CONTACTS;
    pb_batches++; pb_rows_total += n;
    bt.pb_rows = (int)pb_rows_total;
    if (pb_batches < 4 || n <= 0 || (int)pb_rows_total >= pb_total) plat_log("bt phonebook rows: batch %u with %d rows (temp %d), %u rows so far of %d", pb_batches, n, temp, pb_rows_total, pb_total);
    if (!rows || IsBadReadPtr(rows, (n ? n : 1) * sizeof *rows)) { plat_log("bt phonebook rows: bad pointer"); bt_on_contacts_end(0); changed(); return; }
    pb_asked = 0;
    if (n > 0 && !pb_whole) {                          /* does the stack really go on, or does it start again every time? */
        unsigned mark = 2166136261u;
        for (j = 0; j < 12; j++) { const wchar_t *w = rows[0].field[j]; for (k = 0; w && w[k] && k < 64; k++) mark = (mark ^ w[k]) * 16777619u; }
        if (rows[0].count > 0 && rows[0].pair[0][0]) for (k = 0; rows[0].pair[0][0][k] && k < 64; k++) mark = (mark ^ rows[0].pair[0][0][k]) * 16777619u;
        if (pb_batches == 1) pb_mark = mark;
        else if (mark == pb_mark) { pb_all_at_once("the same part twice"); return; }
    }
    if (n > 0 && pb_batches == 1) {   /* the shape of the first row, no content: which fields are filled, how many pairs */
        char shape[16];
        for (j = 0; j < 12; j++) shape[j] = rows[0].field[j] && rows[0].field[j][0] ? ((rows[0].field[j][0] >= L'0' && rows[0].field[j][0] <= L'9') || rows[0].field[j][0] == L'+' ? '9' : 'a') : '-';
        shape[12] = 0;
        plat_log("bt phonebook row 0 shape: fields %s, %d pairs", shape, rows[0].count);
    }
    for (k = 0; k < n && k < BT_MAX_CONTACTS; k++) {
        const pb_row_t *r = &rows[k];
        const char *fields[12], *a[8], *b[8];
        int pairs = r->count < 0 ? 0 : r->count > 8 ? 8 : r->count;
        for (j = 0; j < 12; j++) fields[j] = u8(r->field[j], text[j], sizeof text[j]);
        for (j = 0; j < pairs; j++) {
            a[j] = u8(r->pair[j][0], a_txt[j], sizeof a_txt[j]);
            b[j] = u8(r->pair[j][1], b_txt[j], sizeof b_txt[j]);
        }
        bt_on_contact(fields, pairs, a, b);
    }
    if (n > 0 && (int)pb_rows_total < pb_total) { pb_next_at = (GetTickCount() + 250) | 1; return; }
    bt_on_contacts_end(1);
    changed();
}

static void cb_pb_progress(const wchar_t *s, int progress)
{
    static int last = -100;
    (void)s;
    if (progress / 10 != last / 10 || progress < last) plat_log("bt phonebook download progress %d", progress);
    last = progress;
    bt.pb_progress = progress; changed();
}
static void cb_pb_done(int result) { plat_log("bt phonebook download done, result %d", result); if (f.GetPhoneBookTotal) f.GetPhoneBookTotal(); }

static void cb_log_total(int total)
{
    log_total = total > BT_MAX_LOG ? BT_MAX_LOG : total;
    log_next = 0;
    bt.log_count = 0;
    if (log_total > 0 && f.GetCallHistoryDataAt) f.GetCallHistoryDataAt(0, 0);   /* one at a time: the rows come by clipboard */
    else bt_on_calllog_end();
    changed();
}

static void cb_log_row(int type, const wchar_t *s1, const wchar_t *s2, const wchar_t *s3)
{
    char a[96], b[96], c[96];
    bt_on_calllog(type, u8(s1, a, sizeof a), u8(s2, b, sizeof b), u8(s3, c, sizeof c));
    log_next++;
    if (log_next < log_total && f.GetCallHistoryDataAt) f.GetCallHistoryDataAt(log_next, log_next);
    else bt_on_calllog_end();
    changed();
}

static void cb_pin_request(const wchar_t *name, const BYTE *addr, DWORD *cod)
{
    plat_log("bt pin request");
    char b[96];
    (void)addr; (void)cod;
    bt_on_pair_request(1, u8(name, b, sizeof b), "");
    changed();
}

static void cb_caller(const wchar_t *number, const wchar_t *name)
{
    plat_log("bt caller");
    char a[64], b[96];
    bt_on_caller(u8(number, a, sizeof a), u8(name, b, sizeof b));
    changed();
}

static void cb_ready(void)
{
    plat_log("bt ready (INITIAL_COMPLETE)");
    stack_complete = 1;
    /* what was asked for while the module was still starting is lost: ask again */
    if (!espbt.connected) { espbt.tries = 0; espbt.next_try_ms = GetTickCount() + 2000; }
    bt_on_ready();
    if (f.GetAllActiveDevice) f.GetAllActiveDevice();
    changed();
}

/* At power-on the module starts about 45 s after the system; the DLL says "ready" long before,
 * and connects asked for in between never happen (log 2026-12-16). When the shell alone is
 * restarted there is no INITIAL_COMPLETE: then the time since power-on decides. */
int btp_stack_settled(void) { return bt.available && bt.ready && (stack_complete || GetTickCount() > 60000); }


/* Track data: the DLL itself reads the core's AVRCP answer and keeps the element attributes in a
 * list (nfBT 0x15dd48, 16-byte entries {attr id, charset, length, CString text}).
 * GetAvrcpElementAttrCount() = number of entries; GetAvrcpElementAttrByIndex(i) hands entry i to
 * RegisterCallBack argument 48 as (id, charset, length, LPCWSTR text) (nfBT 0x104cc8, slot +0x68
 * filled from argument 48 at 0x1022b8, checked 2026-12-11). Only plain reads: no shared memory of
 * ours, which had broken the phone link. */
static void copy_s(char *d, size_t n, const char *src) { strncpy(d, src, n - 1); d[n - 1] = 0; }
static char at_title[96], at_artist[96], at_album[96];
static int at_len_ms = -1, at_last_count = -1;

static void cb_element_attr(int id, int charset, int len, const wchar_t *text)
{
    attr_cbs++;
    char b[96];
    (void)charset; (void)len;
    u8(text, b, sizeof b);
    if (id == 1) copy_s(at_title, sizeof at_title, b);
    else if (id == 2) copy_s(at_artist, sizeof at_artist, b);
    else if (id == 3) copy_s(at_album, sizeof at_album, b);
    else if (id == 7) at_len_ms = atoi(b);
}

static DWORD track_since;                              /* when this title came */
static void avrcp_read_attrs(void)
{
    int n, k;
    if (!f.GetAvrcpElementAttrCount || !f.GetAvrcpElementAttrByIndex) return;
    n = f.GetAvrcpElementAttrCount();
    if (n <= 0 || n > 16) { if (n != at_last_count) plat_log("bt track: %d attributes", n); at_last_count = n; return; }
    at_title[0] = at_artist[0] = at_album[0] = 0; at_len_ms = -1;
    for (k = 0; k < n; k++) f.GetAvrcpElementAttrByIndex(k);
    if (strcmp(at_title, bt.track_title)) track_since = GetTickCount();
    if (n != at_last_count || strcmp(at_title, bt.track_title) || strcmp(at_artist, bt.track_artist))
        plat_log("bt track: %d attributes, \"%s\" / \"%s\" / \"%s\" %d ms", n, at_title, at_artist, at_album, at_len_ms);
    at_last_count = n;
    if (at_title[0] || at_artist[0] || at_album[0]) bt_on_track(at_title, at_artist, at_album, at_len_ms);
}

/* only right after the phone's answer (event 17): these functions hand out the last answer for ever, and an old "paused"
 * turned every Play back (log 2026-12-19: no answer after 14:28:20, every press of Play sprang back) */
static void avrcp_read_status(void)
{
    static int was = -1, was_pos = -2, logged;
    int st, pos;
    if (!f.GetAvrcpSongState) return;
    DWORD now = GetTickCount();
    int expect = bt_position_ms(now), jump = 0;
    st = f.GetAvrcpSongState();
    if (f.GetAvrcpSongLength) {
        int l = f.GetAvrcpSongLength();
        if (l > 0) { jump = bt.track_len_ms > 0 && (l > bt.track_len_ms + 1500 || l < bt.track_len_ms - 1500); bt.track_len_ms = l; }
    }
    pos = f.GetAvrcpSongPos ? f.GetAvrcpSongPos() : -1;
    /* another length, or the time went back: a song was skipped in the middle. The title is asked at once, not only with
     * the next calm question (up to 18 s later): the title comes first, the cover after it */
    if (pos >= 0 && bt.play_state == 1 && expect - pos > 5000) jump = 1;
    if (jump && f.SendCmd_GetAvrcpElementAttr) {
        f.SendCmd_GetAvrcpElementAttr();
        avrcp_read_at = now + 600; track_since = now;
        plat_log("bt song: new song (length %d, position %d instead of %d): title asked", bt.track_len_ms, pos, expect);
    }
    if (st != was || pos != was_pos) {
        if (st != was || logged < 12) { plat_log("bt song: state %d, position %d, length %d ms", st, pos, bt.track_len_ms); logged++; }
        was = st; was_pos = pos;
    }
    if (st == 1 || st == 2) bt_on_play_state(st, pos);
}

/* The phone answers a question every few seconds, mostly with what is on the screen already: a new picture (74 ms of
 * work, more with the map) only when something of it changed */
static void avrcp_show(void)
{
    static unsigned shown;
    unsigned h = 2166136261u;
    const char *t[3], *p;
    int k;
    t[0] = bt.track_title; t[1] = bt.track_artist; t[2] = bt.track_album;
    for (k = 0; k < 3; k++) { for (p = t[k]; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u; h = (h ^ 1) * 16777619u; }
    h = (h ^ (unsigned)bt.track_len_ms) * 16777619u; h = (h ^ (unsigned)bt.play_state) * 16777619u; h = (h ^ (unsigned)bt.volume) * 16777619u;
    if (h != shown) { shown = h; changed(); }
}

static void cb_avrcp(int event, int lparam)
{
    static int logged;
    avrcp_events++;
    if (event == 0) {                                /* A2dpVol: low byte = volume (BTCore.exe 0x1fc9c) */
        static int told;
        if ((lparam & 255) != bt.volume && told < 200) { plat_log("bt music volume %d", lparam & 255); told++; }
        bt_on_volume(lparam & 255);
    } else if (logged < 40) { plat_log("bt avrcp event %d lparam %d", event, lparam); logged++; }
    avrcp_read_attrs();
    if (event == 17) avrcp_read_status();
    avrcp_show();
}

static void cb_a2dp_stream(int state)
{
    plat_log("bt a2dp stream %d", state);
    bt.streaming = state == 1;
    if (state == 1) bt_set_play(1);
    if (bt.a2dp && (int)(avrcp_poll_at - GetTickCount()) > 300) avrcp_poll_at = GetTickCount() + 300;      /* a new song, a pause: ask what plays */
    changed();
}
static void cb_mute_state(int state) { bt.muted = state != 0; changed(); }

static void cb_device_state(int profile, const BYTE *addr, int state)
{
    { const BYTE *a = addr_ok(addr);
      if ((profile & 0xFF) == 15) {
          pan_set_profile_state(state & 0xFF);
          plat_log("bt PAN profile state %d", state & 0xFF);
          espbt_on_state((state & 0xFF) == 3, a, GetTickCount());
          changed();
          return;
      } else if (a) plat_log("bt profile %d state %d (%02X:%02X:%02X:..)", profile, state, a[0], a[1], a[2]);
      else   plat_log("bt profile %d state %d", profile, state); }
    if ((profile & 0xFF) == 4) { espbt_on_state((state & 0xFF) >= 3, addr_ok(addr), GetTickCount()); changed(); return; }
    /* hands-free "connecting" the shell did not ask for = the stack's auto-reconnect is on again */
    if ((profile & 0xFF) == 1 && (state & 0xFF) == 2 && GetTickCount() - own_connect_ms > 15000)
        stack_reconnect_off("phone paged without the shell asking");
    bt_on_profile(profile & 0xFF, addr_ok(addr), state & 0xFF, GetTickCount());
    if ((profile & 0xFF) == 2 && (state & 0xFF) >= 3 && f.SendCmd_SetAvrcpNotification) {
        f.SendCmd_SetAvrcpNotification(0x01, 0);       /* playback status changed */
        f.SendCmd_SetAvrcpNotification(0x02, 0);       /* track changed */
    }
    changed();
}

static void cb_all_active(int n, const BYTE *profiles, const BYTE (*addrs)[6])
{
    plat_log("bt active profiles: %d", n);
    int k;
    n &= 0xFF;
    if (!profiles || IsBadReadPtr(profiles, 14) || n > 14) return;
    for (k = 0; k < n; k++) {
        const unsigned char *a = addrs && !IsBadReadPtr(addrs, 6 * 14) ? addrs[k] : NULL;
        if (profiles[k] == 4) espbt_on_state(1, a, GetTickCount());
        else if (profiles[k] == 15) { pan_set_profile_state(3); espbt_on_state(1, a, GetTickCount()); }
        else bt_on_profile(profiles[k], a, 3, GetTickCount());
    }
    changed();
}

static void cb_ssp_value(int a, const BYTE *addr, int value, const wchar_t *name, const BYTE *x)
{
    char b[96], code[12];
    (void)a; (void)addr; (void)x;
    sprintf(code, "%06d", value % 1000000);
    plat_log("bt ssp confirm request (code shown)");
    bt_on_pair_request(2, u8(name, b, sizeof b), code);
    changed();
}

/* SPP data from the ESP32 (docs/architecture.md): BTCore posts one message per byte into the DLL's
 * buffer, then SPP_DATA(len); the DLL calls argument 33 as (len, buffer) (nfBT 0x10cac8,
 * slot +0x54 = argument 33 at 0x102200, BTCore 0x202a0). platform_ce.c decides whether the
 * bytes go to esplink (esp_port=bt). */
void esp_bt_bytes(const char *bytes, int n);

static void cb_spp_data(int len, const BYTE *buf)
{
    if (len <= 0 || len > 0x400 || !buf || IsBadReadPtr(buf, len)) return;
    if (!espbt.connected) espbt_on_state(1, NULL, GetTickCount());   /* data proves the link */
    espbt.rx_bytes += len; espbt.rx_chunks++;
    if (espbt.rx_chunks <= 3) plat_log("bt spp: %d bytes in", len);
    esp_bt_bytes((const char *)buf, len);
    changed();
}

/* DUN debug test (docs/architecture.md): BTCore reports the module's DUN client state (ind 0xA8 -> DUN_STATE);
 * at state 3 it opens VSP8: and pipes the dial-up data to COM12 (BTCore 0x2a760, 0x29fac) */
static void cb_dun_state(int state) { plat_log("dun: state %d%s", state, state == 3 ? " (connected: BTCore opens VSP8:/COM12)" : ""); changed(); }
static void cb_ras_status(int status) { plat_log("dun: RAS connect status %d", status); }
static void cb_ras_hangup(int status) { plat_log("dun: RAS hang-up response %d", status); }

static void cb_signal(int dev, int level) { (void)dev; bt.signal = level; changed(); }
static void cb_roam(int dev, int level) { (void)dev; bt.roaming = level; }
static void cb_battery(int dev, int level) { (void)dev; bt.battery = level; changed(); }
static void cb_audio_transfer(int state) { plat_log("bt audio transfer %d", state); (void)state; changed(); }
/* BTCore ends (it crashed, its watchdog starts it again): nobody reports the end of the PAN link then. Without this the
 * shell kept "connected" for ever and never asked for a new link (device log 2026-12-19) */
static void cb_core_closing(int x)
{
    plat_log("bt core closing");
    (void)x;
    bt.available = 0; bt.ready = 0; bt.streaming = 0;
    pan_set_profile_state(0);
    espbt_on_state(0, NULL, GetTickCount());
    core_check_at = GetTickCount() + 5000;
    changed();
}

/* ---------------------------------------------------------------- set-up */

typedef void (*reg_fn)(void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *, void *);

static FARPROC get(const wchar_t *name) { return GetProcAddressW(nf, name); }

/* ---- nfVR.dll (docs/architecture.md 4): the phone's voice recognition over hands-free (HFP AT+BVRA). BTCore reports the
 * state as WM_NFORE_UI_VR_STATE with 1 = on, 0 = off (BTCore 0x1e47c: byte 0 "VR State Off", 1 "VR State On").
 * VRState(n) posts WM_NFORE_CORE_VR_STATE with n; 1 = on and 0 = off for sending is an assumption by analogy.
 * RegisterCallBack stores (error, state, voice path, mic volume) (nfVR 0x10001310). */
static HMODULE vr;
static void (*vr_state)(int);
static void vr_cb_error(int e) { plat_log("siri: request error %d", e); }
static void vr_cb_state(int s) { ui_siri_state(s == 1); }
static void vr_cb_path(int a, int b) { plat_log("siri: voice path %d %d", a, b); }
static void vr_cb_mic(int a, int b) { (void)a; (void)b; }

static void vr_load(void)
{
    typedef void (*reg4_fn)(void *, void *, void *, void *);
    reg4_fn reg;
    if (vr) return;
    vr = LoadLibraryW(L"\\My Flash Disk\\BT\\nfVR.dll");
    if (!vr) { plat_log("siri: nfVR.dll not loaded (%lu)", (unsigned long)GetLastError()); return; }
    reg = (reg4_fn)GetProcAddressW(vr, L"RegisterCallBack");
    vr_state = (void (*)(int))GetProcAddressW(vr, L"VRState");
    if (reg) reg((void *)vr_cb_error, (void *)vr_cb_state, (void *)vr_cb_path, (void *)vr_cb_mic);
    plat_log("siri: nfVR.dll loaded%s", vr_state ? "" : ", no VRState");
}

/* microphone (docs/architecture.md 4, 8.2): the phone app sets the gain (MicroGain 15 of 10..31, UserSettings) and one DSP
 * word with SetDspParam (default 0x6702: noise suppression level 1 of 0..3 in bits 15:14, double talk 1, mic
 * downlink on). We set them again at each call start: gain over nfVR MicVol (module cmd 0x33), the word over nfBT
 * SetDspParam (cmd 0x5E). When the phone app sends its own values is not traced (assumption: at its start). */
void btp_mic_apply(int always)
{
    static const int gain[4] = { 15, 12, 19, 24 }, ns[4] = { 1, 2, 3, 0 };
    int g = settings.mic_level & 3, n = settings.mic_ns & 3;
    BOOL (*dsp)(int) = nf ? (BOOL (*)(int))get(L"SetDspParam") : NULL;
    void (*mic)(int);
    vr_load();
    mic = vr ? (void (*)(int))GetProcAddressW(vr, L"MicVol") : NULL;
    if (always || g) { if (mic) mic(gain[g]); }
    if (always || n) { if (dsp) dsp((0x6702 & 0x3FFF) | (ns[n] << 14)); }
    plat_log("mic: gain %d, noise filter %d%s%s", gain[g], ns[n], mic ? "" : " (no MicVol)", dsp ? "" : " (no SetDspParam)");
}

void btp_voice(int on)
{
    vr_load();
    plat_log("siri: %s asked", on ? "start" : "stop");
    if (vr_state) vr_state(on ? 1 : 0);
    btp_sound_claim(on);                 /* the car radio switches to us, as for a call */
}

int bt_ce_start(HWND window)
{
    void *cb[59];
    reg_fn reg;
    notify_window = window;
    if (!FindWindowW(NULL, L"BTCore")) { plat_log("bt: BTCore not running yet"); return -1; }   /* retried from bt_ce_tick */
    nf = LoadLibraryW(L"\\My Flash Disk\\BT\\nfBT.dll");
    if (!nf) { plat_log("bt: nfBT.dll not loaded (%lu)", (unsigned long)GetLastError()); return -1; }
    reg = (reg_fn)get(L"RegisterCallBack");
    if (!reg) { FreeLibrary(nf); nf = NULL; plat_log("bt: no RegisterCallBack"); return -1; }
    plat_log("bt: nfBT.dll loaded, callbacks registered");
    vr_load();                           /* on this thread too: its events arrive here */

#define GET(name) f.name = (void *)get(L ## #name)
    GET(PowerOn); GET(Answer); GET(Reject); GET(Terminate); GET(ReDial); GET(GetPhoneBookTotal);
    GET(GetCallHistoryTotal); GET(GetAllActiveDevice); GET(SendCmd_GetAvrcpSongInfo); GET(SendCmd_GetAvrcpElementAttr);
    GET(Dial); GET(SetPinCode); GET(DTMF); GET(Mute); GET(AudioTransfer); GET(GetPhoneBookDownLoad);
    GET(CallHistoryDownload); GET(DeletePairedDeviceAt); GET(InquiryDevice); GET(PairRemoteDevice);
    GET(SSPconfirmation); GET(SetVisibility); GET(GetPhoneBookDatas); GET(GetCallHistoryDataAt);
    GET(EstablishSLCPairedDeviceAt); GET(SendCmd_SetAvrcpNotification); GET(AVRCPCmd); GET(Disconnect);
    GET(GetPairedDeviceTotal); GET(GetPairedDeviceAt);
    GET(GetAvrcpElementAttrCount); GET(GetAvrcpElementAttrByIndex); GET(GetAvrcpSongState);
    GET(GetAvrcpSongLength); GET(GetAvrcpSongPos); GET(SppSend); GET(SetAutoReconnect);
    GET(GPRSConnect); GET(GPRSHandup); GET(SetActiveDevice);
#undef GET

    memset(cb, 0, sizeof cb);
    cb[2] = cb_power;          cb[6] = cb_inquiry_add;   cb[7] = cb_inquiry_name;  cb[8] = cb_inquiry_end;
    cb[9] = cb_pair_status;    cb[10] = cb_connected;    cb[11] = cb_disconnected; cb[12] = cb_deleted;
    cb[14] = cb_pb_total;      /* 15 (one row by value) stays NULL: the DLL skips it */
    cb[16] = cb_pb_rows;       cb[17] = cb_pb_progress;  cb[18] = cb_pb_done;
    cb[20] = cb_log_total;     cb[21] = cb_log_row;      cb[23] = cb_pin_request;  cb[24] = cb_caller;
    cb[33] = cb_spp_data;
    cb[32] = cb_dun_state;     cb[35] = cb_ras_status;   cb[37] = cb_ras_hangup;
    cb[29] = cb_ready;         cb[30] = cb_avrcp;        cb[31] = cb_a2dp_stream;  cb[36] = cb_mute_state;
    cb[48] = cb_element_attr;
    cb[41] = cb_device_state;  cb[44] = cb_all_active;   cb[52] = cb_ssp_value;
    cb[54] = cb_signal;        cb[55] = cb_roam;         cb[56] = cb_battery;      cb[57] = cb_audio_transfer;
    cb[58] = cb_core_closing;
    reg(cb[0], cb[1], cb[2], cb[3], cb[4], cb[5], cb[6], cb[7], cb[8], cb[9], cb[10], cb[11], cb[12], cb[13], cb[14], cb[15], cb[16], cb[17], cb[18], cb[19], cb[20], cb[21], cb[22], cb[23], cb[24], cb[25], cb[26], cb[27], cb[28], cb[29], cb[30], cb[31], cb[32], cb[33], cb[34], cb[35], cb[36], cb[37], cb[38], cb[39], cb[40], cb[41], cb[42], cb[43], cb[44], cb[45], cb[46], cb[47], cb[48], cb[49], cb[50], cb[51], cb[52], cb[53], cb[54], cb[55], cb[56], cb[57], cb[58]);

    bt.available = 1;
    /* the stack was started long before us: it is ready, ask what is connected */
    bt_on_ready();
    if (f.GetAllActiveDevice) f.GetAllActiveDevice();
    paired_refresh_at = GetTickCount() + 300;
    return 0;
}

static void read_paired(void)
{
    static char names[BT_MAX_PAIRED][48], addrs[BT_MAX_PAIRED][18];
    wchar_t name[256], addr[256];
    BYTE cod[16];
    int n, k;
    if (!f.GetPairedDeviceTotal || !f.GetPairedDeviceAt) return;
    n = f.GetPairedDeviceTotal();
    if (n < 0) n = 0;
    if (n > BT_MAX_PAIRED) n = BT_MAX_PAIRED;
    for (k = 0; k < n; k++) {
        name[0] = addr[0] = 0;
        f.GetPairedDeviceAt(k, name, addr, cod);
        u8(name, names[k], sizeof names[k]);
        u8(addr, addrs[k], sizeof addrs[k]);
    }
    bt_on_paired(n, (const char (*)[48])names, (const char (*)[18])addrs);
    changed();
}

void bt_ce_tick(void)
{
    DWORD now = GetTickCount();
    if (!nf) {          /* at boot the shell is up before BTCore: keep trying every 3 s */
        static DWORD next;
        if (notify_window && (int)(now - next) >= 0) { next = now + 3000; bt_ce_start(notify_window); }
        return;
    }
    pb_next(now);
    if (paired_refresh_at && (int)(now - paired_refresh_at) >= 0) { paired_refresh_at = 0; read_paired(); }
    if (core_check_at && (int)(now - core_check_at) >= 0 && FindWindowW(NULL, L"BTCore")) {
        core_check_at = 0;                                 /* the watchdog restarted BTCore */
        bt.available = 1;
        if (f.PowerOn) f.PowerOn();
    }
    /* metadata: poll the play status while music runs (notifications alone are not reliable). Every question goes over the
     * same radio as the music, so in the middle of a song only the time every 6 s, and the title every third time; a new
     * stream, an event or a button asks at once (cb_a2dp_stream, cb_avrcp, btp_track_soon) */
    if ((bt.a2dp || bt.streaming || bt.play_state == 1) && (int)(now - avrcp_poll_at) >= 0) {
        int near_end = bt.track_len_ms > 0 && bt_position_ms(now) > bt.track_len_ms - 3000;
        int calm = bt.track_title[0] && bt.track_len_ms > 0 && bt.streaming && !near_end && now - track_since > 8000;
        avrcp_poll_at = now + (near_end ? 1000 : calm ? 6000 : 2000);
        avrcp_read_at = now + 600;            /* and read the answer even if no event announces it */
        avrcp_polls++;
        plat_phase("bt avrcp ask");
        if (f.SendCmd_GetAvrcpSongInfo) f.SendCmd_GetAvrcpSongInfo();
        if (f.SendCmd_GetAvrcpElementAttr && (!calm || avrcp_polls % 3 == 0)) f.SendCmd_GetAvrcpElementAttr();   /* title changes too */
        if (avrcp_polls <= 3 || avrcp_polls % 15 == 0)
            plat_log("bt avrcp: ask #%u (a2dp %d stream %d play %d), events so far %u, attribute callbacks %u, functions %s%s%s",
                     avrcp_polls, bt.a2dp, bt.streaming, bt.play_state, avrcp_events, attr_cbs,
                     f.SendCmd_GetAvrcpElementAttr ? "ask " : "NO-ask ", f.GetAvrcpElementAttrCount ? "count " : "NO-count ",
                     f.GetAvrcpElementAttrByIndex ? "byindex" : "NO-byindex");
    }
    if (avrcp_read_at && (int)(now - avrcp_read_at) >= 0) {
        avrcp_read_at = 0;
        plat_phase("bt avrcp read");
        avrcp_read_attrs();
        avrcp_show();
    }
    plat_phase("bt tick");
    bt_tick(now);
}

/* ---------------------------------------------------------------- requests (bt.h) */

void btp_track_soon(void) { avrcp_poll_at = GetTickCount() + 400; }      /* next / previous pressed */
void btp_dial(const char *number) { wchar_t w[40]; w16(number, w, 40); if (f.Dial) f.Dial(w); }
void btp_answer(void) { if (f.Answer) f.Answer(); }
void btp_reject(void) { if (f.Reject) f.Reject(); }
void btp_hangup(void) { if (f.Terminate) f.Terminate(); }
void btp_redial(void) { if (f.ReDial) f.ReDial(); }
void btp_dtmf(char c) { if (f.DTMF) f.DTMF(c); }
void btp_mute(int on) { if (f.Mute) f.Mute(on); }
void btp_audio_to_phone(int on) { if (f.AudioTransfer) f.AudioTransfer(on ? 0 : 1); }   /* 0 = to phone 🟡 */
/* BTCore 0x38aec: 0 = start, 254 = stop and keep, 255 = stop and throw away; every other value is
 * ignored without an answer (we sent 1 until 2026-12-16: "no answer for 120 s" each time) */
void btp_phonebook_download(void) { plat_log("bt phonebook: download from the phone asked (%s)", f.GetPhoneBookDownLoad ? "ok" : "function missing"); if (f.GetPhoneBookDownLoad) f.GetPhoneBookDownLoad(0); }
void btp_phonebook_read(void) { plat_log("bt phonebook: stored list asked"); if (f.GetPhoneBookTotal) f.GetPhoneBookTotal(); }
void btp_calllog_download(void) { if (f.GetCallHistoryTotal) f.GetCallHistoryTotal(); }
void btp_connect(int index, int profile) { own_connect_ms = GetTickCount(); if (f.EstablishSLCPairedDeviceAt) f.EstablishSLCPairedDeviceAt(index, profile); }
void btp_disconnect(const unsigned char addr[6]) { BYTE a[6]; memcpy(a, addr, 6); if (f.Disconnect) f.Disconnect(0, a); }
void btp_forget(int index) { if (f.DeletePairedDeviceAt) f.DeletePairedDeviceAt(index); }
void btp_search(int on)
{
    plat_log("bt search: %s", on ? "start" : "stop");
    /* the argument is inverted: 0 starts, 1 stops. The module command is "00 1C 10" for a start
     * and "01 05 06" for a stop (docs/system/bluetooth.md), and the device log of 2026-12-12 shows
     * devices only right after a call with 0, while every call with 1 "ended" after 2.5 s empty */
    if (on) hold_auto_reconnect(1);
    if (f.InquiryDevice) f.InquiryDevice(on ? 0 : 1);
    if (!on) hold_auto_reconnect(0);
}
void btp_pair(int index) { if (f.PairRemoteDevice) f.PairRemoteDevice(index); }
void btp_pair_reply(int kind, int accept)
{
    if (kind == 2) { if (f.SSPconfirmation) f.SSPconfirmation(accept); }
    else if (f.SetPinCode) f.SetPinCode(accept ? L"0000" : L"reject");
}
/* BTCore passes the value straight to module command 0x17 and accepts 0..3 (more = 0); at start-up
 * it sends 3 or the stored "Visibility" value. Read as HCI scan modes (assumption, not proven):
 * 1 = discoverable only, 2 = connectable only, 3 = both, 0 = neither. With 0 or 1 nobody can
 * connect to the unit, the ESP32 included, so "off" means connectable but not discoverable. */
void btp_visible(int on)
{
    int mode = on ? 3 : 2;
    plat_log("bt: visibility mode %d (%s)", mode, on ? "discoverable + connectable" : "connectable only");
    if (f.SetVisibility) f.SetVisibility(mode);
}
void btp_avrcp(int cmd) { if (f.AVRCPCmd) f.AVRCPCmd(cmd, 0, 0); avrcp_poll_at = GetTickCount() + 600; }
/* a call must claim the radio (type 0, prio 1 like the stock phone app); while the stock phone
 * app runs it does that itself, so we stay quiet */
void appcom_send29(int prio, int type, int released, int source);
void btp_sound_claim(int call_active)
{
    if (FindWindowW(NULL, L"PhoneApplication") || FindWindowW(L"PhoneApplication", NULL)) return;
    appcom_send29(1, 0, call_active ? 0 : 1, -1);
}

void btp_refresh_paired(void)
{
    if (f.GetPairedDeviceAt) { wchar_t a[4], b[4]; BYTE c[4]; f.GetPairedDeviceAt(0xFF, a, b, c); }
    paired_refresh_at = GetTickCount() + 800;
}

/* ---------------------------------------------------------------- SPP link to the ESP32 (espbt.h) */

/* (SPP never worked between the two: docs/architecture.md; kept for reference) */
/* one esplink line out: SppSend takes < 256 bytes and BTCore wraps the length at 254, so the
 * line goes in pieces of ESPBT_CHUNK. Each piece is ~len+2 posted messages (nfBT 0x1030a0);
 * posted from one thread they keep their order. 0 = not sent (no link or no DLL). */
int btp_spp_send(const char *data, int length)
{
    int off = 0, n;
    if (!f.SppSend || !espbt.connected) return 0;
    while ((n = espbt_chunk(length, off)) > 0) {
        f.SppSend(n, (BYTE *)(data + off));
        off += n;
        espbt.tx_chunks++;
    }
    espbt.tx_bytes += length;
    if (espbt.tx_chunks <= 3) plat_log("bt spp: %d bytes out", length);
    return 1;
}

static int pan_prepare(void);
static int find_module(BYTE addr6[6]);

/* from the 500 ms timer while esp_port=bt: ask for a PAN link (cmd 0x25 profile 15 through
 * EstablishSLCPairedDeviceAt) to the paired device called MS-ESP32…, then espnet talks TCP over it.
 * Needs the patched PhoneApplication.exe (docs/architecture.md). Not during a call. */
void btp_link_tick(unsigned now, int call_active)
{
    static char names[BT_MAX_PAIRED][48], addrs[BT_MAX_PAIRED][18];
    wchar_t name[256], addr[256];
    BYTE cod[16];
    int n, k, pick = -1;
    espnet_start(ESPNET_HOST, ESPNET_PORT, pan_prepare);
    if (pan_probe_running || !btp_stack_settled()) return;       /* the test page connects by itself */
    if (!nf || !f.EstablishSLCPairedDeviceAt || !f.GetPairedDeviceTotal || !f.GetPairedDeviceAt) return;
    if (espnet_connected()) { if (!espbt.connected) { espbt_on_state(1, NULL, now); changed(); } espnet_failures(1); }      /* data proves the link */
    else if (espbt.connected && espnet_failures(0) >= 4) {       /* "connected", but nobody answers: ask for the link again, TCP goes on trying */
        plat_log("bt link: no answer over the PAN link %d times, connecting again", espnet_failures(1));
        espbt_on_state(0, NULL, now);
        changed();
    }
    {
        int held = espbt.held, go = espbt_should_try(now, call_active, bt.streaming);
        if (espbt.held && !held) plat_log("bt link: music plays, waiting for a pause before the next attempt");
        if (!go) return;
    }
    n = f.GetPairedDeviceTotal();
    if (n < 0) n = 0;
    if (n > BT_MAX_PAIRED) n = BT_MAX_PAIRED;
    for (k = 0; k < n; k++) {
        name[0] = addr[0] = 0;
        f.GetPairedDeviceAt(k, name, addr, cod);
        u8(name, names[k], sizeof names[k]);
        u8(addr, addrs[k], sizeof addrs[k]);
        if (pick < 0 && bt_is_module(names[k], addrs[k])) pick = k;     /* by name, or by the remembered address */
    }
    if (pick < 0) { if (espbt.tries <= 1) plat_log("bt link: no paired ESP32 (name " ESPBT_NAME "... or the remembered address)"); return; }
    plat_log("bt link: PAN to paired device %d (attempt %d)", pick, espbt.tries);
    {
        BYTE a[6];
        if (find_module(a) >= 0 && f.SetActiveDevice) f.SetActiveDevice(15, a);
    }
    f.EstablishSLCPairedDeviceAt(pick, 15);
}

/* ---------------------------------------------------------------- DUN debug test */

/* index of the paired ESP32 in the stack's list, -1 if none; addr gets its 6 bytes */
static int find_module(BYTE addr6[6])
{
    wchar_t name[256], addr[256];
    char n8[48], a8[40];
    BYTE cod[16];
    int n, k;
    if (!nf || !f.GetPairedDeviceTotal || !f.GetPairedDeviceAt) return -1;
    n = f.GetPairedDeviceTotal();
    for (k = 0; k < n && k < BT_MAX_PAIRED; k++) {
        name[0] = addr[0] = 0;
        f.GetPairedDeviceAt(k, name, addr, cod);
        u8(name, n8, sizeof n8); u8(addr, a8, sizeof a8);
        if (bt_is_module(n8, a8)) {
            /* the stack's text is not always "AA:BB:..": take the hex digits only */
            const char *p = a8; int j = 0, hi = -1;
            memset(addr6, 0, 6);
            for (; *p && j < 6; p++) {
                int d = *p >= '0' && *p <= '9' ? *p - '0' : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10 :
                        *p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;
                if (d < 0) continue;
                if (hi < 0) hi = d; else { addr6[j++] = (BYTE)(hi * 16 + d); hi = -1; }
            }
            if (j < 6) {
                plat_log("bt test: paired address not understood (%d hex pairs)", j);
                return -1;
            }
            return k;
        }
    }
    return -1;
}

static int pan_tcp_check(int *wsa_error)
{
    SOCKET s;
    struct sockaddr_in target, local;
    fd_set wfds;
    struct timeval tv;
    u_long nonblocking = 1;
    int rc, err = 0, len = sizeof err, addr_len = sizeof local;
    int timeout = 2000, sent = 0, n;
    unsigned long local_ip;
    char reply[32];
    static const char request[] = "PING\n";

    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { *wsa_error = WSAGetLastError(); return 0; }
    memset(&target, 0, sizeof target);
    target.sin_family = AF_INET;
    target.sin_port = htons(8097);
    target.sin_addr.s_addr = inet_addr("192.168.100.1");
    if (ioctlsocket(s, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        *wsa_error = WSAGetLastError(); closesocket(s); return 0;
    }
    rc = connect(s, (struct sockaddr *)&target, sizeof target);
    if (rc == SOCKET_ERROR) {
        err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            *wsa_error = err; closesocket(s); return 0;
        }
        FD_ZERO(&wfds); FD_SET(s, &wfds);
        tv.tv_sec = 2; tv.tv_usec = 0;
        rc = select(0, NULL, &wfds, NULL, &tv);
        if (rc <= 0) {
            *wsa_error = rc == 0 ? WSAETIMEDOUT : WSAGetLastError();
            closesocket(s); return 0;
        }
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len) == SOCKET_ERROR || err) {
            *wsa_error = err ? err : WSAGetLastError(); closesocket(s); return 0;
        }
    }
    nonblocking = 0;
    ioctlsocket(s, FIONBIO, &nonblocking);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof timeout);
    if (getsockname(s, (struct sockaddr *)&local, &addr_len) == SOCKET_ERROR) {
        *wsa_error = WSAGetLastError(); closesocket(s); return 0;
    }
    local_ip = ntohl(local.sin_addr.s_addr);
    if ((local_ip & 0xFFFFFF00UL) != 0xC0A86400UL) {
        *wsa_error = 0; closesocket(s); return 0;
    }
    while (sent < (int)sizeof request - 1) {
        n = send(s, request + sent, (int)sizeof request - 1 - sent, 0);
        if (n <= 0) { *wsa_error = WSAGetLastError(); closesocket(s); return 0; }
        sent += n;
    }
    n = recv(s, reply, sizeof reply - 1, 0);
    if (n == SOCKET_ERROR) { *wsa_error = WSAGetLastError(); closesocket(s); return 0; }
    reply[n > 0 ? n : 0] = 0;
    closesocket(s);
    if (n < 8 || memcmp(reply, "MSPAN-OK", 8)) { *wsa_error = 0; return 0; }
    *wsa_error = 0;
    return 1;
}

/* espnet's thread, before every connect: is there an address in the ESP32's network? Asks DHCP
 * at once and after 4 s, after 7 s without an answer a fixed address is used. Until 2026-12-19 the adapter's number was only
 * known after the test page had run: nothing was ever asked here, and the link waited 70 - 300 s for Windows. */
static int pan_prepare(void)
{
    static DWORD since, renewed;
    DWORD now = GetTickCount();
    if (pan_probe_running) return 0;                 /* the test page does the same right now */
    if (pan_has_dhcp_address()) {
        if (since) plat_log("pan address: there after %lu ms (%s)", (unsigned long)(now - since), pan_static_context ? "fixed" : "DHCP");
        since = 0;
        return 1;
    }
    if (!since || now - renewed > 60000) { since = now | 1; renewed = now; pan_renew_dhcp(); return 0; }
    if (now - since > 7000) {
        since = now | 1;
        pan_static_ip(0);
        return pan_static_ip(1);
    }
    if (now - renewed > 4000) { renewed = now; pan_renew_dhcp(); }
    return 0;
}

static DWORD WINAPI pan_probe_thread(LPVOID unused)
{
    DWORD wait_result;
    DWORD dhcp_start;
    int i, wsa_error = 0, ok = 0, has_dhcp = 0, mode = pan_test_mode;
    (void)unused;
    wait_result = WaitForSingleObject(pan_profile_event, 45000);
    if (wait_result == WAIT_OBJECT_0 && pan_profile_seen && pan_state == 3) {
        pan_test_result = 2;
        dhcp_start = GetTickCount();
        if (!pan_has_dhcp_address()) pan_renew_dhcp();
        pan_log_adapters("profile-active");
        for (i = 0; i < 30; i++) {
            /* asked again every 8 s; after 20 s without an answer a fixed address */
            if (i == 8 || i == 16) pan_renew_dhcp();
            if (i == 20 && pan_state == 3) pan_static_ip(1);
            if (pan_has_dhcp_address()) {
                has_dhcp = 1;
                plat_log("pan dhcp wait: address there after %lu ms; PAN state %d",
                         (unsigned long)(GetTickCount() - dhcp_start), pan_state);
                break;
            }
            pan_log_adapters("dhcp-wait");
            plat_log("pan dhcp wait: no lease after %lu ms; PAN state %d",
                     (unsigned long)(GetTickCount() - dhcp_start), pan_state);
            if (pan_state != 3) {
                plat_log("pan dhcp wait stopped: profile left active state (%d)", pan_state);
                break;
            }
            Sleep(1000);
        }
        pan_log_adapters("dhcp-result");
        if (has_dhcp) {
            pan_test_result = 3;
            plat_log("pan address test ok: GRM_Miniport1 is in 192.168.100.0/24 (%s)",
                     pan_static_context ? "fixed address, no DHCP" : "DHCP");
        } else {
            plat_log("pan dhcp test failed: no DHCP address; profile state %d", pan_state);
        }
        if (has_dhcp) {                  /* test 1 goes on to the data check: one tap shows everything */
            for (i = 0; i < 5; i++) {
                if (pan_tcp_check(&wsa_error)) { ok = 1; break; }
                Sleep(1000);
            }
            pan_log_adapters("tcp-result");
            if (ok) {
                pan_test_result = 4;
                plat_log("pan tcp test ok: MSPAN-OK from 192.168.100.1:8097");
            } else {
                plat_log("pan tcp test failed: profile state %d, WSA error %d",
                         pan_state, wsa_error);
            }
        }
    } else if (wait_result == WAIT_OBJECT_0 && pan_profile_seen) {
        pan_log_adapters("profile-dropped");
        plat_log("pan test failed: profile dropped before DHCP request (state %d)", pan_state);
    } else {
        pan_log_adapters("profile-timeout");
        plat_log("pan test failed: no active PAN profile within 45 s (state %d, wait %lu)",
                 pan_state, (unsigned long)wait_result);
    }
    if ((mode == PAN_TEST_DHCP && !has_dhcp) ||
        (mode == PAN_TEST_TCP && (!has_dhcp || !ok)) ||
        wait_result != WAIT_OBJECT_0 || !pan_profile_seen)
        pan_test_result = -1;
    if (pan_state != 3) pan_static_ip(0);
    InterlockedExchange(&pan_probe_running, 0);
    changed();
    return 0;
}

static const char *btp_pan_start(int mode)
{
    static char dhcp_msg[] = "PAN 1 DHCP gestartet";
    static char tcp_msg[] = "PAN 2 TCP gestartet";
    BYTE a[6];
    int k;
    HANDLE thread;
    if (!btp_stack_settled()) {
        plat_log("pan test %d blocked: Bluetooth stack not ready (available=%d ready=%d)",
                 mode, bt.available, bt.ready);
        return "Bluetooth startet";
    }
    k = find_module(a);
    if (k < 0 || !f.EstablishSLCPairedDeviceAt) {
        plat_log("pan test %d: no paired ESP32 or connect function", mode);
        return "ESP32 nicht gekoppelt";
    }
    if (InterlockedCompareExchange(&pan_probe_running, 1, 0))
        return "PAN-Test l\xE4uft";
    if (!pan_profile_event) pan_profile_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!pan_profile_event) {
        pan_probe_running = 0;
        pan_test_result = -1;
        plat_log("pan test %d: event creation failed (%lu)", mode, (unsigned long)GetLastError());
        return "PAN-Testfehler";
    }
    ResetEvent(pan_profile_event);
    pan_test_mode = mode;
    if (pan_state == 3) {
        /* the link of the last test is still up: the stack reports no second "connected", so waiting
         * for one ran into the 45 s limit (test 2 after a good test 1, 2026-12-16) */
        pan_profile_seen = 1;
        pan_test_result = 2;
        SetEvent(pan_profile_event);
        plat_log("pan test %d: link is still up, using it", mode);
    } else {
        pan_static_ip(0);                /* a leftover of the last test would look like a success */
        pan_state = 2;
        pan_profile_seen = 0;
        pan_test_result = 1;
        pan_log_adapters("before-connect");
        if (f.SetActiveDevice) f.SetActiveDevice(15, a);
        plat_log("pan test %d: request paired ESP32 with profile 15", mode);
        f.EstablishSLCPairedDeviceAt(k, 15);
    }
    thread = CreateThread(NULL, 0, pan_probe_thread, NULL, 0, NULL);
    if (!thread) {
        pan_probe_running = 0;
        pan_test_result = -1;
        plat_log("pan test %d: probe thread creation failed (%lu)",
                 mode, (unsigned long)GetLastError());
        return "PAN-Testfehler";
    }
    CloseHandle(thread);
    return mode == PAN_TEST_DHCP ? dhcp_msg : tcp_msg;
}

const char *btp_pan_dhcp_test(void)
{
    return btp_pan_start(PAN_TEST_DHCP);
}

const char *btp_pan_test(void)
{
    if (!btp_stack_settled()) {
        plat_log("pan test 2 blocked: Bluetooth stack not ready");
        return "Bluetooth startet";
    }
    if (InterlockedCompareExchange(&pan_probe_running, 0, 0))
        return "PAN-Test laeuft";
    if (pan_test_result != 3 && pan_test_result != 4) {
        plat_log("pan test 2 blocked: no confirmed DHCP lease (result %d)", pan_test_result);
        return "Erst Test 1: DHCP";
    }
    return btp_pan_start(PAN_TEST_TCP);
}

int btp_pan_state(void)
{
    return pan_test_result;
}

/* How the module's DUN client is told to connect is not known (no profile id for DUN in BTCore's
 * tables: 1-6, 9, 0xE, 0xF are taken; 0xD is special-cased in OnIndProfileState). Each tap tries
 * the next candidate id with the normal connect command (0x25 id addr). Logged; the ESP32 logs
 * whether the unit called it. */
const char *btp_dun_test(void)
{
    static const int ids[] = { 7, 8, 13, 10, 11, 12 };
    static int next;
    static char msg[48];
    BYTE a[6];
    int k = find_module(a), id = ids[next % (int)(sizeof ids / sizeof ids[0])];
    if (k < 0 || !f.EstablishSLCPairedDeviceAt) { plat_log("dun test: no paired ESP32"); return "ESP32 nicht gekoppelt"; }
    next++;
    /* a zero address made BTCore restart once (device log 2026-12-13, id 13): only with a real one */
    if (f.SetActiveDevice && (a[0] | a[1] | a[2])) f.SetActiveDevice(id, a);
    plat_log("dun test: set active + connect profile %d to paired device %d (%02X:%02X:%02X:..)", id, k, a[0], a[1], a[2]);
    f.EstablishSLCPairedDeviceAt(k, id);
    snprintf(msg, sizeof msg, "DUN-Test: Profil %d", id);
    return msg;
}

/* GPRSConnect = RasDial of the entry "BT Connection" (BTCore 0x229e8); without AddModem and
 * AddRasEntry (both write the registry) it is expected to fail with a RAS error, which is logged */
void btp_dun_dial(void)
{
    plat_log("dun test: GPRSConnect (RasDial \"BT Connection\")");
    if (f.GPRSConnect) f.GPRSConnect(); else plat_log("dun test: GPRSConnect not exported");
}

/* writes "ATZ\r" to COM12: (the modem side of BTCore's VSP8:) and logs what comes back in ~1 s */
const char *btp_com12_test(void)
{
    static char msg[48];
    HANDLE h = CreateFileW(L"COM12:", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    COMMTIMEOUTS to = { MAXDWORD, 0, 300, 0, 300 };
    DWORD w = 0, r = 0, total = 0;
    char buf[128], hex[3 * 32 + 1];
    int i;
    if (h == INVALID_HANDLE_VALUE) {
        plat_log("dun test: COM12: open failed, error %lu", (unsigned long)GetLastError());
        snprintf(msg, sizeof msg, "COM12 zu (Fehler %lu)", (unsigned long)GetLastError());
        return msg;
    }
    SetCommTimeouts(h, &to);
    WriteFile(h, "ATZ\r", 4, &w, NULL);
    plat_log("dun test: COM12: wrote %lu bytes ATZ", (unsigned long)w);
    for (i = 0; i < 3 && total < sizeof buf; i++) {
        r = 0;
        if (!ReadFile(h, buf + total, sizeof buf - total, &r, NULL)) break;
        total += r;
    }
    CloseHandle(h);
    hex[0] = 0;
    for (i = 0; i < (int)total && i < 32; i++) sprintf(hex + 3 * i, "%02X ", (unsigned char)buf[i]);
    plat_log("dun test: COM12: %lu bytes back: %s", (unsigned long)total, hex);
    snprintf(msg, sizeof msg, "COM12: %lu Byte zur\xC3\xBC" "ck", (unsigned long)total);
    return msg;
}

/* ---------------------------------------------------------------- UART pad finder (cable way) */

/* Finds which test pad is a free UART pin, with a slow multimeter (about 1 reading per second):
 * each tap drives the next candidate pin as a GPIO, 2 s high / 2 s low for 120 s, then puts the
 * pin back exactly as it was. Candidates come from the drivers, not guessed:
 *  - uart_driver.dll (0xC09939B0, 0xC0992A64): UART number from IoBase (FD 0, FB 1, F2 2, FE 3);
 *    on open it sends GIO1: IOCTL 0x80012014 with group 1 / 3 / 6 / 7.
 *  - gpiodrv.dll group switch (0xC0A12524): group 1 = GPIO 0,1 alt A (BT, COM0); group 7 =
 *    GPIO 80,81 alt C (car, COM9); group 3 = GPIO 14,15 alt A (UART 0x101FB000, kernel debug);
 *    group 6 = GPIO 38,39 alt A plus 53,54 alt C (UART 0x101F2000). 53/54 are the bit-banged
 *    I2C IIC2: never touched here, and group 6 is never switched on.
 * Which pin of a pair is TX is not known; the blinking pad tells. */
#define GIO_CONFIG   0x80012004
#define GIO_HIGH     0x8001200C
#define GIO_LOW      0x80012010
#define GMD_PINSTATE 0x8052202C           /* GarminDrv: bit0/1 alt A/B, bit8 direction, bit16 level */
static const int find_pins[] = { 14, 15, 38, 39 };
static struct { int idx, pin, active, level; unsigned start_ms, flip_ms, warn_ms; DWORD saved; HANDLE gio; } pf = { -1 };
#define PF_BLINK_MS 120000             /* a slow multimeter, about 25 pads to touch */

static DWORD pin_state(int pin)
{
    HANDLE h = CreateFileW(L"GMD1:", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    DWORD in = (DWORD)pin, out = 0xFFFFFFFF, got = 0;
    if (h == INVALID_HANDLE_VALUE) return 0xFFFFFFFF;
    if (!DeviceIoControl(h, GMD_PINSTATE, &in, 4, &out, 4, &got, NULL)) out = 0xFFFFFFFF;
    CloseHandle(h);
    return out;
}

static BOOL gio_config(int pin, DWORD mode, DWORD dir)
{
    DWORD cfg[5] = { (DWORD)pin, mode, 0, dir, 0 }, out = 0, got = 0;
    return DeviceIoControl(pf.gio, GIO_CONFIG, cfg, sizeof cfg, &out, 4, &got, NULL);
}

static void gio_level(int pin, int high)
{
    DWORD in = (DWORD)pin, out = 0, got = 0;
    DeviceIoControl(pf.gio, high ? GIO_HIGH : GIO_LOW, &in, 4, &out, 4, &got, NULL);
}

static void pinfind_restore(void)
{
    DWORD s = pf.saved, mode;
    if (!pf.active) return;
    /* back to what it was: alt A / B / C, or GPIO with the old direction and level */
    mode = (s & 3) == 3 ? 4 : (s & 1) ? 2 : (s & 2) ? 3 : 1;
    if (mode == 1) {
        gio_config(pf.pin, 1, (s & 0x100) ? 2 : 1);
        if (s & 0x100) gio_level(pf.pin, (s & 0x10000) != 0);
    } else gio_config(pf.pin, mode, 0);
    plat_log("pin finder: GPIO %d back to state 0x%lX (now 0x%lX)", pf.pin, (unsigned long)s, (unsigned long)pin_state(pf.pin));
    pf.active = 0;
}

static void pinfind_auto_restore(void);
void pinfind_stop(void)
{
    pinfind_restore();
    pinfind_auto_restore();
    if (pf.gio && pf.gio != INVALID_HANDLE_VALUE) CloseHandle(pf.gio);
    pf.gio = NULL;
    pf.idx = -1;
    pf.warn_ms = 0;
}

/* next candidate; returns the text for the toast */
static const char *pinfind_start(int pin);
const char *pinfind_next(void)
{
    pinfind_restore();
    /* 38/39 (UART 0x101F2000) are less sure to be free than 14/15: only after a warning and a
     * second tap within 8 s */
    if (pf.idx == 1 && (!pf.warn_ms || GetTickCount() - pf.warn_ms > 8000)) {
        pf.warn_ms = GetTickCount();
        plat_log("pin finder: 14/15 done, 38/39 need a second tap");
        return "14/15 fertig. 38/39 riskanter: nochmal tippen = weiter";
    }
    pf.warn_ms = 0;
    pf.idx++;
    if (pf.idx >= (int)(sizeof find_pins / sizeof find_pins[0])) { pinfind_stop(); return "Pin-Suche beendet"; }
    return pinfind_start(find_pins[pf.idx]);
}

/* drives one pin (one of find_pins) as described above */
static const char *pinfind_start(int pin)
{
    static char msg[64];
    DWORD s;
    pinfind_restore();
    pf.pin = pin;
    s = pin_state(pf.pin);
    if (s == 0xFFFFFFFF) { plat_log("pin finder: no pin state for GPIO %d (GMD1:)", pf.pin); pinfind_stop(); return "Pin-Zustand nicht lesbar, abgebrochen"; }
    /* a pin some program drives as a GPIO output is in use: leave it alone */
    if (!(s & 3) && (s & 0x100)) {
        plat_log("pin finder: GPIO %d is a GPIO output (0x%lX), skipped", pf.pin, (unsigned long)s);
        snprintf(msg, sizeof msg, "GPIO %d belegt, \xC3\xBC" "bersprungen", pf.pin);
        return msg;
    }
    if (!pf.gio || pf.gio == INVALID_HANDLE_VALUE)
        pf.gio = CreateFileW(L"GIO1:", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (pf.gio == INVALID_HANDLE_VALUE) { pf.gio = NULL; pinfind_stop(); return "GIO1 nicht offen"; }
    pf.saved = s;
    if (!gio_config(pf.pin, 1, 2)) { plat_log("pin finder: GPIO %d config failed", pf.pin); return "Pin nicht umschaltbar"; }
    pf.active = 1; pf.level = 1;
    gio_level(pf.pin, 1);
    pf.start_ms = pf.flip_ms = GetTickCount();
    plat_log("pin finder: GPIO %d blinks 2 s high / 2 s low for %d s (was 0x%lX)", pf.pin, PF_BLINK_MS / 1000, (unsigned long)s);
    snprintf(msg, sizeof msg, "GPIO %d blinkt %d s (2 s an / 2 s aus)", pf.pin, PF_BLINK_MS / 1000);
    return msg;
}

int pinfind_pin(void) { return pf.active ? pf.pin : -1; }

void pinfind_tick(void)
{
    unsigned now = GetTickCount();
    if (!pf.active) return;
    if (now - pf.start_ms >= PF_BLINK_MS) { pinfind_restore(); return; }
    if (now - pf.flip_ms >= 2000) { pf.flip_ms = now; pf.level = !pf.level; gio_level(pf.pin, pf.level); }
}

/* Automatic run without touching the screen (display unplugged while measuring): when the file
 * pinfind.txt is in the shell's folder, 60 s after start GPIO 14 and GPIO 15 blink at the same
 * time until the unit is switched off: 14 fast (2 s high / 2 s low), 15 slow (5 s / 5 s), so the
 * multimeter tells them apart. 38/39 are never part of it. Each pin is skipped when it is a GPIO
 * output already, and put back on shell exit. The file stays: every start with it blinks again.
 * Called once a second with the seconds since start. */
static struct { int pin, half_s, on, level; DWORD saved; } pa[2] = { { 14, 2 }, { 15, 5 } };
static int pa_state;                     /* 0 check, 1 wait, 2 blinking, 9 off */

static void pinfind_auto_restore(void)
{
    int i;
    for (i = 0; i < 2; i++) {
        DWORD s = pa[i].saved, mode;
        if (!pa[i].on) continue;
        mode = (s & 3) == 3 ? 4 : (s & 1) ? 2 : (s & 2) ? 3 : 1;
        if (mode == 1) {
            gio_config(pa[i].pin, 1, (s & 0x100) ? 2 : 1);
            if (s & 0x100) gio_level(pa[i].pin, (s & 0x10000) != 0);
        } else gio_config(pa[i].pin, mode, 0);
        plat_log("pin finder auto: GPIO %d back to 0x%lX", pa[i].pin, (unsigned long)s);
        pa[i].on = 0;
    }
    pa_state = 9;
}

void pinfind_auto_tick(int secs)
{
    const wchar_t *marker = L"\\My Flash Disk\\Apps\\ModernShell\\pinfind.txt";
    int i;
    switch (pa_state) {
    case 0:
        if (GetFileAttributesW(marker) == 0xFFFFFFFF) { pa_state = 9; return; }
        plat_log("pin finder auto: pinfind.txt found, GPIO 14 (2 s) and 15 (5 s) start at 60 s");
        pa_state = 1;
        return;
    case 1:
        if (secs < 60) return;
        if (!pf.gio || pf.gio == INVALID_HANDLE_VALUE)
            pf.gio = CreateFileW(L"GIO1:", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (pf.gio == INVALID_HANDLE_VALUE) { pf.gio = NULL; plat_log("pin finder auto: GIO1 not open, end"); pa_state = 9; return; }
        for (i = 0; i < 2; i++) {
            DWORD st = pin_state(pa[i].pin);
            if (st == 0xFFFFFFFF) { plat_log("pin finder auto: no state for GPIO %d, skipped", pa[i].pin); continue; }
            if (!(st & 3) && (st & 0x100)) { plat_log("pin finder auto: GPIO %d is a GPIO output (0x%lX), skipped", pa[i].pin, (unsigned long)st); continue; }
            pa[i].saved = st;
            if (!gio_config(pa[i].pin, 1, 2)) { plat_log("pin finder auto: GPIO %d config failed", pa[i].pin); continue; }
            pa[i].on = 1; pa[i].level = 1;
            gio_level(pa[i].pin, 1);
            plat_log("pin finder auto: GPIO %d blinks %d s / %d s (was 0x%lX), at %d s", pa[i].pin, pa[i].half_s, pa[i].half_s, (unsigned long)st, secs);
        }
        pa_state = (pa[0].on || pa[1].on) ? 2 : 9;
        return;
    case 2:
        for (i = 0; i < 2; i++)
            if (pa[i].on && (secs - 60) % pa[i].half_s == 0) { pa[i].level = !pa[i].level; gio_level(pa[i].pin, pa[i].level); }
        return;
    }
}
