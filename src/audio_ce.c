/* audio_ce - sound output of the own music player on the unit (Windows CE), file access with
 * UTF-8 paths, and the sound-manager claim so the car radio switches to the unit.
 *
 * Playback: one thread decodes MP3 (Helix, fixed point) into 4 buffers of ~90 ms and queues
 * them on its own waveOut stream. The device master volume is never touched (the stock shell
 * owns it: during a phone call it sets it to 0, which silences us too, as intended).
 *
 * Sound claim: AppCom message 29 [prio 6, type 3 multimedia, released, source 0 SD, -1] to the
 * group "Volume" (4nsf-devkit media-audio.md §5 / §11.2). Prio 6 is one step politer than the
 * stock media player (5). The shell then asks the radio for source 0x0F, channel 4. */
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>

#include "media.h"
#include "player.h"
#include "platform_file.h"

void webradio_duck(int on);                 /* webradio_ce.c */

#define BUFFERS     4
#define BUF_SAMPLES 8192                    /* interleaved 16-bit samples per buffer */
#define OWN_PORT    27115
#define PRIO        6

static CRITICAL_SECTION lock;
static HANDLE thread, wake;
static media_decoder_t *dec;
static HWAVEOUT out;
static WAVEHDR hdr[BUFFERS];
static short pcm[BUFFERS][BUF_SAMPLES];
static int queued[BUFFERS];
static int rate, channels, paused, at_end, ended, base_ms, running = 1;
static SOCKET udp = INVALID_SOCKET;
HANDLE shell_hb_cmd;                          /* set by platform_ce.c in shell mode */

/* ---------------------------------------------------------------- files */

static void to_wide(const char *s, wchar_t *w, int size)
{
    int n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && n + 1 < size) {
        unsigned c = *p++;
        if (c >= 0xE0 && p[0] && p[1]) { c = (c & 0x0F) << 12 | (p[0] & 0x3F) << 6 | (p[1] & 0x3F); p += 2; }
        else if (c >= 0xC0 && p[0]) { c = (c & 0x1F) << 6 | (p[0] & 0x3F); p += 1; }
        w[n++] = (wchar_t)c;
    }
    w[n] = 0;
}

static void to_utf8(const wchar_t *w, char *s, int size)
{
    int n = 0;
    for (; *w && n + 4 < size; w++) {
        unsigned c = *w;
        if (c < 0x80) s[n++] = (char)c;
        else if (c < 0x800) { s[n++] = (char)(0xC0 | c >> 6); s[n++] = (char)(0x80 | (c & 0x3F)); }
        else { s[n++] = (char)(0xE0 | c >> 12); s[n++] = (char)(0x80 | ((c >> 6) & 0x3F)); s[n++] = (char)(0x80 | (c & 0x3F)); }
    }
    s[n] = 0;
}

FILE *plat_fopen(const char *path)
{
    wchar_t w[300];
    to_wide(path, w, 300);
    return _wfopen(w, L"rb");
}

int plat_list_dir(const char *dir, plat_dir_fn fn, void *ctx)
{
    wchar_t pattern[300];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    char name[300];
    to_wide(dir, pattern, 290);
    wcscat(pattern, L"\\*");
    h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
        to_utf8(fd.cFileName, name, sizeof name);
        fn(ctx, name, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return 0;
}

/* ---------------------------------------------------------------- sound claim */

/* [29, [prio, type, released, source, -1]] to every member of group Volume */
void appcom_send29(int prio, int type, int released, int source)
{
    plat_log("appcom 29 (sound claim): prio %d type %d released %d source %d", prio, type, released, source);
    static const unsigned short group[] = { 27011, 27015, 27017, 27018, 27019 };
    DWORD datagram[] = { 0, OWN_PORT, 4, 2, 8, 29, 4, 5,
                         8, 0, 8, 0, 8, 0, 8, 0, 8, (DWORD)-1 };
    struct sockaddr_in to;
    int k;
    if (udp == INVALID_SOCKET) udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp == INVALID_SOCKET) return;
    datagram[9] = (DWORD)prio; datagram[11] = (DWORD)type; datagram[13] = (DWORD)released; datagram[15] = (DWORD)source;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (k = 0; k < (int)(sizeof group / sizeof group[0]); k++) {
        to.sin_port = htons(group[k]);
        sendto(udp, (char *)datagram, sizeof datagram, 0, (struct sockaddr *)&to, sizeof to);
    }
}

/* the radio listens to us while the SD player (source 0) or the phone's Bluetooth music (4) runs */
static int sd_on, bt_on, web_on, car_as = -1, hold_src = -1;
static int claimed = -1;                            /* source, -1 = none */
static void claim_update(void)
{
    int want = car_as >= 0 ? car_as : sd_on || web_on ? 0 : bt_on ? 4 : hold_src;
    if (claimed == want) return;
    appcom_send29(PRIO, 3, want < 0, want < 0 ? claimed : want);
    claimed = want;
}
void pp_sound_claim(int on) { sd_on = on; claim_update(); }
void pp_bt_claim(int on) { bt_on = on; claim_update(); }
void pp_web_claim(int on) { web_on = on; claim_update(); }
void pp_car_claim(int as) { car_as = as; claim_update(); }
void pp_hold_claim(int source) { hold_src = source; claim_update(); }
void pp_claim_again(void) { if (claimed >= 0) appcom_send29(PRIO, 3, 0, claimed); }

