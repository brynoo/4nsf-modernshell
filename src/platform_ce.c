/* platform_ce - Windows CE 6 (4NSF) front end of the shell.
 *
 * One full-screen window (NOT topmost: the SEAT menu must be able to show its overlays for
 * calls, doors and parking sensors over it). The UI draws into gfx_fb; this file converts it
 * to RGB565 and blits it. Touch arrives as mouse messages.
 *
 * Data sources, all read-only (4nsf-devkit, verified on a real unit unless noted):
 *   - AppCom listener on 127.0.0.1:27115 (our port in NgAppInfo.xml): phone state (4),
 *     temperature (34), media source (23), GPS (22), the menu's overlay state (31).
 *     Sent: only the sound-manager claim (msg 29) of the own music player (audio_ce.c).
 *   - Bluetooth: nfBT.dll of the stock stack (bt_ce.c): calls, phonebook, pairing, BT music.
 *   - Music: own MP3 player on the SD card (player.c, audio_ce.c).
 *   - vehicle shared memory "VwSharedMemoryFileMapping", copied under each message mutex.
 *   - phone name from "DeviceInfoShareMemory" (layout from nfBT.dll analysis, assumption 🟡).
 * Navigation / phone / media player: their windows are brought to the front, like the
 * SEAT menu's own StartApplication does. Nothing is started, nothing is written.
 *
 * Rule of the unit: an unhandled exception in a program that is not listed in
 * ErrorReporter.ini [NoResetAfterException] resets the device. Keep this program simple,
 * never wait forever on a lock. */
#include <winsock2.h>
#include <windows.h>
#include <tlhelp32.h>
#include <math.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "gfx.h"
#include "platform_file.h"
#include "voice.h"
#include "ui.h"
#include "car.h"
#include "appcom.h"
#include "bt.h"
#include "player.h"
#include "shellsvc.h"
#include "audiosm.h"
#include "radiosrc.h"
#include "webradio.h"
#include "carradio.h"
#include "carpop.h"

void webradio_ce_start(void);
#include "esplink.h"
#include "espbt.h"
#include "espnet.h"
#include "espcover.h"
#include "map.h"
#include "drive.h"

int  bt_ce_start(HWND window);
void bt_ce_tick(void);
void audio_ce_start(void);
void audio_ce_stop(void);
extern int bt_name_swap;

const char *player_roots[] = { "\\Storage Card", "\\My Flash Disk\\Music", NULL };
char player_data_dir[260];

#define CLASS_NAME   L"ModernShell4NSF"
#define TITLE        L"ModernShell4NSF"
#define APPCOM_PORT  27115

#define TIMER_CLOCK   1      /* 1 s */
#define TIMER_CAR     2      /* 500 ms: vehicle data, phone name, "am I in front" */
#define TIMER_GUARD   3      /* 60 s after start: the start counted as good */
#define TIMER_FRAME   4      /* 100 ms while the navigation map glides (ui_wants_frames) */
#define TIMER_WHEEL   5      /* 100 ms: steering-wheel keys (MessageMflTasten) */
static int frame_timer_on;
#define WM_APPCOM    (WM_APP + 1)   /* wparam = length, lparam = LocalAlloc'd datagram */
#define WM_BT        (WM_APP + 2)   /* Bluetooth state changed (bt_ce.c) */

#define FRONT_RECENT 2000    /* ms */
#define DIAG_MAX     (512 * 1024)

static HWND window;
static int bt_changed;

/* shell mode (docs/architecture.md): started by the watchdog with -ShellMode instead of
 * VwUserShell.exe. Three heartbeat events, one per thread, like the stock shell's
 * VwUsh*ThreadAlive; the watchdog ini names ours. Safe mode: after 3 starts that did not
 * reach 60 s we start the stock shell again and only keep the heartbeats alive. */
static int shell_mode, safe_mode;
static HANDLE hb_app, hb_evt;
extern HANDLE shell_hb_cmd;
#define SHELL_PORT 27017
static HDC frame_dc;
static HBITMAP frame_bitmap;
static unsigned short *frame_pixels;        /* RGB565, top-down */
static wchar_t exe_dir[MAX_PATH];

/* ---------------------------------------------------------------- drawing */

static void pf_drawn(DWORD draw, DWORD blit, DWORD cpu);
static void pf_skipped(void);
static volatile const char *pf_phase;
static DWORD thread_cpu_ms(void)              /* CPU time of the calling thread (user + kernel) */
{
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0;
    return (DWORD)((((unsigned __int64)k.dwHighDateTime << 32 | k.dwLowDateTime) +
                    ((unsigned __int64)u.dwHighDateTime << 32 | u.dwLowDateTime)) / 10000);
}

static DWORD last_present_ms = 100;   /* the whole last drawing incl. blit (for the frame timer) */
static int redraw_owed;               /* a timer drawing was skipped for waiting input */

/* a touch is waiting: the timers leave the drawing to the touch handler, which comes next */
static int input_waiting(void)
{
    return (HIWORD(GetQueueStatus(QS_MOUSEBUTTON | QS_MOUSEMOVE | QS_KEY)) & (QS_MOUSEBUTTON | QS_MOUSEMOVE | QS_KEY)) != 0;
}

/* The phone's music is decoded by BTCore on the same processor. With the map a drawing takes about 70 ms, ten times a
 * second: 77 % of the processor (log 2026-12-19), and a thread of the same priority had to wait a whole time slice.
 * So while the phone plays we draw one step below normal: whatever has to do with sound goes first. */
static int draw_low(int on)
{
    static int low;
    if (on && bt.streaming && last_present_ms < 1500) low = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL) != 0;
    else if (!on && low) { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); low = 0; }
    return low;
}

static void present_(int part);
static void present(void)
{
    draw_low(1);
    present_(0);
    draw_low(0);
}
static void present_map(void)          /* only the map moved */
{
    draw_low(1);
    present_(1);
    draw_low(0);
}
static void present_progress(void)     /* only the bar of the player moved */
{
    draw_low(1);
    present_(2);
    draw_low(0);
}
static unsigned map_only;              /* pictures of the map alone since the last report */
static void present_(int part)
{
    int i, j, x = 0, y = 0, w = GFX_W, h = GFX_H;
    DWORD t0 = GetTickCount(), t1, c0 = thread_cpu_ms(), c1;
    const char *was = (const char *)pf_phase;
    plat_phase("draw");
    if (part == 1 && ui_draw_map(&x, &y, &w, &h)) map_only++;
    else if (part == 2 && ui_draw_progress(&x, &y, &w, &h)) { }
    else { ui_draw(); x = y = 0; w = GFX_W; h = GFX_H; }
    t1 = GetTickCount();
    c1 = thread_cpu_ms();
    plat_phase("blit");
    for (j = y; j < y + h; j++) {
        const color_t *s = gfx_fb + j * GFX_W + x;
        unsigned short *d = frame_pixels + j * GFX_W + x;
        for (i = 0; i < w; i++) {
            color_t c = s[i];
            d[i] = (unsigned short)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F));
        }
    }
    if (w == GFX_W) InvalidateRect(window, NULL, FALSE);
    /* and straight onto the screen: on the unit WM_PAINT can starve behind a steady stream of
     * other messages (seen 2026-12-11: window in front, no paint for minutes -> black screen) */
    if (window) {
        HDC dc = GetDC(window);
        if (dc) {
            BitBlt(dc, x, y, w, h, frame_dc, x, y, SRCCOPY);
            ReleaseDC(window, dc);
            if (w == GFX_W) ValidateRect(window, NULL);
        }
    }
    last_present_ms = GetTickCount() - t0;
    redraw_owed = 0;
    pf_drawn(t1 - t0, GetTickCount() - t1, c1 - c0);
    plat_phase(was);
}

static int create_frame(void)
{
    struct { BITMAPINFOHEADER header; DWORD masks[3]; } info;
    HDC screen = GetDC(NULL);

    memset(&info, 0, sizeof info);
    info.header.biSize = sizeof info.header;
    info.header.biWidth = GFX_W;
    info.header.biHeight = -GFX_H;           /* top-down */
    info.header.biPlanes = 1;
    info.header.biBitCount = 16;
    info.header.biCompression = BI_BITFIELDS;
    info.masks[0] = 0xF800; info.masks[1] = 0x07E0; info.masks[2] = 0x001F;

    frame_dc = CreateCompatibleDC(screen);
    frame_bitmap = CreateDIBSection(screen, (BITMAPINFO *)&info, DIB_RGB_COLORS, (void **)&frame_pixels, NULL, 0);
    ReleaseDC(NULL, screen);
    if (!frame_dc || !frame_bitmap || !frame_pixels)
        return -1;
    SelectObject(frame_dc, frame_bitmap);
    return 0;
}

/* ---------------------------------------------------------------- files */

static unsigned char *load_file(const wchar_t *path)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD size, got = 0;
    unsigned char *data;

    if (f == INVALID_HANDLE_VALUE)
        return NULL;
    size = GetFileSize(f, NULL);
    data = (unsigned char *)LocalAlloc(LMEM_FIXED, size);
    if (data && (!ReadFile(f, data, size, &got, NULL) || got != size)) {
        LocalFree(data);
        data = NULL;
    }
    CloseHandle(f);
    return data;
}