/* ---------------------------------------------------------------- output */

static void close_out(void)
{
    int k;
    if (!out) return;
    waveOutReset(out);
    for (k = 0; k < BUFFERS; k++)
        if (hdr[k].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(out, &hdr[k], sizeof hdr[k]);
    waveOutClose(out);
    out = NULL;
    memset(queued, 0, sizeof queued);
}

static int open_out(int r, int ch)
{
    WAVEFORMATEX fmt;
    memset(&fmt, 0, sizeof fmt);
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = (WORD)ch;
    fmt.nSamplesPerSec = r;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = (WORD)(ch * 2);
    fmt.nAvgBytesPerSec = r * ch * 2;
    {
        MMRESULT mr = waveOutOpen(&out, WAVE_MAPPER, &fmt, (DWORD)wake, 0, CALLBACK_EVENT);
        plat_log("audio out %d Hz %d ch: waveOutOpen %u", r, ch, (unsigned)mr);
        if (mr != MMSYSERR_NOERROR) { out = NULL; return -1; }
    }
    rate = r; channels = ch;
    return 0;
}

/* fills and queues every free buffer; called with the lock held */
static void feed(void)
{
    int k;
    if (!dec || paused) return;
    for (k = 0; k < BUFFERS; k++) {
        int n;
        if (queued[k] && !(hdr[k].dwFlags & WHDR_DONE)) continue;
        if (queued[k]) { waveOutUnprepareHeader(out, &hdr[k], sizeof hdr[k]); queued[k] = 0; }
        if (at_end) continue;
        n = media_decode(dec, pcm[k], BUF_SAMPLES);
        if (n <= 0) { at_end = 1; continue; }
        if (!out || media_rate(dec) != rate || media_channels(dec) != channels) {
            close_out();
            if (open_out(media_rate(dec), media_channels(dec))) { at_end = 1; continue; }
        }
        memset(&hdr[k], 0, sizeof hdr[k]);
        hdr[k].lpData = (LPSTR)pcm[k];
        hdr[k].dwBufferLength = n * 2;
        waveOutPrepareHeader(out, &hdr[k], sizeof hdr[k]);
        waveOutWrite(out, &hdr[k], sizeof hdr[k]);
        queued[k] = 1;
    }
    if (at_end) {
        int busy = 0;
        for (k = 0; k < BUFFERS; k++) busy |= queued[k] && !(hdr[k].dwFlags & WHDR_DONE);
        if (!busy) ended = 1;
    }
}

static DWORD WINAPI audio_thread(LPVOID unused)
{
    (void)unused;
    while (running) {
        WaitForSingleObject(wake, 200);
        if (shell_hb_cmd) SetEvent(shell_hb_cmd);      /* watchdog heartbeat 2 (shell mode) */
        EnterCriticalSection(&lock);
        feed();
        LeaveCriticalSection(&lock);
    }
    return 0;
}

/* ---------------------------------------------------------------- spoken prompts (voice.h)
 *
 * A thread of their own: decode the whole prompt (a few seconds, < 400 KB PCM), claim the radio's
 * announcement channel the way navitsnd.dll does for Navit (AppCom 29 [2, type 2 advice, 0, -1]),
 * wait CLAIM_LEAD for the radio to switch, lower the own music, play on a separate waveOut
 * stream, and release VOICE_RELEASE ms after the last prompt (a following one keeps the claim). */
#define VOICE_PRIO     2
#define CLAIM_LEAD     300
#define VOICE_RELEASE  900
#define VOICE_MAX      (22050 * 10)                 /* samples: 10 s mono at 22 kHz */

static HANDLE voice_wake, voice_done_evt;
static char voice_path[300];
static volatile int voice_pending, voice_playing;

static DWORD WINAPI voice_thread(LPVOID unused)
{
    static short vpcm[VOICE_MAX + 4096];
    int claimed = 0;
    unsigned last_end = 0;
    (void)unused;
    for (;;) {
        DWORD w = WaitForSingleObject(voice_wake, claimed ? 100 : INFINITE);
        if (!running) break;
        if (w == WAIT_TIMEOUT) {
            if (claimed && !voice_pending && GetTickCount() - last_end > VOICE_RELEASE) {
                appcom_send29(VOICE_PRIO, 2, 1, -1);
                EnterCriticalSection(&lock);
                if (out) waveOutSetVolume(out, 0xFFFFFFFF);    /* music back to full */
                webradio_duck(0);
                LeaveCriticalSection(&lock);
                claimed = 0;
            }
            continue;
        }
        if (!voice_pending) continue;
        {
            char path[300];
            media_decoder_t *d;
            int n = 0, got, vr, vc;
            HWAVEOUT vo = NULL;
            WAVEHDR vh;
            WAVEFORMATEX fmt;
            strcpy(path, voice_path);
            voice_pending = 0;
            d = media_open(path);
            if (!d) { plat_log("voice: cannot open %s", path); voice_playing = 0; continue; }
            while (n < VOICE_MAX && (got = media_decode(d, vpcm + n, 4096)) > 0) n += got;
            vr = media_rate(d); vc = media_channels(d);
            media_close(d);
            if (n <= 0 || vr <= 0) { voice_playing = 0; continue; }
            if (!claimed) {
                appcom_send29(VOICE_PRIO, 2, 0, -1);
                claimed = 1;
                Sleep(CLAIM_LEAD);
            }
            EnterCriticalSection(&lock);
            if (out) waveOutSetVolume(out, 0x40004000);          /* music to a quarter */
            webradio_duck(1);
            LeaveCriticalSection(&lock);
            memset(&fmt, 0, sizeof fmt);
            fmt.wFormatTag = WAVE_FORMAT_PCM; fmt.nChannels = (WORD)vc; fmt.nSamplesPerSec = vr;
            fmt.wBitsPerSample = 16; fmt.nBlockAlign = (WORD)(vc * 2); fmt.nAvgBytesPerSec = vr * vc * 2;
            if (waveOutOpen(&vo, WAVE_MAPPER, &fmt, (DWORD)voice_done_evt, 0, CALLBACK_EVENT) == MMSYSERR_NOERROR) {
                memset(&vh, 0, sizeof vh);
                vh.lpData = (LPSTR)vpcm; vh.dwBufferLength = n * 2;
                waveOutPrepareHeader(vo, &vh, sizeof vh);
                waveOutWrite(vo, &vh, sizeof vh);
                while (!(vh.dwFlags & WHDR_DONE) && running)
                    WaitForSingleObject(voice_done_evt, 200);
                waveOutUnprepareHeader(vo, &vh, sizeof vh);
                waveOutClose(vo);
            } else plat_log("voice: waveOutOpen failed");
            last_end = GetTickCount();
            voice_playing = 0;
        }
    }
    return 0;
}

int vp_play(const char *path)
{
    if (!voice_wake) return -1;
    strncpy(voice_path, path, sizeof voice_path - 1);
    voice_playing = 1;
    voice_pending = 1;
    SetEvent(voice_wake);
    return 0;
}

int vp_busy(void) { return voice_playing; }

void audio_ce_start(void)
{
    InitializeCriticalSection(&lock);
    wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    voice_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    voice_done_evt = CreateEventW(NULL, FALSE, FALSE, NULL);
    CloseHandle(CreateThread(NULL, 0, voice_thread, NULL, 0, NULL));
    thread = CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);
    if (thread) SetThreadPriority(thread, THREAD_PRIORITY_ABOVE_NORMAL);
}