static int load_fonts(void)
{
    static const wchar_t *names[FONT_COUNT] = {
        L"Inter-Regular.ttf", L"Inter-Medium.ttf", L"Inter-SemiBold.ttf", L"Inter-Bold.ttf"
    };
    wchar_t path[MAX_PATH];
    int k;

    for (k = 0; k < FONT_COUNT; k++) {
        unsigned char *data;
        wcscpy(path, exe_dir);
        wcscat(path, L"fonts\\");
        wcscat(path, names[k]);
        data = load_file(path);
        if (!data || gfx_set_font(k, data))
            return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- diagnostics log */

static HANDLE diag_file = INVALID_HANDLE_VALUE;
static DWORD diag_size;

static void diag_write(const char *text)
{
    DWORD written;
    DWORD n = (DWORD)strlen(text);
    if (diag_file == INVALID_HANDLE_VALUE)
        return;
    if (diag_size + n > DIAG_MAX) {          /* full: stop quietly, the file stays as it is */
        CloseHandle(diag_file);
        diag_file = INVALID_HANDLE_VALUE;
        ui.diagnostics = 0;
        return;
    }
    WriteFile(diag_file, text, n, &written, NULL);
    diag_size += written;
}

static int diag_start(void)
{
    wchar_t path[MAX_PATH];
    wcscpy(path, exe_dir);
    wcscat(path, L"diag.log");
    diag_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
    if (diag_file == INVALID_HANDLE_VALUE)
        return 0;
    diag_size = SetFilePointer(diag_file, 0, NULL, FILE_END);
    diag_write("# ModernShell diag: TICK PORT LENGTH HEX (format of 4nsf-devkit appcom captures)\r\n");
    return 1;
}

static void diag_stop(void)
{
    if (diag_file != INVALID_HANDLE_VALUE)
        CloseHandle(diag_file);
    diag_file = INVALID_HANDLE_VALUE;
}

static void diag_datagram(const unsigned char *d, int n)
{
    static const char hex[] = "0123456789abcdef";
    char line[64 + 2 * 4100];
    int k, p;
    if (diag_file == INVALID_HANDLE_VALUE)
        return;
    p = sprintf(line, "%lu %d %d ", (unsigned long)GetTickCount(), APPCOM_PORT, n);
    for (k = 0; k < n && k < 4100; k++) {
        line[p++] = hex[d[k] >> 4];
        line[p++] = hex[d[k] & 15];
    }
    line[p++] = '\r'; line[p++] = '\n'; line[p] = 0;
    diag_write(line);
}

/* ---------------------------------------------------------------- AppCom listener */

static DWORD WINAPI appcom_thread(LPVOID param)
{
    struct sockaddr_in address;
    SOCKET udp = socket(AF_INET, SOCK_DGRAM, 0);
    char buffer[8 + 4096];
    int port = (int)param, timeout = 1000;

    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (udp == INVALID_SOCKET || bind(udp, (struct sockaddr *)&address, sizeof address))
        return 1;                            /* no data then: the screens show "unknown" */
    setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof timeout);
    for (;;) {
        int n = recvfrom(udp, buffer, sizeof buffer, 0, NULL, NULL);
        unsigned char *copy;
        if (hb_evt && port == APPCOM_PORT) SetEvent(hb_evt);   /* watchdog heartbeat 3 */
        if (n <= 0)
            continue;
        copy = (unsigned char *)LocalAlloc(LMEM_FIXED, n);
        if (!copy)
            continue;
        memcpy(copy, buffer, n);
        if (!PostMessageW(window, WM_APPCOM, (WPARAM)n, (LPARAM)copy))
            LocalFree(copy);
    }
}

/* ---------------------------------------------------------------- own GPS (COM4:)
 * The GPS driver copies every NMEA sentence to COM4: (devkit hardware-layer.md 6.5, used by Navit on
 * real units); navigon keeps COM2:. A thread reads it and posts each fix to the window. */
#define WM_GPSFIX (WM_APP + 41)
typedef struct { double lat, lon; float kmh, course; int valid; } gps_fix_t;

static double nmea_deg(const char *v, const char *hemi)
{
    double x = atof(v), deg = (int)(x / 100), d = deg + (x - deg * 100) / 60;
    return (*hemi == 'S' || *hemi == 'W') ? -d : d;
}

static void nmea_line(char *line)
{
    char *f[20];
    int n = 0;
    char *p = line;
    gps_fix_t *fix;
    static int logged;
    if (logged < 3) { logged++; plat_log("gps: %s", line); }
    while (n < 20) { f[n++] = p; p = strchr(p, ','); if (!p) break; *p++ = 0; }
    if (n < 10 || strlen(f[0]) != 5 || strcmp(f[0] + 2, "RMC")) return;
    /* $GPRMC,time,A,lat,N,lon,E,knots,course,date,... */
    fix = (gps_fix_t *)LocalAlloc(LMEM_FIXED, sizeof *fix);
    if (!fix) return;
    fix->valid = f[2][0] == 'A' && f[3][0] && f[5][0];
    fix->lat = fix->valid ? nmea_deg(f[3], f[4]) : 0;
    fix->lon = fix->valid ? nmea_deg(f[5], f[6]) : 0;
    fix->kmh = (float)(atof(f[7]) * 1.852);
    fix->course = f[8][0] ? (float)atof(f[8]) : -1;
    if (!window || !PostMessageW(window, WM_GPSFIX, 0, (LPARAM)fix)) LocalFree(fix);
}

static DWORD WINAPI gps_thread(LPVOID unused)
{
    char line[128];
    int len = 0;
    (void)unused;
    for (;;) {
        HANDLE port = CreateFileW(L"COM4:", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (port == INVALID_HANDLE_VALUE) {
            static int told;
            if (!told++) plat_log("gps: COM4: not opened (%lu), retrying", (unsigned long)GetLastError());
            Sleep(5000);
            continue;
        }
        plat_log("gps: COM4: open");
        {
            DCB dcb;
            COMMTIMEOUTS t;
            memset(&dcb, 0, sizeof dcb);
            dcb.DCBlength = sizeof dcb;
            if (GetCommState(port, &dcb)) {
                dcb.BaudRate = 57600; dcb.ByteSize = 8; dcb.Parity = NOPARITY; dcb.StopBits = ONESTOPBIT;
                SetCommState(port, &dcb);
            }
            memset(&t, 0, sizeof t);
            t.ReadIntervalTimeout = 50; t.ReadTotalTimeoutConstant = 1000;
            SetCommTimeouts(port, &t);
        }
        for (;;) {
            char buf[256];
            DWORD got = 0, k;
            if (!ReadFile(port, buf, sizeof buf, &got, NULL)) { plat_log("gps: read failed %lu", (unsigned long)GetLastError()); break; }
            for (k = 0; k < got; k++) {
                char c = buf[k];
                if (c == '$') len = 0;
                if (c == '\r' || c == '\n') {
                    if (len > 6 && line[0] == '$') {
                        char *star;
                        line[len] = 0;
                        star = strchr(line, '*');
                        if (star) *star = 0;
                        nmea_line(line + 1);
                    }
                    len = 0;
                } else if (len < (int)sizeof line - 1)
                    line[len++] = c;
            }
        }
        CloseHandle(port);
        Sleep(2000);
    }
    return 0;
}

/* ---------------------------------------------------------------- front / overlays / home */

/* ModernShell is the home screen; the SEAT menu (VwUserShell) keeps running behind it and does
 * sound, power, overlays and the watchdog heartbeat.
 *
 * The SEAT menu sends AppCom 31 [state] to group Settings when its overlay winner changes:
 * 13 = nothing, 11 = radio not in normal operation, other = overlay (call, door, parking...,
 * 4nsf-devkit user-shell.md section 4). It shows the overlay itself and afterwards goes back to
 * its own screen. Rule here: whenever the SEAT menu is in front with NO overlay, and the user did
 * not ask for it, ModernShell comes back (also after leaving navigation or the phone app).
 * Safety: without a received 31 the overlay state is unknown -> we never take the screen from
 * the menu then (except in the first seconds after boot, see boot_raise). */
#define BOOT_RAISE_MS 20000

static DWORD front_at, started_at;
static BOOL overlay_on, overlay_known, seat_mode, boot_start;
static int menu_ticks;
static int phone_app_wanted;             /* the driver opened the stock phone app from our menu */

static BOOL menu_in_front(void)
{
    HWND menu = FindWindowW(L"VwUserShell", NULL), front = GetForegroundWindow();
    DWORD menu_process = 0, front_process = 1;
    if (!menu || !front)
        return FALSE;
    GetWindowThreadProcessId(menu, &menu_process);
    GetWindowThreadProcessId(front, &front_process);
    return menu_process == front_process;
}

static void overlay_changed(int state)
{
    overlay_known = TRUE;
    overlay_on = state != 11 && state != 13;
    menu_ticks = 0;
}

/* every 500 ms: take the screen back from the bare SEAT menu (2 ticks in a row, as debounce) */
static void home_watch(void)
{
    BOOL allowed = !seat_mode && !overlay_on &&
                   (overlay_known || (boot_start && GetTickCount() - started_at < BOOT_RAISE_MS));
    if (GetForegroundWindow() == window) {
        front_at = GetTickCount();
        menu_ticks = 0;
        return;
    }
    if (allowed && menu_in_front()) {
        if (++menu_ticks >= 2) {
            menu_ticks = 0;
            SetForegroundWindow(window);
            InvalidateRect(window, NULL, FALSE);
        }
    } else
        menu_ticks = 0;
}

/* ---------------------------------------------------------------- ESP32 live-data modem */

/* settings.esp_port: "COMn:" = serial port, read by a thread into a small buffer;
 * "file" = emulator stand-in (no free UART there): esp_in.txt in the app folder is read once
 * its size stopped changing and then deleted, sent lines are appended to esp_out.txt;
 * "bt" = Bluetooth PAN through the unit's own stack (docs/architecture.md, bt_ce.c): the ESP32 is
 * paired like a phone under the name MS-ESP32…, the lines go over TCP (espnet_ce.c);
 * "tcp:1.2.3.4" = the same TCP link without Bluetooth, for tests. */
static HANDLE esp_com = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION esp_lock;
static char esp_buf[4096];
static int esp_buf_len, esp_file_mode, esp_bt_mode;
static int esp_bt_changed;                 /* esp_rx said "screen changed" inside the SPP callback */
static unsigned esp_in_bytes, esp_dropped;  /* diagnosis: bytes received, bytes lost (serial buffer full) */

void btp_link_tick(unsigned now, int call_active);            /* bt_ce.c */
static int esp_net_mode;                   /* "tcp:IP": the same TCP link without Bluetooth (tests in the emulator) */

/* bt_ce.c: SPP bytes from the ESP32 (window thread) */
void esp_bt_bytes(const char *bytes, int n)
{
    if (!esp_bt_mode || n <= 0) return;
    /* straight into the parser: the callback runs on the window thread like esp_poll. (It went
     * through the 4 KB buffer drained every 500 ms before: a cover, up to 64 KB, overflowed it
     * and was dropped.) */
    esp_in_bytes += (unsigned)n;
    esp_bt_changed |= esp_rx(bytes, n, GetTickCount());
}

static void esp_path(wchar_t *path, const wchar_t *name)
{
    wcscpy(path, exe_dir);
    wcscat(path, name);
}

void esp_send(const char *line, int length)
{
    DWORD done = 0;
    if (esp_bt_mode || esp_net_mode) { if (espnet_send(line, length)) espbt.tx_bytes += length; return; }
    if (esp_com != INVALID_HANDLE_VALUE) { WriteFile(esp_com, line, length, &done, NULL); return; }
    if (esp_file_mode) {
        wchar_t path[MAX_PATH];
        HANDLE h;
        esp_path(path, L"esp_out.txt");
        h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) return;
        if (GetFileSize(h, NULL) > 65536) SetEndOfFile(h);            /* keep it small */
        SetFilePointer(h, 0, NULL, FILE_END);
        WriteFile(h, line, length, &done, NULL);
        CloseHandle(h);
    }
}

static DWORD WINAPI esp_reader(LPVOID unused)
{
    char b[256];
    DWORD got;
    (void)unused;
    while (esp_com != INVALID_HANDLE_VALUE) {
        if (!ReadFile(esp_com, b, sizeof b, &got, NULL)) { Sleep(200); continue; }
        if (!got) continue;
        EnterCriticalSection(&esp_lock);
        if (esp_buf_len + (int)got > (int)sizeof esp_buf) { esp_dropped += (unsigned)esp_buf_len; esp_buf_len = 0; }   /* nobody drains: drop */
        memcpy(esp_buf + esp_buf_len, b, got);
        esp_buf_len += got;
        LeaveCriticalSection(&esp_lock);
    }
    return 0;
}

static void esp_start(void)
{
    wchar_t port[16];
    int k;
    InitializeCriticalSection(&esp_lock);
    esp_init();
    if (!strcmp(settings.esp_port, "file")) { esp_file_mode = 1; return; }
    if (!strcmp(settings.esp_port, "bt")) { esp_bt_mode = 1; espbt_init(GetTickCount()); return; }
    if (!strncmp(settings.esp_port, "tcp:", 4)) {
        esp_net_mode = 1;
        espnet_start(settings.esp_port + 4, ESPNET_PORT, NULL);
        espnet_allow(1);
        return;
    }
    if (!settings.esp_port[0]) return;
    for (k = 0; k < 15 && settings.esp_port[k]; k++) port[k] = (wchar_t)settings.esp_port[k];
    port[k] = 0;
    esp_com = CreateFileW(port, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (esp_com != INVALID_HANDLE_VALUE) {
        DCB dcb;
        COMMTIMEOUTS t;
        memset(&dcb, 0, sizeof dcb);
        dcb.DCBlength = sizeof dcb;
        GetCommState(esp_com, &dcb);
        dcb.BaudRate = 115200; dcb.ByteSize = 8; dcb.Parity = NOPARITY; dcb.StopBits = ONESTOPBIT;
        dcb.fBinary = TRUE; dcb.fOutxCtsFlow = FALSE; dcb.fRtsControl = RTS_CONTROL_ENABLE;
        dcb.fDtrControl = DTR_CONTROL_ENABLE; dcb.fOutX = dcb.fInX = FALSE;
        SetCommState(esp_com, &dcb);
        memset(&t, 0, sizeof t);
        t.ReadIntervalTimeout = 20; t.ReadTotalTimeoutConstant = 500;   /* wake up twice a second */
        t.WriteTotalTimeoutConstant = 200;
        SetCommTimeouts(esp_com, &t);
        CloseHandle(CreateThread(NULL, 0, esp_reader, NULL, 0, NULL));
    }
}

/* in the 500 ms timer: feed what arrived to esplink; 1 = the screen changed */
static int esp_poll(unsigned now)
{
    static DWORD last_size = 0xFFFFFFFF;
    char local[4096];
    int n = 0;
    if (esp_bt_mode) btp_link_tick(now, bt.hfp >= HFP_OUTGOING);
    if (esp_bt_mode || esp_net_mode) {
        static unsigned generation;
        int redraw = esp_bt_changed;
        esp_bt_changed = 0;
        if (espnet_generation() != generation) { generation = espnet_generation(); esp_relink(); redraw = 1; }
        esp_quiet(bt.streaming);
        if (!espnet_connected()) esp_link_down();                        /* do not wait for the silence */
        while ((n = espnet_read(local, sizeof local)) > 0) {
            esp_in_bytes += (unsigned)n;
            redraw |= esp_rx(local, n, now);
        }
        return redraw;
    }
    if (esp_com != INVALID_HANDLE_VALUE) {
        EnterCriticalSection(&esp_lock);
        n = esp_buf_len;
        memcpy(local, esp_buf, n);
        esp_buf_len = 0;
        LeaveCriticalSection(&esp_lock);
    } else if (esp_file_mode) {
        wchar_t path[MAX_PATH];
        HANDLE h;
        DWORD size, got = 0;
        esp_path(path, L"esp_in.txt");
        h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) { last_size = 0xFFFFFFFF; return 0; }
        size = GetFileSize(h, NULL);
        if (size != last_size || size == 0) { last_size = size; CloseHandle(h); return 0; }  /* still being written */
        if (size > sizeof local) size = sizeof local;
        ReadFile(h, local, size, &got, NULL);
        CloseHandle(h);
        DeleteFileW(path);
        last_size = 0xFFFFFFFF;
        n = (int)got;
    } else
        return 0;
    esp_in_bytes += (unsigned)n;
    return n ? esp_rx(local, n, now) : 0;
}

/* diagnosis (docs/architecture.md, docs/architecture.md): one line for every change of the ESP32's state, so a
 * test drive can be followed in debug.txt. No content but song titles (no positions). */
static void esp_watch(unsigned now)
{
    static int was_mode = -1, was_link = -1, was_answer = -1, was_wlan = -1, was_net = -1;
    static int was_note = 0, was_img = 0, was_bad = 0, was_badlines = 0, was_now = 0, was_hits = 0;
    static char was_err[64], was_track[96];
    int link = esp_bt_mode || esp_net_mode ? espnet_connected() : esp_com != INVALID_HANDLE_VALUE;
    int answer = esp_connected(now);
    if (!settings.esp_port[0]) { was_mode = 0; return; }
    if (was_mode != 1) {
        was_mode = 1;
        plat_log("esp: mode %s", esp_bt_mode ? "bluetooth (PAN)" : esp_file_mode ? "file" : settings.esp_port);
    }
    if (link != was_link) { was_link = link; plat_log("esp: link %s (bluetooth connects %u)", link ? "up" : "down", espbt.connects); }
    if (answer != was_answer) {
        was_answer = answer;
        plat_log("esp: %s (version %s, %u bytes in so far)", answer ? "answering" : "no answer", esp.version[0] ? esp.version : "?", esp_in_bytes);
    }
    if (esp.wlan != was_wlan || esp.internet != was_net) {
        was_wlan = esp.wlan; was_net = esp.internet;
        plat_log("esp: wlan %d, internet %d", esp.wlan, esp.internet);
    }
    if (strcmp(esp.error, was_err)) {
        strcpy(was_err, esp.error);
        if (esp.error[0]) plat_log("esp: error from the ESP32: %s", esp.error);
    }
    if (esp.bad_lines != was_badlines) {
        plat_log("esp: %d bad lines so far (checksum / format)", esp.bad_lines);
        was_badlines = esp.bad_lines;
    }
    if (esp.note_no != was_note) { was_note = esp.note_no; plat_log("esp: says: %s", esp.note); }
    if (esp.now_valid && esp.now_id != was_now) {
        was_now = esp.now_id;
        plat_log("esp: now playing #%d \"%s\" / \"%s\" (%s)", esp.now_id, esp.now_title, esp.now_artist, esp.now_playing ? "playing" : "paused");
    }
    if (strcmp(bt.track_title, was_track)) {
        strncpy(was_track, bt.track_title, sizeof was_track - 1);
        plat_log("esp: phone title \"%s\" sent as $TRACK", bt.track_title);
    }
    if (esp.img_ready_id != was_img) {
        int size = 0;
        const unsigned char *d = esp_cover(&size);
        was_img = esp.img_ready_id;
        plat_log("esp: cover #%d for \"%s\": %d bytes%s", esp.img_ready_id, esp.img_title, size, d && d[0] == 'C' && d[1] < 25 ? " (quick one)" : "");
    }
    if (esp.pic_hits != was_hits) { was_hits = esp.pic_hits; plat_log("esp: cover was here already (%d times, asked again %d)", esp.pic_hits, esp.pic_misses); }
    if (esp.img_bad != was_bad) {
        was_bad = esp.img_bad;
        plat_log("esp: cover dropped (a new one came, a gap or too big), %d so far", esp.img_bad);
    }
}

static void esp_report(void)              /* every 10 s with perf: */
{
    if (!settings.esp_port[0]) return;
    plat_log("esp status: mode %s, link %d, answering %d, wlan %d, internet %d | in %u bytes, out %u bytes, "
             "bt chunks in %u out %u, connect tries %d, dropped %u | bad lines %d, covers ok %d bad %d | error \"%s\"",
             esp_bt_mode ? "bt" : settings.esp_port, esp_bt_mode ? espbt.connected : esp_com != INVALID_HANDLE_VALUE,
             esp_connected(GetTickCount()), esp.wlan, esp.internet, esp_in_bytes, espbt.tx_bytes,
             espbt.rx_chunks, espbt.tx_chunks, espbt.tries, esp_dropped, esp.bad_lines,
             esp.img_ready_id, esp.img_bad, esp.error);
}

#define NAVIT_LAUNCHER L"\\My Flash Disk\\Apps\\navit\\navit.exe"

/* Navit: its window (class NAVGRA, title "Navit") if it runs, else its launcher (map picker,
 * overlay watcher, country), started the way the stock menu starts apps */
static int start_navit(void)
{
    PROCESS_INFORMATION pi;
    HWND navit = FindWindowW(L"NAVGRA", L"Navit");
    if (navit) {
        ShowWindow(navit, SW_SHOW);
        SetForegroundWindow(navit);
        return 1;
    }
    if (!CreateProcessW(NAVIT_LAUNCHER, L" language=ger-DEU skin=Seat", NULL, NULL, FALSE, 0, NULL, NULL, NULL, &pi))
        return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

#define NAVIT_DATA L"\\My Flash Disk\\Navit\\data"

static void append_file(const wchar_t *path, const char *text, int truncate)
{
    DWORD done;
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, truncate ? CREATE_ALWAYS : OPEN_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFilePointer(h, 0, NULL, FILE_END);
    WriteFile(h, text, strlen(text), &done, NULL);
    CloseHandle(h);
}

/* Navit's map coordinates (projection "mg", navit/transform.c transform_from_geo) */
static void navit_mg(double lat, double lon, char *out)
{
    double x = lon * 6371000.0 * 3.14159265358979 / 180;
    double y = log(tan(3.14159265358979 / 4 + lat * 3.14159265358979 / 360)) * 6371000.0;
    int ix = (int)x, iy = (int)y;
    sprintf(out, "mg:%s0x%x %s0x%x", ix < 0 ? "-" : "", ix < 0 ? -ix : ix, iy < 0 ? "-" : "", iy < 0 ? -iy : iy);
}

/* The destination picked on the Live screen goes to Navit two ways (format of navit/bookmarks.c):
 * as a bookmark "Live: name", and as the last entry of destination.txt, which Navit routes to
 * again when it starts (navit_add_former_destinations_from_file; seen in the emulator). A running Navit reads neither,
 * so it is closed and started again. */
static int navit_destination(void)
{
    char coord[48], name[64], line[320];
    int k;
    HWND navit;
    if (GetFileAttributesW(NAVIT_LAUNCHER) == 0xFFFFFFFF) return 0;
    for (k = 0; ui.dest_name[k] && k < 60; k++) name[k] = ui.dest_name[k] == '"' ? '\'' : ui.dest_name[k];
    name[k] = 0;
    navit_mg(ui.dest_lat, ui.dest_lon, coord);
    CreateDirectoryW(NAVIT_DATA, NULL);
    sprintf(line, "%s type=bookmark label=\"Live: %s\" path=\"Live: %s\"\n", coord, name, name);
    append_file(NAVIT_DATA L"\\bookmark.txt", line, 0);
    /* former_itinerary: the type Navit itself writes for the active route, and the one it resumes
     * at start (seen in the emulator; former_destination is only listed) */
    sprintf(line, "type=former_itinerary label=\"%s\"\n%s\n", name, coord);
    append_file(NAVIT_DATA L"\\destination.txt", line, 0);
    navit = FindWindowW(L"NAVGRA", L"Navit");
    if (navit) {
        DWORD pid = 0;
        HANDLE p;
        GetWindowThreadProcessId(navit, &pid);
        PostMessageW(navit, WM_CLOSE, 0, 0);
        p = OpenProcess(0, FALSE, pid);
        if (p) { if (WaitForSingleObject(p, 8000) == WAIT_TIMEOUT) TerminateProcess(p, 1); CloseHandle(p); }
    }
    return start_navit();
}

static int bring_to_front(const wchar_t *class_name, const wchar_t *window_name)
{
    HWND other = FindWindowW(class_name, window_name);
    if (!other)
        return 0;
    ShowWindow(other, SW_SHOW);
    SetForegroundWindow(other);
    return 1;
}

/* ---------------------------------------------------------------- shell mode: sending, suspend */

/* group members from NgAppCom.xml of the unit (backup): 27011 navigon, 27015 phone,
 * 27016 manual reader, 27018 media player, 27019 picture viewer, 27021 VolumeUI */
void shp_send(int group, const unsigned char *datagram, int length)
{
    static const unsigned short settings_g[] = { 27011, 27015, 27018, 27019, 27021, 0 };
    static const unsigned short temperature_g[] = { 27011, 27015, 27018, 27019, 0 };
    static const unsigned short bluetooth_g[] = { 27011, 27015, 0 };
    static const unsigned short volume_g[] = { 27011, 27015, 27018, 27019, 0 };
    static const unsigned short broadcast_g[] = { 27011, 27015, 27016, 27018, 27019, 27021, 0 };
    static const unsigned short nav_bt_mp[] = { 27011, 27015, 27018, 0 };
    static const unsigned short phone_app[] = { 27015, 0 }, media_player[] = { 27018, 0 };
    static const unsigned short *groups[] = { settings_g, temperature_g, bluetooth_g, volume_g, broadcast_g, nav_bt_mp, phone_app, media_player };
    static SOCKET out = INVALID_SOCKET;
    struct sockaddr_in to;
    const unsigned short *p;
    if (group < 0 || group > 7) return;
    if (out == INVALID_SOCKET) out = socket(AF_INET, SOCK_DGRAM, 0);
    if (out == INVALID_SOCKET) return;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (p = groups[group]; *p; p++) {
        to.sin_port = htons(*p);
        sendto(out, (const char *)datagram, length, 0, (struct sockaddr *)&to, sizeof to);
    }
    diag_datagram(datagram, length);
}

DWORD SetSystemPowerState(LPCWSTR state, DWORD flags, DWORD options);
#define MS_POWER_STATE_SUSPEND 0x00200000
#define MS_POWER_FORCE         0x00001000

void shp_power_off(void)
{
    plat_log("power: off");
    if (pl.playing) player_toggle();
    SetSystemPowerState(NULL, 0x00020000 /* POWER_STATE_OFF */, MS_POWER_FORCE);
}

void shp_suspend(void)
{
    if (pl.playing) player_toggle();
    pp_sound_claim(0);
    SetSystemPowerState(NULL, MS_POWER_STATE_SUSPEND, MS_POWER_FORCE);   /* returns after resume */
}

/* The stock shell starts the media player hidden after boot. We do not any more: it plays the SD card by itself, whatever
 * our music screen says. The watchdog (Watchdog_MMP.ini, WindowName=) just waits until its window appears. Only started
 * when the driver opens it from our menu. */
static void start_media_player(void)
{
    PROCESS_INFORMATION pi;
    if (FindWindowW(L"MMPMediaPlayer", NULL)) return;
    if (CreateProcessW(L"\\My Flash Disk\\MediaPlayer\\MediaPlayer.exe",
                       L"-Mode=RADIO -ShowWindow=1 -Language=\"ger-DEU\"",
                       NULL, NULL, FALSE, 0, NULL, NULL, NULL, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

/* ---- music: SD card or phone, never both
 *
 * The stock phone app sends "pause" to the phone as soon as its music starts, unless the shell's last message 31 said
 * more than 11 (11 = radio off; PhoneApplication.exe 0x182c7c, 0x19f46c). A stock shell that shows up beside us says 11.
 * The media player can leave the phone muted or paused as well; message 24 [11, 0] = unmute, [0, 0] = play (0x182d54). */
static void phone_app_send(int msg, const int *v, int n)
{
    unsigned char d[128];
    int len = shell_encode(d, sizeof d, SHELL_PORT, msg, v, n, NULL);
    if (len) shp_send(G_PHONE_APP, d, len);
}
static void phone_music_enable(void)
{
    int normal = 13;
    if (shell_mode && !phone_in_call()) phone_app_send(31, &normal, -1);
}
void btp_music_allow(void)
{
    static const int unmute[2] = { 11, 0 }, volume[2] = { 7, BT_MUSIC_VOLUME }, play[2] = { 0, 0 };
    if (!shell_mode || phone_in_call()) return;
    phone_music_enable();
    phone_app_send(24, unmute, 2);
    phone_app_send(24, volume, 2);                   /* before "play", which sends the kept volume to the chip */
    phone_app_send(24, play, 2);
}

/* the driver chose FM, AM or DAB on our screen: claimed like the stock shell does (msg 29, source 6, 7, 8), and only
 * until the radio has switched - a claim that stays would pull the radio back after every announcement */
static int car_want;
static DWORD car_since;
void plat_car_source(int source)
{
    plat_log("car radio: source %d wanted", source);
    if (pl.playing) player_toggle();
    if (bt.streaming || bt.play_state == 1) bt_music_key(BT_KEY_PAUSE);
    webradio_stop();
    car_want = source; car_since = GetTickCount();
    pp_car_claim(source == CR_FM ? 6 : source == CR_AM ? 7 : 8);
}

static int music_guard(DWORD now)                       /* twice a second; 1 = redraw */
{
    static int had_web;
    static int was_streaming, player_seen;
    static DWORD told;
    int changed = 0;
    if (now - told > 10000) {
        HWND mp = FindWindowW(L"MMPMediaPlayer", NULL);
        told = now;
        phone_music_enable();
        if (shell_mode && mp && !player_seen) {         /* somebody else started it: for it alone, a voice dialog is on -> it pauses */
            static const int voice[5] = { 0, 1, 0, -1, -1 };
            unsigned char d[128];
            int len = shell_encode(d, sizeof d, SHELL_PORT, 29, voice, 5, NULL);
            if (len) shp_send(G_MEDIA_PLAYER, d, len);
            plat_log("music: the stock media player runs, told to be quiet");
        }
        player_seen = mp != NULL;
    }
    if (shell_mode && !phone_in_call()) {
        int v[2] = { 7, bt_volume_due(now) };
        if (v[1]) { plat_log("music: the chip's volume is %d, set to %d", bt.volume, v[1]); phone_app_send(24, v, 2); }
    }
    webradio_hold(phone_in_call());
    if (wr.wanted && !had_web) {                         /* the web radio was started: everything else off */
        if (pl.playing) { player_toggle(); changed = 1; }
        if (bt.streaming || bt.play_state == 1) bt_music_key(BT_KEY_PAUSE);
    } else if (wr.wanted && pl.playing) { plat_log("music: SD started, web radio off"); webradio_stop(); changed = 1; }
    had_web = wr.wanted;
    if (bt.streaming && !was_streaming && wr.wanted) { plat_log("music: the web radio is on, phone paused"); bt_music_key(BT_KEY_PAUSE); }
    else if (bt.streaming && !was_streaming) {
        if (pl.playing && !ui_music_bt()) { plat_log("music: SD is playing, phone paused"); bt_music_key(BT_KEY_PAUSE); }
        else if (!ui_music_bt()) { ui_set_music_bt(1); changed = 1; plat_log("music: the phone plays, screen set to Bluetooth"); }
    }
    was_streaming = bt.streaming;
    if (ui_music_bt() && pl.playing) { plat_log("music: Bluetooth is selected, SD paused"); player_toggle(); changed = 1; }
    {
        static int last_key = -1, stuck_tries, want_start;
        static DWORD stuck_since, want_since, fine_since;
        radiosrc_in_t in;
        int st, rdy, act, key, winner = audiosm_winner(), phone = bt.a2dp && (bt.streaming || (ui_music_bt() && bt.play_state == 1)), web = wr.wanted && !wr.held;
        audiosm_debug(&st, &in.src, &in.ch, &rdy);
        key = (st & 255) << 24 ^ (in.src & 255) << 16 ^ (in.ch & 255) << 8 ^ rdy << 4 ^ winner;
        if (key != last_key) { last_key = key; plat_log("radio: state %d source %d channel %d ready %d winner %d", st, in.src, in.ch, rdy, winner); }
        in.ready = shell_mode && rdy && ui.car.docked;
        in.playing = pl.playing || phone || web;
        in.busy = phone_in_call() || winner < SND_MEDIA;
        act = radiosrc_tick(&in, now);
        if (act & RS_PAUSE) {
            plat_log("music: the radio plays source %d now, paused", in.src);
            if (pl.playing) player_toggle();
            if (phone) bt_music_key(BT_KEY_PAUSE);
            webradio_stop();
            changed = 1;
        }
        if (act & RS_START) {
            want_start = 1; want_since = now;
            plat_log("music: the driver chose us on the radio");
        }
        if (want_start && (in.playing || !radiosrc_hold() || now - want_since > 120000)) want_start = 0;
        if (car_want && (in.src == car_want || now - car_since > 8000)) {
            plat_log("car radio: source %d after %u ms, wanted %d", in.src, (unsigned)(now - car_since), car_want);
            if (in.src != car_want) ui_toast("Das Autoradio hat nicht umgeschaltet");
            car_want = 0;
            pp_car_claim(-1);
        }
        if (want_start && ui_web_first()) {
            if (espnet_connected()) { want_start = 0; webradio_play(wr.channel); changed = 1; }
        } else if (want_start && !in.busy && !pl.scanning) {        /* the phone may connect only a minute after the start */
            if (!ui_music_bt() && !pl.track_count && bt.a2dp) ui_set_music_bt(1);      /* no songs on the card */
            if (ui_music_bt() ? bt.a2dp : pl.track_count > 0) {
                want_start = 0;
                plat_log("music: %s starts", ui_music_bt() ? "the phone" : "the SD card");
                if (ui_music_bt()) bt_music_key(BT_KEY_PLAY);
                else if (pl.queue_len) player_toggle();
                else player_play_all_shuffled();
                changed = 1;
            }
        }
        pp_web_claim(shell_mode && web && !radiosrc_away());
        pp_bt_claim(shell_mode && !pl.playing && phone && !radiosrc_away());
        pp_hold_claim(radiosrc_hold() ? (ui_music_bt() ? 4 : 0) : -1);
        if (act & RS_AGAIN) { plat_log("music: no channel from the radio yet, asked again"); pp_claim_again(); }
        /* the phone says "playing" but sends no sound: unmute and play once more, twice at most */
        if (!ui_music_bt() || bt.streaming || bt.play_state != 1 || phone_in_call()) {
            stuck_since = now;
            if (!fine_since) fine_since = now | 1;
            if (now - fine_since > 8000) stuck_tries = 0;        /* sound for 2 s only does not count: it went on and off for ever */
        } else if (fine_since = 0, now - stuck_since > 5000 && stuck_tries < 2) { stuck_since = now; stuck_tries++; plat_log("music: the phone plays without sound here, unmuted again"); btp_music_allow(); }
    }
    return changed;
}

/* sound manager (audiosm.c): write view of the vehicle block, named mutexes and events */
static HANDLE bap_mutex, notify_mutex, can_event[8];
void asp_lock_bap(void) { if (bap_mutex) WaitForSingleObject(bap_mutex, INFINITE); }
void asp_unlock_bap(void) { if (bap_mutex) ReleaseMutex(bap_mutex); }
void asp_lock_notify(void) { if (notify_mutex) WaitForSingleObject(notify_mutex, INFINITE); }
void asp_unlock_notify(void) { if (notify_mutex) ReleaseMutex(notify_mutex); }
void asp_set_event(int c) { if (c >= 0 && c < 8 && can_event[c]) SetEvent(can_event[c]); }
uint32_t asp_tick(void) { return GetTickCount(); }
unsigned map_now_ms(void) { return GetTickCount(); }
void asp_wave_master(int on) { waveOutSetVolume(0, on ? 0xFFFFFFFF : 0); }

static uint8_t *shm_rw;                  /* the vehicle block, writable (shell mode only) */

/* only in shell mode, and only if VwCommunicationExe created the block (we never create it) */
static void sound_manager_start(void)
{
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, VWSHM_SIZE, VWSHM_NAME);
    uint8_t *view = NULL;
    int c;
    if (!mapping) return;
    if (GetLastError() != ERROR_ALREADY_EXISTS) { CloseHandle(mapping); return; }
    view = (uint8_t *)MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, VWSHM_SIZE);
    if (!view) return;
    shm_rw = view;
    bap_mutex = CreateMutexW(NULL, FALSE, L"BapAllMutex");
    notify_mutex = CreateMutexW(NULL, FALSE, L"NotificationsMutex");
    for (c = 0; c < 8; c++) {
        wchar_t name[20];
        wsprintfW(name, L"CAN_DATA_EVENT%d", c);
        can_event[c] = CreateEventW(NULL, FALSE, FALSE, name);
    }
    if (bap_mutex && notify_mutex) audiosm_init(view);
}

/* safe mode: the stock shell does everything again, we only keep the watchdog happy */
static DWORD WINAPI safe_heartbeat(LPVOID unused)
{
    (void)unused;
    for (;;) {
        SetEvent(hb_app); SetEvent(hb_evt); SetEvent(shell_hb_cmd);
        Sleep(1000);
    }
    return 0;
}

static void start_stock_shell(void)
{
    PROCESS_INFORMATION pi;
    if (CreateProcessW(L"\\My Flash Disk\\VWUserShell\\VwUserShell.exe", L"-ShowWindow=1",
                       NULL, NULL, FALSE, 0, NULL, NULL, NULL, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

/* ---------------------------------------------------------------- settings (settings.txt in the app folder) */

static void settings_path(wchar_t *path)
{
    wcscpy(path, exe_dir);
    wcscat(path, L"settings.txt");
}

static void settings_load(void)
{
    wchar_t path[MAX_PATH];
    char text[512];
    DWORD got = 0;
    HANDLE h;
    settings_path(path);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    ReadFile(h, text, sizeof text - 1, &got, NULL);
    CloseHandle(h);
    text[got] = 0;
    if (strstr(text, "auto_reconnect=0")) settings.auto_reconnect = 0;
    if (strstr(text, "name_swap=1")) settings.name_swap = 1;
    if (strstr(text, "resume_music=0")) settings.resume_music = 0;
    if (strstr(text, "use_navit=0")) settings.use_navit = 0;
    if (strstr(text, "use_navit=1")) settings.use_navit = 1;
    if (strstr(text, "voice=0")) settings.voice_on = 0;
    if (strstr(text, "cameras=1")) settings.cam_warn = 1;
    {
        const char *p = strstr(text, "radio=");
        if (p && p[6] && p[7] == ',' && p[8] && p[9] == ',') {
            settings.radio_last = 0;                      /* the radio page is gone: the dock opens the music */
            settings.radio_tab = p[8] != '0';
            settings.radio_channel = p[10] >= '0' && p[10] < '0' + WR_CHANNELS ? p[10] - '0' : 0;
            wr.channel = settings.radio_channel;
        }
    }
    {
        const char *p = strstr(text, "esp_port=");
        if (p) { int k; p += 9; for (k = 0; k < 15 && p[k] && p[k] != '\r' && p[k] != '\n'; k++) settings.esp_port[k] = p[k]; settings.esp_port[k] = 0; }
        p = strstr(text, "esp_addr=");
        if (p) { int k; p += 9; for (k = 0; k < 17 && p[k] && p[k] != '\r' && p[k] != '\n'; k++) settings.esp_addr[k] = p[k]; settings.esp_addr[k] = 0; }
        strcpy(bt.module_addr, settings.esp_addr);
        p = strstr(text, "mic=");
        if (p) sscanf(p + 4, "%d,%d", &settings.mic_level, &settings.mic_ns);
        p = strstr(text, "eco_off=");
        if (p) settings.eco_off = atoi(p + 8) != 0;
        p = strstr(text, "hints_off=");
        if (p) sscanf(p + 10, "%d,%d,%d,%d", &settings.speed_warn_off, &settings.ask_off, &settings.break_off, &settings.ice_off);
        p = strstr(text, "route=");
        if (p) sscanf(p + 6, "%d,%d,%d", &settings.avoid_motorway, &settings.eco_route, &settings.night_off);
        p = strstr(text, "theme=");
        if (p) settings.theme = atoi(p + 6) % 3;
        p = strstr(text, "fuel=");
        if (p) sscanf(p + 5, "%d,%d,%d,%d", &settings.fuel_kind, &settings.price[0], &settings.price[1], &settings.price[2]);
        if (settings.fuel_kind < 0 || settings.fuel_kind > 2) settings.fuel_kind = 0;
        p = strstr(text, "lyrics=");
        if (p) settings.lyric_ms = atoi(p + 7);
        if (settings.lyric_ms < -3000 || settings.lyric_ms > 3000) settings.lyric_ms = 0;
        p = strstr(text, "eta=");
        if (p) sscanf(p + 4, "%d,%d,%d", &settings.eta[0], &settings.eta[1], &settings.eta[2]);
        route_factors_set(settings.eta);
    }
}

static int settings_save(void)
{
    wchar_t path[MAX_PATH];
    char text[512];
    DWORD done = 0;
    HANDLE h;
    settings_path(path);
    sprintf(text, "auto_reconnect=%d\r\nname_swap=%d\r\nresume_music=%d\r\nuse_navit=%d\r\nesp_port=%s\r\nvoice=%d\r\ncameras=%d\r\nesp_addr=%s\r\neta=%d,%d,%d\r\nradio=%d,%d,%d\r\nmic=%d,%d\r\neco_off=%d\r\nhints_off=%d,%d,%d,%d\r\nroute=%d,%d,%d\r\ntheme=%d\r\nfuel=%d,%d,%d,%d\r\nlyrics=%d\r\n",
            settings.auto_reconnect, settings.name_swap, settings.resume_music, settings.use_navit, settings.esp_port,
            settings.voice_on, settings.cam_warn, settings.esp_addr, settings.eta[0], settings.eta[1], settings.eta[2],
            settings.radio_last, settings.radio_tab, settings.radio_channel, settings.mic_level & 3, settings.mic_ns & 3, settings.eco_off,
            settings.speed_warn_off != 0, settings.ask_off != 0, settings.break_off != 0, settings.ice_off != 0,
            settings.avoid_motorway != 0, settings.eco_route != 0, settings.night_off != 0, settings.theme,
            settings.fuel_kind, settings.price[0], settings.price[1], settings.price[2], settings.lyric_ms);
    h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    WriteFile(h, text, strlen(text), &done, NULL);
    CloseHandle(h);
    return done == strlen(text);
}

static int platform_command_(int cmd);
int platform_command(int cmd)
{
    int r = platform_command_(cmd);
    plat_log("command %d -> %d", cmd, r);
    return r;
}
static int platform_command_(int cmd)
{
    if (cmd == CMD_SAVE_SETTINGS) return settings_save();
    if (cmd == CMD_ESP_MODE) {   /* the settings switch: Bluetooth on / off without a restart */
        if (!strcmp(settings.esp_port, "bt") && !esp_bt_mode && esp_com == INVALID_HANDLE_VALUE && !esp_file_mode) {
            esp_bt_mode = 1; espbt_init(GetTickCount() - 5000);       /* try right away */
        } else if (strcmp(settings.esp_port, "bt") && esp_bt_mode) {
            esp_bt_mode = 0;   /* stops sending and asking; a link that is up ends at the next restart */
        }
        return 1;
    }
    if (cmd == CMD_ESP_RECONNECT) {
        if (!esp_bt_mode && !esp_net_mode) return 0;
        if (esp_bt_mode && !espnet_connected()) espbt_init(GetTickCount() - 5000);   /* no link: ask for Bluetooth at once */
        espnet_restart();
        return 1;
    }
    if (cmd == CMD_HAVE_NAVIT) return GetFileAttributesW(NAVIT_LAUNCHER) != 0xFFFFFFFF;
    if (cmd == CMD_START_NAVIT) return start_navit();
    if (cmd == CMD_NAVIT_DEST) return navit_destination();
    if (shell_mode && (cmd == CMD_EXIT || cmd == CMD_SHOW_SEAT_MENU))
        return 0;                            /* we ARE the shell: there is nothing underneath */
    switch (cmd) {
    case CMD_EXIT:                           /* "Zur SEAT-Oberflaeche": stay running, stay behind */
    case CMD_SHOW_SEAT_MENU:
        if (!FindWindowW(L"VwUserShell", NULL))
            return 0;
        seat_mode = TRUE;                    /* cleared when the user opens us again (WM_ACTIVATE) */
        return bring_to_front(L"VwUserShell", NULL);
    case CMD_SHOW_NAVIGATION:  return bring_to_front(L"Mobile Navigator", L"Mobile Navigator");
    case CMD_SHOW_PHONE:
        phone_app_wanted = bring_to_front(L"PhoneApplication", L"PhoneApplication");
        return phone_app_wanted;
    case CMD_SHOW_MEDIAPLAYER:
        if (!bring_to_front(L"MMPMediaPlayer", L"MMPMediaPlayer")) start_media_player();
        return 1;
    case CMD_DIAGNOSTICS_ON:   return diag_start();
    case CMD_DIAGNOSTICS_OFF:  diag_stop(); return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- vehicle and phone name */

static VwSharedMemory *shared;
static VwSharedMemory car_copy;

#define WIDE(text) L ## text
#define BLOCK(name, field) \
    { WIDE("Message" #name "Mutex"), offsetof(VwSharedMemory, field), \
      sizeof ((VwSharedMemory *)0)->field.data + (sizeof ((VwSharedMemory *)0)->field.data + 7) / 8 }
static const struct { const wchar_t *mutex; unsigned offset, size; } blocks[] = {
    BLOCK(RadioInit, radioInit), BLOCK(Bsg3, bsg3), BLOCK(GwMotor, gwMotor), BLOCK(Motor7, motor7),
    BLOCK(GwKombi, gwKombi), BLOCK(BsgKombi, bsgKombi), BLOCK(Mfa1, mfa1), BLOCK(Mfa2, mfa2),
    BLOCK(KombiK1, kombiK1), BLOCK(GwAnt2, gwAnt2), BLOCK(GwAnt1, gwAnt1),
};

static void *attach_mapping(const wchar_t *name, DWORD size)
{
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, size, name);
    if (mapping && GetLastError() == ERROR_ALREADY_EXISTS)
        return MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size);
    if (mapping)
        CloseHandle(mapping);                /* we created it: nobody fills it, don't keep it */
    return NULL;
}

static int read_car(void)
{
    car_t before = ui.car;
    unsigned k;

    if (!shared && !(shared = (VwSharedMemory *)attach_mapping(VWSHM_NAME, VWSHM_SIZE)))
        return 0;
    for (k = 0; k < sizeof blocks / sizeof blocks[0]; k++) {
        HANDLE mutex = CreateMutexW(NULL, FALSE, blocks[k].mutex);
        if (!mutex)
            continue;
        if (WaitForSingleObject(mutex, 50) == WAIT_OBJECT_0) {   /* never block the UI */
            memcpy((BYTE *)&car_copy + blocks[k].offset, (BYTE *)shared + blocks[k].offset, blocks[k].size);
            ReleaseMutex(mutex);
        }
        CloseHandle(mutex);
    }
    car_decode(&car_copy, &ui.car);
    before.accel_valid = ui.car.accel_valid;    /* the acceleration changes all the time: no redraw for it alone */
    before.accel_cms2 = ui.car.accel_cms2;
    return memcmp(&before, &ui.car, sizeof before) != 0;
}

/* steering-wheel keys, 10 times a second: MessageMflTasten keeps press counters (docs/car/can-signals.md 3.10) that
 * whoever reads them clears, as VwCom's own readers do (slot 0x1C8 / 0x1CC: read and reset). Nobody else reads them
 * while the stock media player is not running; without clearing they would stop at 0xFF. */
static void wheel_poll(void)
{
    static HANDLE mutex;
    static unsigned char last_code;
    unsigned char d[7];
    int key = 0, clear = 0, k, valid = 1;
    if (!shared) return;
    if (!mutex && !(mutex = CreateMutexW(NULL, FALSE, L"MessageMflTastenMutex"))) return;
    if (WaitForSingleObject(mutex, 20) != WAIT_OBJECT_0) return;
    memcpy(d, shared->mflTasten.data, 7);
    for (k = 0; k <= 4; k++) if (!VW_BYTE_VALID(shared->mflTasten, k)) valid = 0;
    if (valid) {
        key = dr_wheel(d, &clear);
        if (clear && shm_rw) memset(shm_rw + ((BYTE *)shared->mflTasten.data - (BYTE *)shared) + 1, 0, 4);
    }
    ReleaseMutex(mutex);
    if (valid && d[0] != last_code) {    /* every new code once: tells which key is which */
        last_code = d[0];
        plat_log("wheel: code 0x%02X, counters %u %u %u %u", d[0], d[1], d[2], d[3], d[4]);
    }
    if (key) { ui_wheel(key); present(); }
}

void plat_voice_assist(int on) { btp_voice(on); }

/* ziele.txt and fahrten.txt next to the program */
static void text_path(const char *name, wchar_t *path)
{
    size_t n;
    wcscpy(path, exe_dir);
    n = wcslen(path);
    while (*name && n < MAX_PATH - 1) path[n++] = (wchar_t)(unsigned char)*name++;
    path[n] = 0;
}

int plat_load_text(const char *name, char *buf, int size)
{
    wchar_t path[MAX_PATH];
    DWORD got = 0;
    HANDLE h;
    text_path(name, path);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    ReadFile(h, buf, size - 1, &got, NULL);
    CloseHandle(h);
    buf[got] = 0;
    return (int)got;
}

int plat_save_text(const char *name, const char *text)
{
    wchar_t path[MAX_PATH];
    DWORD done = 0;
    HANDLE h;
    text_path(name, path);
    h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    WriteFile(h, text, strlen(text), &done, NULL);
    CloseHandle(h);
    return done == strlen(text);
}

static const unsigned char *device_info;

static int read_phone_name(void)
{
    char name[sizeof ui.phone_name];
    int len, i, o = 0;

    if (!phone_connected())
        return 0;
    if (!device_info && !(device_info = (const unsigned char *)attach_mapping(L"DeviceInfoShareMemory", 0x400)))
        return 0;
    len = device_info[0];
    if (len > 0x80) len = 0x80;
    for (i = 0; i < len && o < (int)sizeof name - 3; i++) {   /* 8-bit chars -> UTF-8 */
        unsigned char c = device_info[1 + i];
        if (!c) break;
        if (c < 0x20) continue;
        if (c < 0x80) name[o++] = (char)c;
        else { name[o++] = (char)(0xC0 | c >> 6); name[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    name[o] = 0;
    if (!strcmp(name, ui.phone_name))
        return 0;
    strcpy(ui.phone_name, name);
    return 1;
}

/* ---------------------------------------------------------------- debug log (platform_file.h)
 * debug.txt next to the program, the three starts before as debug-1..3.txt. plat_log only copies
 * the line into a buffer; a writer thread puts it on the flash once a second (writing and flushing
 * every line on the UI thread cost a flash write per line, seen as stalls). A hard crash loses
 * at most the last second. */
static HANDLE dbg_file = INVALID_HANDLE_VALUE, dbg_wake;
static CRITICAL_SECTION dbg_lock;
static DWORD dbg_t0, dbg_size, dbg_dropped;
#define DBG_MAX (2 * 1024 * 1024)
#define DBG_BUF 65536
static char dbg_buf[DBG_BUF], dbg_out[DBG_BUF];
static int dbg_len;

static DWORD WINAPI dbg_writer(LPVOID p)
{
    (void)p;
    for (;;) {
        int n;
        DWORD written, dropped;
        WaitForSingleObject(dbg_wake, 1000);
        EnterCriticalSection(&dbg_lock);
        n = dbg_len; memcpy(dbg_out, dbg_buf, n); dbg_len = 0;
        dropped = dbg_dropped; dbg_dropped = 0;
        LeaveCriticalSection(&dbg_lock);
        if (dropped) {
            char l[64];
            int k = sprintf(l, "-- %lu log lines lost (buffer full) --\r\n", (unsigned long)dropped);
            WriteFile(dbg_file, l, k, &written, NULL);
        }
        if (n) { WriteFile(dbg_file, dbg_out, n, &written, NULL); FlushFileBuffers(dbg_file); }
    }
    return 0;
}

static void dbg_open(const wchar_t *dir)
{
    wchar_t path[MAX_PATH], from[MAX_PATH], to[MAX_PATH];
    int k;
    HANDLE t;
    InitializeCriticalSection(&dbg_lock);
    wcscpy(path, dir); wcscat(path, L"debug-vorher.txt");
    DeleteFileW(path);                        /* the old name (before 2026-12-11 22:00) */
    for (k = 3; k >= 1; k--) {                /* keep the last three starts */
        swprintf(to, L"%sdebug-%d.txt", dir, k);
        if (k > 1) swprintf(from, L"%sdebug-%d.txt", dir, k - 1);
        else swprintf(from, L"%sdebug.txt", dir);
        if (k == 3) DeleteFileW(to);
        MoveFileW(from, to);
    }
    wcscpy(path, dir); wcscat(path, L"debug.txt");
    dbg_t0 = GetTickCount();
    dbg_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    if (dbg_file == INVALID_HANDLE_VALUE) {   /* a second copy runs (safe-mode shell + menu start) */
        wcscpy(path, dir); wcscat(path, L"debug-app.txt");
        dbg_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    }
    if (dbg_file == INVALID_HANDLE_VALUE) return;
    dbg_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    t = CreateThread(NULL, 0, dbg_writer, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

void plat_log(const char *fmt, ...)
{
    char line[400];
    int n;
    va_list ap;
    SYSTEMTIME t;
    if (dbg_file == INVALID_HANDLE_VALUE || dbg_size > DBG_MAX) return;
    GetLocalTime(&t);
    n = _snprintf(line, sizeof line - 2, "%02d:%02d:%02d %7lu ", t.wHour, t.wMinute, t.wSecond,
                  (unsigned long)(GetTickCount() - dbg_t0));
    va_start(ap, fmt);
    n += _vsnprintf(line + n, sizeof line - 2 - n, fmt, ap);
    va_end(ap);
    if (n < 0 || n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\r'; line[n++] = '\n';
    EnterCriticalSection(&dbg_lock);
    if (dbg_len + n + 20 > DBG_BUF) dbg_dropped++;
    else {
        memcpy(dbg_buf + dbg_len, line, n); dbg_len += n;
        dbg_size += n;
        if (dbg_size > DBG_MAX) { memcpy(dbg_buf + dbg_len, "-- log full --\r\n", 16); dbg_len += 16; }
    }
    LeaveCriticalSection(&dbg_lock);
    if (dbg_len > DBG_BUF / 2) SetEvent(dbg_wake);
}

/* ---------------------------------------------------------------- performance log
 * What the unit spends its time on, so "it does not react" can be explained afterwards:
 *   - every message the window thread handles is timed; one over 300 ms is logged as "slow" with
 *     the drawing time inside it, and the time a touch waited in the queue before it was handled
 *   - a watch thread (higher priority) notices when the window thread is stuck in one message
 *     for over a second and logs the phase it is in and whether the CPU was busy (computing) or
 *     idle (waiting: flash, a lock, the Bluetooth DLL)
 *   - every 10 s a "perf" line: CPU load, memory, drawings, touches, map cache */
DWORD WINAPI GetIdleTime(void);
typedef struct { DWORD n, sum, max; } pf_t;
static pf_t pf_draw, pf_map, pf_blit, pf_timer, pf_touch_wait, pf_touch_run;
static DWORD pf_slow, pf_stalls, pf_msgs, pf_skips;
static void pf_skipped(void) { pf_skips++; }
DWORD last_busy_ms;                           /* window thread busy in the last report period */
static volatile const char *pf_phase = "start";
static volatile DWORD pf_msg_t0, pf_msg_id, pf_msg_w;
static volatile int pf_busy;
static DWORD pf_msg_draw, pf_msg_map, pf_msg_draws;

static void pf_add(pf_t *p, DWORD v) { p->n++; p->sum += v; if (v > p->max) p->max = v; }
static DWORD pf_avg(const pf_t *p) { return p->n ? p->sum / p->n : 0; }
void plat_phase(const char *name) { pf_phase = name; }

static const char *pf_msg_name(DWORD m, DWORD w)
{
    static char b[24];
    switch (m) {
    case WM_TIMER: return w == TIMER_CLOCK ? "timer clock" : w == TIMER_CAR ? "timer car" : w == TIMER_FRAME ? "timer frame" : "timer";
    case WM_LBUTTONDOWN: return "touch down";
    case WM_LBUTTONUP: return "touch up";
    case WM_MOUSEMOVE: return "touch move";
    case WM_PAINT: return "paint";
    case WM_BT: return "bt";
    case WM_GPSFIX: return "gps";
    }
    sprintf(b, "msg 0x%lx", (unsigned long)m);
    return b;
}

static DWORD WINAPI pf_watch(LPVOID p)
{
    DWORD reported_at = 0, idle0 = 0, seen_t0 = 0;
    (void)p;
    for (;;) {
        DWORD now, busy_ms;
        Sleep(250);
        now = GetTickCount();
        if (!pf_busy) { seen_t0 = 0; continue; }
        if (pf_msg_t0 != seen_t0) { seen_t0 = pf_msg_t0; reported_at = 0; idle0 = GetIdleTime(); }
        busy_ms = now - seen_t0;
        if (busy_ms >= 1000 && (!reported_at || now - reported_at >= 4000)) {
            DWORD idle = GetIdleTime() - idle0;
            reported_at = now;
            pf_stalls++;
            if (idle0 == 0xFFFFFFFF)
                plat_log("STALL: window thread %lu ms in \"%s\" (phase %s)",
                         (unsigned long)busy_ms, pf_msg_name(pf_msg_id, pf_msg_w), (const char *)pf_phase);
            else
                plat_log("STALL: window thread %lu ms in \"%s\" (phase %s), CPU idle %lu%% meanwhile -> %s",
                         (unsigned long)busy_ms, pf_msg_name(pf_msg_id, pf_msg_w), (const char *)pf_phase,
                         (unsigned long)(idle * 100 / busy_ms),
                         idle * 100 / busy_ms > 50 ? "waiting (flash, lock or Bluetooth DLL)" : "computing");
            SetEvent(dbg_wake);
        }
    }
    return 0;
}

static void pf_start(void)
{
    HANDLE t = CreateThread(NULL, 0, pf_watch, NULL, 0, NULL);
    if (t) { SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); CloseHandle(t); }
}

static void pf_msg_begin(const MSG *m)
{
    pf_msg_id = m->message; pf_msg_w = (DWORD)m->wParam;
    pf_msg_draw = pf_msg_map = pf_msg_draws = 0;
    pf_phase = "handler";
    pf_msg_t0 = GetTickCount();
    pf_busy = 1;
}

static void pf_msg_end(const MSG *m)
{
    DWORD now = GetTickCount(), run = now - pf_msg_t0, wait = pf_msg_t0 - m->time;
    pf_busy = 0;
    pf_msgs++;
    last_busy_ms += run;
    if (m->message == WM_LBUTTONDOWN || m->message == WM_LBUTTONUP) {
        pf_add(&pf_touch_wait, wait > 600000 ? 0 : wait);
        pf_add(&pf_touch_run, run);
        if (wait > 300 || run > 300)
            plat_log("touch %s: waited %lu ms in the queue, handled in %lu ms", m->message == WM_LBUTTONDOWN ? "down" : "up",
                     (unsigned long)wait, (unsigned long)run);
    } else if (m->message == WM_TIMER)
        pf_add(&pf_timer, run);
    if (run > 300) {
        pf_slow++;
        plat_log("slow: \"%s\" took %lu ms (%lu drawings: %lu ms, map %lu ms), last phase %s",
                 pf_msg_name(m->message, (DWORD)m->wParam), (unsigned long)run, (unsigned long)pf_msg_draws,
                 (unsigned long)pf_msg_draw, (unsigned long)pf_msg_map, (const char *)pf_phase);
    }
    pf_phase = "idle";
}

static DWORD pf_part[3];
static unsigned pf_clock(void) { return GetTickCount(); }
static void pf_drawn(DWORD draw, DWORD blit, DWORD cpu)
{
    DWORD map = map_last_draw_ms();
    unsigned c, d, o;
    ui_draw_times(&c, &d, &o);
    pf_part[0] += c; pf_part[1] += d; pf_part[2] += o;
    if (draw > 300) plat_log("draw: %lu ms (own CPU %lu ms, the rest other programs) on screen %d = content %u (map %lu) + dock %u + overlays %u, blit %lu",
                             (unsigned long)draw, (unsigned long)cpu, ui_screen(), c, ui_screen() == SCREEN_NAVI ? (unsigned long)map : 0UL, d, o, (unsigned long)blit);
    pf_add(&pf_draw, draw); pf_add(&pf_blit, blit);
    pf_msg_draws++; pf_msg_draw += draw;
    if (ui_screen() == SCREEN_NAVI) { pf_add(&pf_map, map); pf_msg_map += map; }
}

static void pf_report(void)                   /* every 10 s */
{
    extern DWORD last_busy_ms;
    static DWORD last_t, last_idle;
    DWORD now = GetTickCount(), idle = GetIdleTime(), q = GetQueueStatus(QS_ALLINPUT);
    MEMORYSTATUS ms;
    unsigned hits = 0, misses = 0;
    char cpu[16];
    ms.dwLength = sizeof ms;
    GlobalMemoryStatus(&ms);
    map_cache_stats(&hits, &misses);
    if (last_t && idle != 0xFFFFFFFF && now > last_t && idle - last_idle <= now - last_t)      /* not across a standby */
        sprintf(cpu, "%lu%%", (unsigned long)(100 - (idle - last_idle) * 100 / (now - last_t)));
    else strcpy(cpu, "?");
    plat_log("perf: cpu %s, mem load %lu%% free %lu KB | %lu msgs, slow %lu, stalls %lu, drawings left to a touch %lu | draws %lu avg %lu max %lu ms,"
             " map avg %lu max %lu, blit avg %lu | timer avg %lu max %lu | touches %lu wait avg %lu max %lu run avg %lu max %lu"
             " | cache %u/%u | screen %d queue 0x%lx",
             cpu, (unsigned long)ms.dwMemoryLoad, (unsigned long)(ms.dwAvailPhys / 1024),
             (unsigned long)pf_msgs, (unsigned long)pf_slow, (unsigned long)pf_stalls, (unsigned long)pf_skips,
             (unsigned long)pf_draw.n, (unsigned long)pf_avg(&pf_draw), (unsigned long)pf_draw.max,
             (unsigned long)pf_avg(&pf_map), (unsigned long)pf_map.max, (unsigned long)pf_avg(&pf_blit),
             (unsigned long)pf_avg(&pf_timer), (unsigned long)pf_timer.max,
             (unsigned long)pf_touch_wait.n, (unsigned long)pf_avg(&pf_touch_wait), (unsigned long)pf_touch_wait.max,
             (unsigned long)pf_avg(&pf_touch_run), (unsigned long)pf_touch_run.max,
             hits, misses, ui_screen(), (unsigned long)q);
    last_t = now; last_idle = idle;
    memset(&pf_draw, 0, sizeof pf_draw); memset(&pf_map, 0, sizeof pf_map); memset(&pf_blit, 0, sizeof pf_blit);
    memset(&pf_timer, 0, sizeof pf_timer); memset(&pf_touch_wait, 0, sizeof pf_touch_wait);
    memset(&pf_touch_run, 0, sizeof pf_touch_run);
    {
        unsigned bp, fp, gl, gms;
        gfx_stats(&bp, &fp, &gl, &gms);
        static DWORD cpu_last;
        DWORD cpu_now = thread_cpu_ms();
        plat_log("perf gfx: content %lu ms, dock %lu ms, overlays %lu ms | blended %u Kpx, filled %u Kpx, glyphs rasterised %u in %u ms"
                 " | window thread busy %lu%% of the time, own CPU %lu%%",
                 (unsigned long)pf_part[0], (unsigned long)pf_part[1], (unsigned long)pf_part[2], bp / 1000, fp / 1000, gl, gms,
                 (unsigned long)(last_busy_ms * 100 / 10000), (unsigned long)((cpu_now - cpu_last) * 100 / 10000));
        cpu_last = cpu_now;
        plat_log("perf gfx kinds: %s | map alone %u times, map parts %s", gfx_cost_text(), map_only, map_draw_stats());
        map_only = 0;
        esp_report();
        pf_part[0] = pf_part[1] = pf_part[2] = 0;
    }
    pf_msgs = pf_slow = pf_stalls = pf_skips = 0;
    last_busy_ms = 0;
}
struct thread_job { void (*fn)(void *); void *arg; };
static DWORD WINAPI thread_main(LPVOID p)
{
    struct thread_job j = *(struct thread_job *)p;
    free(p);
    j.fn(j.arg);
    return 0;
}
int plat_thread(void (*fn)(void *), void *arg)
{
    struct thread_job *j = malloc(sizeof *j);
    HANDLE t;
    if (!j) return -1;
    j->fn = fn; j->arg = arg;
    t = CreateThread(NULL, 0, thread_main, j, 0, NULL);
    if (!t) { free(j); return -1; }
    SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);   /* the UI and the heartbeats stay first */
    CloseHandle(t);
    return 0;
}

/* ---------------------------------------------------------------- boot log
 * boot.txt in our folder: the first 3 minutes of each shell start (what is in front, whether we
 * paint), so a black screen on the unit can be explained afterwards. Rewritten at every start. */
static HANDLE boot_log_file = INVALID_HANDLE_VALUE;
static DWORD boot_log_t0;
static void boot_log(const char *fmt, ...)
{
    char line[256];
    int n;
    DWORD written;
    va_list ap;
    if (dbg_file != INVALID_HANDLE_VALUE) {           /* everything also into debug.txt */
        va_start(ap, fmt);
        _vsnprintf(line, sizeof line - 1, fmt, ap);
        line[sizeof line - 1] = 0;
        va_end(ap);
        plat_log("boot: %s", line);
    }
    if (boot_log_file == INVALID_HANDLE_VALUE || GetTickCount() - boot_log_t0 > 180000) return;
    n = _snprintf(line, sizeof line - 2, "%6lu ", (unsigned long)(GetTickCount() - boot_log_t0));
    va_start(ap, fmt);
    n += _vsnprintf(line + n, sizeof line - 2 - n, fmt, ap);
    va_end(ap);
    if (n < 0 || n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\r'; line[n++] = '\n';
    WriteFile(boot_log_file, line, n, &written, NULL);
    FlushFileBuffers(boot_log_file);
}
static void boot_log_open(const wchar_t *dir)
{
    wchar_t path[MAX_PATH];
    wcscpy(path, dir);
    wcscat(path, L"boot.txt");
    boot_log_t0 = GetTickCount();
    boot_log_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
}
static void boot_log_front(void)
{
    HWND f = GetForegroundWindow();
    wchar_t cls[64] = L"", title[64] = L"";
    char c8[64], t8[64];
    int k;
    if (boot_log_file == INVALID_HANDLE_VALUE) return;
    if (f) { GetClassNameW(f, cls, 63); GetWindowTextW(f, title, 63); }
    for (k = 0; k < 63 && cls[k]; k++) c8[k] = cls[k] < 128 ? (char)cls[k] : '?';
    c8[k] = 0;
    for (k = 0; k < 63 && title[k]; k++) t8[k] = title[k] < 128 ? (char)title[k] : '?';
    t8[k] = 0;
    boot_log("front: %s \"%s\" ours=%d visible=%d screen=%d", c8, t8, f == window, IsWindowVisible(window), ui_screen());
}

/* ---------------------------------------------------------------- stock shell in shell mode */

/* every running program with its parent, for finding who started something */
/* toolhelp.dll is loaded only here: linked statically the exe did not start at all in the
 * emulator ("Unable to import library COREDLL.dll") */
typedef HANDLE (WINAPI *snap_fn)(DWORD, DWORD);
typedef BOOL (WINAPI *walk_fn)(HANDLE, PROCESSENTRY32 *);
typedef BOOL (WINAPI *close_fn)(HANDLE);
/* why = NULL: no list in the log. Returns the process id of the stock shell, 0 = not running */
static DWORD log_processes(const char *why)
{
    PROCESSENTRY32 e;
    HMODULE th = LoadLibraryW(L"toolhelp.dll");
    snap_fn snap_create = th ? (snap_fn)GetProcAddressW(th, L"CreateToolhelp32Snapshot") : NULL;
    walk_fn first = th ? (walk_fn)GetProcAddressW(th, L"Process32First") : NULL;
    walk_fn next = th ? (walk_fn)GetProcAddressW(th, L"Process32Next") : NULL;
    close_fn snap_close = th ? (close_fn)GetProcAddressW(th, L"CloseToolhelp32Snapshot") : NULL;
    HANDLE snap;
    DWORD stock = 0;
    char line[400];
    int used = 0, k;
    if (!snap_create || !first || !next) { if (why) plat_log("procs (%s): toolhelp.dll not usable", why); if (th) FreeLibrary(th); return 0; }
    snap = snap_create(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) { if (why) plat_log("procs (%s): no snapshot", why); FreeLibrary(th); return 0; }
    e.dwSize = sizeof e;
    if (why) plat_log("procs (%s): name pid parent", why);
    if (first(snap, &e))
        do {
            char name[40];
            for (k = 0; k < 39 && e.szExeFile[k]; k++) name[k] = e.szExeFile[k] < 128 ? (char)e.szExeFile[k] : '?';
            name[k] = 0;
            if (strstr(name, "UserShell.exe")) stock = e.th32ProcessID;
            if (!why) continue;
            used += snprintf(line + used, sizeof line - used, "%s %lx %lx; ", name,
                             (unsigned long)e.th32ProcessID, (unsigned long)e.th32ParentProcessID);
            if (used > (int)sizeof line - 80) { plat_log("procs: %s", line); used = 0; }
        } while (next(snap, &e));
    if (used) plat_log("procs: %s", line);
    if (snap_close) snap_close(snap); else CloseHandle(snap);
    FreeLibrary(th);
    return stock;
}

/* we are the shell, yet a stock shell window shows up now and then (device log 2026-12-12, about
 * 40 s after boot, who starts it is not known). Log who runs, and take the screen back: its
 * pop-ups (battery, standby) are ours to show now (shellsvc.c). */
/* The other programs start the stock shell with StartApplication("VwUserShell"), which first looks for a window of that
 * class and title and starts the program only when there is none (devkit appcom.md §7). So we own such a window: never
 * visible, and whoever brings it to the front gets our screen. The stock shell then is not started at all. */
static HWND standin;

static LRESULT CALLBACK standin_procedure(HWND w, UINT message, WPARAM wparam, LPARAM lparam)
{
    static DWORD said;
    if (message == WM_CLOSE) return 0;
    if (message == WM_SHOWWINDOW && wparam && window) {
        if (!said || GetTickCount() - said > 10000) { said = GetTickCount(); plat_log("stand-in: the stock shell was called, we came instead"); }
        PostMessageW(w, WM_APP, 0, 0);
    }
    if (message == WM_ACTIVATE && LOWORD(wparam) != WA_INACTIVE && window) PostMessageW(w, WM_APP, 0, 0);   /* also when it comes after the hiding */
    if (message == WM_APP) {
        ShowWindow(w, SW_HIDE);
        SetForegroundWindow(window);
        return 0;
    }
    return DefWindowProcW(w, message, wparam, lparam);
}

static void standin_open(HINSTANCE instance)
{
    WNDCLASSW c;
    memset(&c, 0, sizeof c);
    c.lpfnWndProc = standin_procedure;
    c.hInstance = instance;
    c.lpszClassName = L"VwUserShell";
    RegisterClassW(&c);
    standin = CreateWindowExW(0, L"VwUserShell", L"VwUserShell", WS_POPUP, 0, 0, 1, 1, NULL, NULL, instance, NULL);
    plat_log("stand-in for the stock shell: %s", standin ? "ready" : "FAILED");
}

static void stock_shell_watch(int secs)
{
    static int ended, listed;
    static DWORD looked_at;
    MEMORYSTATUS before, after;
    HANDLE proc;
    DWORD pid, now = GetTickCount();
    if (looked_at && now - looked_at < (secs < 300 ? 5000u : 60000u)) return;
    looked_at = now;
    if (!listed && secs >= 90) { listed = 1; pid = log_processes("90 s after the start"); }
    else pid = log_processes(NULL);
    if (!pid || pid == GetCurrentProcessId() || ended >= 20) return;
    /* Nothing of it is needed: ModernShell does its work, and two shells get each other's messages. The link to the
     * car is another program (VwCommunicationExe.exe) and keeps running. Not WM_CLOSE: its way out may switch the
     * unit off. The file stays on the unit for the safe mode (start_stock_shell). */
    if (ended < 2) log_processes("stock shell runs although we are the shell");
    before.dwLength = after.dwLength = sizeof before;
    GlobalMemoryStatus(&before);
    proc = OpenProcess(0, FALSE, pid);
    if (proc) {
        ended++;
        plat_log("stock shell ended (%d. time, %d s): %d", ended, secs, TerminateProcess(proc, 0));
        CloseHandle(proc);
        Sleep(50);
        GlobalMemoryStatus(&after);
        plat_log("memory free %lu -> %lu KB", (unsigned long)(before.dwAvailPhys / 1024), (unsigned long)(after.dwAvailPhys / 1024));
    }
    if (window && GetForegroundWindow() != window) { SetForegroundWindow(window); present(); }
}

/* The stock phone app (PhoneApplication.exe, started hidden by the watchdog) brings its own window to
 * the front for every call and stays there (device log 2026-12-16, 15:39 and 15:46). Our call view
 * answers and hangs up itself, so the app goes back to being hidden; it keeps running for the call
 * sound and its watchdog heartbeat. Not when the driver opened it from our menu. */
static int phone_app_watch(void)
{
    static DWORD said_at;
    HWND phone, front = GetForegroundWindow();
    DWORD a = 0, b = 0;
    if (!window || front == window) { phone_app_wanted = 0; return 0; }
    if (!front || phone_app_wanted) return 0;
    phone = FindWindowW(L"PhoneApplication", L"PhoneApplication");
    if (!phone) phone = FindWindowW(L"PhoneApplication", NULL);
    if (!phone) return 0;
    GetWindowThreadProcessId(phone, &a);
    GetWindowThreadProcessId(front, &b);
    if (a != b) return 0;                        /* another program is in front, e.g. Navit */
    ShowWindow(front, SW_HIDE);
    if (front != phone) ShowWindow(phone, SW_HIDE);
    ShowWindow(window, SW_SHOW);
    SetForegroundWindow(window);
    if (!said_at || GetTickCount() - said_at > 5000) plat_log("took the screen back from the stock phone app");
    said_at = GetTickCount();
    return 1;
}

/* ---------------------------------------------------------------- start guard */

/* With Autostart=1 a program that dies at start would come back at every boot. Guard:
 *  - NOAUTO file in our folder: no start in the first 3 minutes after boot (= the autostart)
 *  - starts.txt counts starts that did not reach 60 s of running; at 3, autostart stops.
 *    A start from the menu ("more") later on always works and resets the counter. */
#define BOOT_WINDOW_MS 180000

static void guard_path(wchar_t *path, const wchar_t *name)
{
    wcscpy(path, exe_dir);
    wcscat(path, name);
}

static int guard_read(void)
{
    wchar_t path[MAX_PATH];
    char text[8] = { 0 };
    DWORD got = 0;
    HANDLE f;
    guard_path(path, L"starts.txt");
    f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    ReadFile(f, text, sizeof text - 1, &got, NULL);
    CloseHandle(f);
    return text[0] >= '0' && text[0] <= '9' ? text[0] - '0' : 0;
}

static void guard_write(int n)
{
    wchar_t path[MAX_PATH];
    char c = (char)('0' + (n > 9 ? 9 : n));
    DWORD written;
    HANDLE f;
    guard_path(path, L"starts.txt");
    f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return;
    WriteFile(f, &c, 1, &written, NULL);
    CloseHandle(f);
}

/* returns 0 if this start must not go on */
static int guard_start(void)
{
    wchar_t path[MAX_PATH];
    int n;
    boot_start = GetTickCount() < BOOT_WINDOW_MS;
    if (!boot_start) {
        guard_write(0);
        return 1;
    }
    guard_path(path, L"NOAUTO");
    if (GetFileAttributesW(path) != 0xFFFFFFFF)
        return 0;
    n = guard_read();
    if (n >= 3) {
        /* The stock menu autostarts us once after boot (NgAppInfo Autostart=1): that first start
         * is refused, so a start that crashes cannot repeat. Any further start in the same boot is
         * the driver tapping "Neue Oberflaeche": it always works and clears the counter (before
         * 2026-12-12 it was refused for 3 minutes, silently). The safe-mode shell process keeps
         * the event alive for the whole boot, so "already signalled" means "not the first". */
        HANDLE once = CreateEventW(NULL, TRUE, FALSE, L"ModernShellRefusedOnce");
        if (once && GetLastError() == ERROR_ALREADY_EXISTS && WaitForSingleObject(once, 0) == WAIT_OBJECT_0) {
            CloseHandle(once);
            plat_log("guard: started from the menu after the refused autostart, counter cleared");
            guard_write(0);
            return 1;
        }
        if (once) { SetEvent(once); CloseHandle(once); }
        plat_log("guard: %d short starts, autostart refused (tap \"Neue Oberflaeche\" to start)", n);
        return 0;
    }
    guard_write(n + 1);
    return 1;
}

static void update_clock(void)
{
    SYSTEMTIME now;
    GetLocalTime(&now);
    ui.hour = now.wHour;
    ui.minute = now.wMinute;
    ui.date_month = now.wMonth;
    ui.date_day = now.wDay;
    ui.weekday = now.wDayOfWeek;
}

/* ---------------------------------------------------------------- window */

static LRESULT CALLBACK window_procedure(HWND w, UINT message, WPARAM wparam, LPARAM lparam)
{
    {   /* boot log: which messages arrive how often (first 3 minutes) */
        static UINT ids[16];
        static unsigned counts[16];
        static DWORD last;
        int k;
        if (boot_log_file != INVALID_HANDLE_VALUE) {
            for (k = 0; k < 16 && ids[k] && ids[k] != message; k++) {}
            if (k < 16) { ids[k] = message; counts[k]++; }
            if (GetTickCount() - last > 5000) {
                char t[200];
                int n = 0;
                last = GetTickCount();
                for (k = 0; k < 16 && ids[k] && n < 180; k++)
                    n += _snprintf(t + n, sizeof t - n, "%X:%u ", ids[k], counts[k]);
                t[n < (int)sizeof t ? n : (int)sizeof t - 1] = 0;
                boot_log("msgs %s", t);
                memset(ids, 0, sizeof ids); memset(counts, 0, sizeof counts);
            }
        }
    }
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(w, &paint);
        static int paints;
        BOOL ok = BitBlt(dc, 0, 0, GFX_W, GFX_H, frame_dc, 0, 0, SRCCOPY);
        EndPaint(w, &paint);
        if (paints < 3 || (paints % 50) == 0) boot_log("paint %d, blit %d", paints, ok);
        paints++;
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_ACTIVATE:
        if (LOWORD(wparam) != WA_INACTIVE)
            seat_mode = FALSE;               /* the user is back (menu "more", or our own raise) */
        return 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
        if (wparam == 0x5F /* VK_SLEEP: the power key, sent to every window */ && shell_mode) {
            if (message == WM_KEYUP || !shell.key_down) plat_log("power key %s", message == WM_KEYDOWN ? "down" : "up");
            shell_power_key(message == WM_KEYDOWN, GetTickCount());
            redraw_owed = 1;
            return 0;
        }
        break;
    case WM_LBUTTONDOWN:
        SetCapture(w);
        /* the pressed look is skipped when the lift-off is already waiting (a short tap on a
         * busy unit): it would cost a whole drawing nobody sees */
        if (ui_touch_down((short)LOWORD(lparam), (short)HIWORD(lparam))) {
            if (input_waiting()) { redraw_owed = 1; pf_skipped(); } else present();
        }
        return 0;
    case WM_MOUSEMOVE:
        if ((wparam & MK_LBUTTON) && ui_touch_move((short)LOWORD(lparam), (short)HIWORD(lparam))) {
            if (input_waiting()) { redraw_owed = 1; pf_skipped(); } else present();
        }
        return 0;
    case WM_BT:
        if (shell_mode && !safe_mode && phone_app_watch()) redraw_owed = 1;
        bt_changed = 1;                      /* drawn by the next timer tick (coalesces bursts) */
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        if ((ui_touch_up((short)LOWORD(lparam), (short)HIWORD(lparam)) || redraw_owed) && window) {
            if (input_waiting()) { redraw_owed = 1; pf_skipped(); } else present();
        }
        return 0;
    case WM_GPSFIX: {
        gps_fix_t *fix = (gps_fix_t *)lparam;
        static unsigned fixes, last_log;
        static int was_valid = -1;
        if (fix->valid != was_valid) { plat_log("gps: %s", fix->valid ? "fix" : "no fix (searching)"); was_valid = fix->valid; }
        if (fix->valid) {
            ui.pos_lat = fix->lat;
            ui.pos_lon = fix->lon;
            ui.pos_ms = GetTickCount();
            ui.pos_motion = 1; ui.pos_kmh = fix->kmh; ui.pos_course = fix->course;
            ui.pos_valid = 1;
            fixes++;
            if (GetTickCount() - last_log > 60000) {
                last_log = GetTickCount();
                plat_log("gps: %u fixes, now %.5f %.5f %.0f km/h", fixes, fix->lat, fix->lon, fix->kmh);
            }
        }
        LocalFree(fix);
        return 0;
    }
    case WM_APPCOM: {
        unsigned char *d = (unsigned char *)lparam;
        int id, changed;
        if (shell_mode && audiosm_datagram(d, (int)wparam)) changed = 0, id = 29;
        else changed = appcom_handle(d, (int)wparam, &id);
        diag_datagram(d, (int)wparam);
        {   /* log: the first 3 of each message id, then a count per id every 60 s */
            static unsigned short seen[64], cnt[64];
            static DWORD last;
            int k;
            for (k = 0; k < 64 && seen[k] && seen[k] != (unsigned short)id; k++) {}
            if (k < 64) {
                if (!seen[k]) seen[k] = (unsigned short)id;
                if (++cnt[k] <= 3) plat_log("appcom msg %d (%d bytes)%s", id, (int)wparam,
                                            id == 11012 ? (ui.pos_valid ? " gps ok" : " gps not valid") : "");
            }
            if (GetTickCount() - last > 60000) {
                char t[300];
                int n = 0;
                last = GetTickCount();
                for (k = 0; k < 64 && seen[k] && n < 280; k++) n += _snprintf(t + n, sizeof t - n, "%u:%u ", seen[k], cnt[k]);
                t[n < (int)sizeof t ? n : (int)sizeof t - 1] = 0;
                plat_log("appcom counts %s", t);
            }
        }
        if (id == 31 && appcom_first_int == 11) phone_music_enable();        /* from a stock shell: see there */
        if (id == 31 && appcom_first_int >= 0)
            overlay_changed(appcom_first_int);
        if (id == 4 && !phone_connected())
            ui.phone_name[0] = 0;
        LocalFree(d);
        if (changed) present();
        return 0;
    }
    case WM_TIMER:
        if (wparam == TIMER_CLOCK) {
            int h = ui.hour, m = ui.minute;
            static int secs;
            secs++;
            if (secs <= 30 || secs % 10 == 0) boot_log_front();
            if (shell_mode && !safe_mode) stock_shell_watch(secs);
            pinfind_tick();                  /* debug pin finder (bt_ce.c), idle unless started */
            pinfind_auto_tick(secs);
            /* the SEAT boot animation (loading dots) is a top-most window that the stock shell ends
             * when it is ready; nobody else does, so it would cover us for ever: end it */
            if (shell_mode && secs <= 600) {
                static int splash_tries;
                HWND splash = FindWindowW(L"SPLASHANIMATION", NULL);
                if (splash) {
                    DWORD pid = 0;
                    splash_tries++;
                    boot_log("splash animation found (%d)", splash_tries);
                    ShowWindow(splash, SW_HIDE);
                    PostMessageW(splash, WM_QUIT, 0, 0);     /* what the stock shell sends (devkit boot-and-supervision.md) */
                    PostMessageW(splash, WM_CLOSE, 0, 0);
                    if (splash_tries >= 3) {
                        HANDLE proc;
                        GetWindowThreadProcessId(splash, &pid);
                        proc = pid ? OpenProcess(0, FALSE, pid) : NULL;
                        if (proc) { boot_log("splash animation ended: %d", TerminateProcess(proc, 0)); CloseHandle(proc); }
                    }
                    SetForegroundWindow(w);
                    present();
                }
            }
            /* shell mode, first 3 minutes: nobody else may keep the screen (navigon starting up
             * comes to the front on the unit, while the stock shell would hide it) */
            if (shell_mode && secs <= 30 && !seat_mode && !overlay_on && GetForegroundWindow() != w) {
                boot_log("raising ours");
                ShowWindow(w, SW_SHOW);
                SetForegroundWindow(w);
                present();
            }
            update_clock();
            if (h != ui.hour || m != ui.minute) present();
            if (secs % 10 == 0) pf_report();
        } else if (wparam == TIMER_WHEEL) {
            wheel_poll();
        } else if (wparam == TIMER_CAR) {
            int changed = read_car() | read_phone_name(), s = ui_screen(), min_was = ui.minute;
            static int paused_by_call, tick, last_overlay;
                static int pops;
            ui.now_ms = GetTickCount();
            update_clock();
            if (ui.minute != min_was) changed = 1;   /* after standby this timer comes before the clock's own */
            if (shell_mode) {
                int overlay;
                static int sound_started;
                SetEvent(hb_app);                /* watchdog heartbeat 1: the window thread runs */
                SetEvent(hb_evt);                /* heartbeat 3 too: the AppCom thread only beats when a datagram
                                                    arrives (CE ignores its receive time-out), and a quiet bus
                                                    got us killed after 30 s (Freeze report 2026-12-11) */
                plat_phase("shell");
                {   /* battery, every 5 s (battdrvr polls the PMIC once a second) */
                    static unsigned bat_at;
                    if (ui.now_ms - bat_at > 5000) {
                        /* looked up at run time: imported directly, the exe did not load at all
                         * in the emulator ("Unable to import library COREDLL.dll") */
                        typedef BOOL (WINAPI *power_fn)(SYSTEM_POWER_STATUS_EX *, BOOL);
                        static power_fn get_power;
                        static int looked;
                        SYSTEM_POWER_STATUS_EX ps;
                        bat_at = ui.now_ms;
                        if (!looked) {
                            HMODULE core = GetModuleHandleW(L"coredll.dll");
                            looked = 1;
                            get_power = core ? (power_fn)GetProcAddressW(core, L"GetSystemPowerStatusEx") : NULL;
                            plat_log("battery: status function %s", get_power ? "found" : "missing, no battery warnings");
                        }
                        if (get_power && get_power(&ps, TRUE)) {
                            int pct = ps.BatteryLifePercent <= 100 ? ps.BatteryLifePercent : -1;
                            int onbat = ps.ACLineStatus == AC_LINE_OFFLINE;
                            if (pct != shell.battery_percent || onbat != shell.on_battery)
                                plat_log("battery: %d %%, %s", pct, onbat ? "on battery" : "external power");
                            shell.battery_percent = pct;
                            shell.on_battery = onbat;
                        }
                    }
                }
                pops += carpop_tick(ui.now_ms);
                shell_tick(ui.now_ms);
                if (!sound_started && GetTickCount() - started_at > 3000) { sound_started = 1; sound_manager_start(); }
                plat_phase("sound");
                audiosm_tick();
                if (diag_file != INVALID_HANDLE_VALUE) {   /* sound log: radio state changes */
                    static int last = -2;
                    int st, sr, chn, rdy, key;
                    audiosm_debug(&st, &sr, &chn, &rdy);
                    key = ((st & 0xFF) << 24) ^ ((sr & 0xFF) << 16) ^ ((chn & 0xFF) << 8) ^ (rdy << 1) ^ audiosm_winner();
                    if (key != last) {
                        char line[96];
                        last = key;
                        sprintf(line, "%lu SOUND state=%d src=%d ch=%d ready=%d winner=%d\r\n",
                                (unsigned long)GetTickCount(), st, sr, chn, rdy, audiosm_winner());
                        diag_write(line);
                    }
                }
                overlay = shell.standby_running * 1000 + shell_standby_seconds_left() + shell_overlay() * 100000 + ui.car.doors * 13 + pops * 1000000;
                if (overlay != last_overlay) { last_overlay = overlay; changed = 1; }
                {   /* door picture / standby countdown over another program (Navit): come to the
                     * front for it, and give the screen back when it ends */
                    static HWND before;
                    int up = shell_overlay() != OV_NONE;
                    if (up && !before) {
                        HWND f = GetForegroundWindow();
                        before = f && f != w ? f : w;
                        if (before != w) SetForegroundWindow(w);
                    } else if (!up && before) {
                        if (before != w && IsWindow(before) && GetForegroundWindow() == w) SetForegroundWindow(before);
                        before = NULL;
                    }
                }
                if (!safe_mode) changed |= phone_app_watch();
            } else
                home_watch();
            plat_phase("bt");
            bt_ce_tick();
            plat_phase("esp");
            changed |= esp_poll(ui.now_ms);
            if (bt_silent(ui.now_ms)) esp_set_track("", "", "");             /* an old title would hide what Spotify plays now */
            else esp_set_track(bt.track_artist, bt.track_title, bt.track_album);   /* $TRACK for the ESP32 */
            changed |= espcover_update();
            esp_watch(ui.now_ms);
            esp_tick(ui.now_ms, ui.pos_valid && ui.now_ms - ui.pos_ms < 10000, ui.pos_lat, ui.pos_lon,
                     ui_kmh(), ui_course());
            plat_phase("player");
            player_tick(ui.now_ms);
            plat_phase("voice");
            voice_tick();
            if (bt.available && !bt.name[0] && ui.phone_name[0]) strcpy(bt.name, ui.phone_name);
            /* music pauses for a call and continues afterwards */
            if (phone_in_call() && pl.playing) { player_toggle(); paused_by_call = 1; }
            else if (!phone_in_call() && paused_by_call) { paused_by_call = 0; if (!pl.playing && !ui_music_bt()) player_toggle(); }
            changed |= music_guard(GetTickCount());
            plat_phase("ui_tick");
            changed |= ui_tick() | bt_changed | player_redraw_wanted();
            {   /* the player stopping by itself (end of the list) changes the Play button */
                static int last_playing = -1, last_current = -2;
                if (pl.playing != last_playing || pl.current != last_current) {
                    last_playing = pl.playing; last_current = pl.current; changed = 1;
                }
            }
            bt_changed = 0;
            /* moving parts: progress bars, call timer, library scan - once a second */
            if (++tick % 2 == 0 && (phone_in_call() || pl.scanning)) changed = 1;
            if (changed || redraw_owed) {
                if (input_waiting()) { redraw_owed = 1; pf_skipped(); }
                else present();
            } else if (tick % 2 == 0 && (pl.playing || bt.play_state == 1) && s == SCREEN_MEDIA && !input_waiting()) present_progress();
            if (ui_wants_frames() && !frame_timer_on) { SetTimer(w, TIMER_FRAME, 100, NULL); frame_timer_on = 1; }
        } else if (wparam == TIMER_FRAME) {
            ui.now_ms = GetTickCount();
            int f;
            plat_phase("frame");
            f = ui_frame();
            if (f || redraw_owed) {
                if (input_waiting()) { redraw_owed = 1; pf_skipped(); }
                else if (f == 2 && !redraw_owed) present_map();
                else present();
            }
            if (!ui_wants_frames()) { KillTimer(w, TIMER_FRAME); frame_timer_on = 0; }
            else {   /* up to 10 pictures a second, but at least a third of the time free
                      * between two: touches and Bluetooth come first (input_waiting() above) */
                unsigned d = (unsigned)last_present_ms, ms = d < 67 ? 100 - d : d / 2;
                if (bt.streaming) ms = d < 75 ? 150 - d : d;     /* the phone plays: at least half of the time free for the sound */
                SetTimer(w, TIMER_FRAME, ms < 20 ? 20 : ms > 400 ? 400 : ms, NULL);
            }
        } else if (wparam == TIMER_GUARD) {
            KillTimer(w, TIMER_GUARD);
            guard_write(0);
        }
        return 0;
    case WM_DESTROY:
        pinfind_stop();                      /* puts a blinking test pin back */
        audio_ce_stop();
        KillTimer(w, TIMER_CLOCK);
        KillTimer(w, TIMER_CAR);
        KillTimer(w, TIMER_WHEEL);
        KillTimer(w, TIMER_GUARD);
        KillTimer(w, TIMER_FRAME);
        diag_stop();
        window = NULL;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, message, wparam, lparam);
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPWSTR command_line, int show)
{
    WNDCLASSW window_class;
    WSADATA winsock;
    MSG message;
    wchar_t *slash;
    HWND running;

    (void)previous; (void)command_line; (void)show;

    /* a second start (menu tapped again) only brings the running copy to the front */
    running = FindWindowW(CLASS_NAME, TITLE);
    if (running) {
        ShowWindow(running, SW_SHOW);
        SetForegroundWindow(running);
        return 0;
    }

    GetModuleFileNameW(NULL, exe_dir, MAX_PATH);
    slash = wcsrchr(exe_dir, L'\\');
    if (slash) slash[1] = 0;

    shell_mode = command_line && wcsstr(command_line, L"-ShellMode") != NULL;
    dbg_open(exe_dir);
    pf_start();
    gfx_set_clock(pf_clock);
    {   /* what the unit has to work with */
        ULARGE_INTEGER avail, total, freeb;
        MEMORYSTATUS ms;
        ms.dwLength = sizeof ms;
        GlobalMemoryStatus(&ms);
        plat_log("unit: RAM %lu KB, free %lu KB; idle counter %s", (unsigned long)(ms.dwTotalPhys / 1024),
                 (unsigned long)(ms.dwAvailPhys / 1024), GetIdleTime() == 0xFFFFFFFF ? "missing" : "ok");
        if (GetDiskFreeSpaceExW(exe_dir, &avail, &total, &freeb))
            plat_log("unit: flash free %lu MB of %lu MB", (unsigned long)(avail.QuadPart >> 20), (unsigned long)(total.QuadPart >> 20));
    }
    if (shell_mode) boot_log_open(exe_dir);
    boot_log("start, tick %lu, shell mode %d, starts %d", (unsigned long)GetTickCount(), shell_mode, guard_read());
    if (shell_mode) {
        int n = guard_read();
        hb_app = CreateEventW(NULL, FALSE, FALSE, L"ModernShellAppThreadAlive");
        shell_hb_cmd = CreateEventW(NULL, FALSE, FALSE, L"ModernShellCommandThreadAlive");
        hb_evt = CreateEventW(NULL, FALSE, FALSE, L"ModernShellEventThreadAlive");
        if (n >= 3) {                        /* crashed 3 times early: stock shell, heartbeats only */
            HANDLE t;
            safe_mode = 1;
            /* held for the whole boot: lets guard_start tell the autostart from a later tap */
            CreateEventW(NULL, TRUE, FALSE, L"ModernShellRefusedOnce");
            plat_log("guard: %d short starts, safe mode: stock shell", n);
            start_stock_shell();
            t = CreateThread(NULL, 0, safe_heartbeat, NULL, 0, NULL);
            if (t) CloseHandle(t);
            for (;;) Sleep(60000);
        }
        guard_write(n + 1);                  /* cleared after 60 s of running (TIMER_GUARD) */
    } else if (!guard_start())
        return 0;                            /* SEAT menu stays as it is */
    started_at = GetTickCount();

    if (load_fonts() || create_frame()) {
        boot_log("fonts or frame failed");
        return 1;                            /* exit quietly: never crash the unit */
    }
    boot_log("fonts and frame ok");

    ui_init();
    update_clock();
    shell_init(shell_mode);
    settings_load();
    esp_start();
    bt_init();
    bt.reconnect_enabled = settings.auto_reconnect;
    bt_name_swap = settings.name_swap;
    {   /* our folder as UTF-8, for the library index and the resume point */
        int k, n = 0;
        for (k = 0; exe_dir[k] && n < (int)sizeof player_data_dir - 1; k++)
            player_data_dir[n++] = exe_dir[k] < 0x80 ? (char)exe_dir[k] : '_';
        player_data_dir[n] = 0;
    }
    boot_log("settings, esp, bt ok");
    player_init();
    boot_log("player ok");
    {   /* own navigation map (map/build_nav.py): the SD card first (room for all of Germany; the
         * app folder holds a small region map), then the app folder */
        char mp[300];
        static const char *const names[3] = { "karte.msz", "karte.msm", "bremen.msm" };   /* .msz: packed (Germany) */
        int k, ok = 0;
        for (k = 0; k < 3 && !ok; k++) {
            _snprintf(mp, sizeof mp, "\\Storage Card\\%s", names[k]);
            ok = map_load(mp) == 0;
            if (!ok) { _snprintf(mp, sizeof mp, "%s%s", player_data_dir, names[k]); ok = map_load(mp) == 0; }
        }
        boot_log("map %s: %s", ok ? "loaded" : "none", ok ? mp : "-");
    }
    {   /* spoken prompts and speed cameras, next to the program */
        char vp[300];
        _snprintf(vp, sizeof vp, "%svoice\\", player_data_dir);
        voice_init(vp);
        _snprintf(vp, sizeof vp, "%sblitzer.bin", player_data_dir);
        if (cam_load("\\Storage Card\\blitzer.bin")) cam_load(vp);   /* the SD card's belong to its map */
    }
    audio_ce_start();
    webradio_ce_start();
    /* the SD card is not read for music: only Bluetooth music (owner's wish, 2026-12-21) */

    memset(&window_class, 0, sizeof window_class);
    window_class.lpfnWndProc = window_procedure;
    window_class.hInstance = instance;
    window_class.lpszClassName = CLASS_NAME;
    RegisterClassW(&window_class);

    window = CreateWindowExW(0, CLASS_NAME, TITLE, WS_POPUP | WS_VISIBLE,
                             0, 0, GFX_W, GFX_H, NULL, NULL, instance, NULL);
    if (!window) {
        boot_log("CreateWindow failed %lu", (unsigned long)GetLastError());
        return 1;
    }
    SetForegroundWindow(window);
    boot_log("window created");
    if (shell_mode) standin_open(instance);
    CloseHandle(CreateThread(NULL, 0, gps_thread, NULL, 0, NULL));
    boot_log_front();
    front_at = GetTickCount();
    bt_ce_start(window);                     /* loads nfBT.dll on this thread: its events arrive here */

    read_car();
    SetTimer(window, TIMER_CLOCK, 1000, NULL);
    SetTimer(window, TIMER_CAR, 500, NULL);
    SetTimer(window, TIMER_WHEEL, 100, NULL);
    SetTimer(window, TIMER_GUARD, 60000, NULL);
    if (!WSAStartup(MAKEWORD(2, 2), &winsock)) {
        HANDLE t = CreateThread(NULL, 0, appcom_thread, (LPVOID)APPCOM_PORT, 0, NULL);
        if (t) CloseHandle(t);
        if (shell_mode) {                    /* what the other programs send to "VwUserShell" */
            t = CreateThread(NULL, 0, appcom_thread, (LPVOID)SHELL_PORT, 0, NULL);
            if (t) CloseHandle(t);
        }
    }
    present();

    while (GetMessageW(&message, NULL, 0, 0)) {
        /* taps from a time when the program stood still belong to a picture that is gone: all at once they did things nobody
         * wanted (device log 2026-12-16: up to 3.5 s old) */
        if (message.message == WM_LBUTTONDOWN || message.message == WM_MOUSEMOVE || message.message == WM_LBUTTONUP) {
            static int stale;
            if (message.message == WM_LBUTTONDOWN) {
                DWORD age = GetTickCount() - message.time;
                stale = age > 1200 && age < 60000;
                if (stale) plat_log("touch: dropped, %u ms old", (unsigned)age);
            }
            if (stale) { if (message.message == WM_LBUTTONUP) stale = 0; continue; }
        }
        pf_msg_begin(&message);
        TranslateMessage(&message);
        DispatchMessageW(&message);
        pf_msg_end(&message);
    }
    return (int)message.wParam;
}