void audio_ce_stop(void)
{
    pp_stop();
    pp_sound_claim(0);
}

int pp_open(const char *path)
{
    int r = -1;
    EnterCriticalSection(&lock);
    close_out();
    if (dec) { media_close(dec); dec = NULL; }
    dec = media_open(path);
    at_end = 0; ended = 0; paused = 0; base_ms = 0;
    if (dec) r = 0;
    LeaveCriticalSection(&lock);
    plat_log("decoder open %s: %s", path, dec ? "ok" : "FAILED");
    SetEvent(wake);
    return r;
}

void pp_pause(int p)
{
    EnterCriticalSection(&lock);
    paused = p;
    if (out) { if (p) waveOutPause(out); else waveOutRestart(out); }
    LeaveCriticalSection(&lock);
    SetEvent(wake);
}

void pp_stop(void)
{
    EnterCriticalSection(&lock);
    close_out();
    if (dec) { media_close(dec); dec = NULL; }
    at_end = 1; ended = 0;
    LeaveCriticalSection(&lock);
}

int pp_seek(int ms)
{
    int r = -1;
    EnterCriticalSection(&lock);
    if (dec) {
        if (out) {                              /* drop what is queued; the counter restarts at 0 */
            int k;
            waveOutReset(out);
            for (k = 0; k < BUFFERS; k++)
                if (queued[k]) { waveOutUnprepareHeader(out, &hdr[k], sizeof hdr[k]); queued[k] = 0; }
            if (paused) waveOutPause(out);
        }
        r = media_seek_ms(dec, ms);
        base_ms = ms;
        at_end = 0; ended = 0;
    }
    LeaveCriticalSection(&lock);
    SetEvent(wake);
    return r;
}

int pp_position_ms(void)
{
    MMTIME t;
    int ms = base_ms;
    EnterCriticalSection(&lock);
    if (out && rate) {
        t.wType = TIME_SAMPLES;
        if (waveOutGetPosition(out, &t, sizeof t) == MMSYSERR_NOERROR && t.wType == TIME_SAMPLES)
            ms = base_ms + (int)((__int64)t.u.sample * 1000 / rate);
    }
    LeaveCriticalSection(&lock);
    return ms;
}

int pp_duration_ms(void)
{
    int ms;
    EnterCriticalSection(&lock);
    ms = dec ? media_duration_ms(dec) : 0;
    LeaveCriticalSection(&lock);
    return ms;
}

int pp_ended(void) { return ended; }
