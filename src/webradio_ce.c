/* webradio_ce - the threads and the sound of the web radio (webradio.h) on the unit. Two threads: one fills the
 * ring buffer from the network, one decodes and plays on a waveOut stream of its own, so neither the window nor
 * the SD player waits for it. */
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>

#include "espnet.h"
#include "media.h"
#include "webradio.h"

void plat_log(const char *fmt, ...);

#define BUFFERS     4
#define BUF_SAMPLES 8192                 /* 93 ms at 44.1 kHz stereo */

static HANDLE net_wake, play_wake;
static HWAVEOUT out;
static WAVEHDR hdr[BUFFERS];
static short pcm[BUFFERS][BUF_SAMPLES];
static int queued[BUFFERS], rate, channels;
static volatile int ducked, player_idle = 1, link_up;   /* player_idle: the play thread does not touch the ring */

static int active(void) { return wr.wanted && !wr.held; }
void wrp_wake(void) { if (net_wake) { SetEvent(net_wake); SetEvent(play_wake); } }
void webradio_duck(int on) { ducked = on; if (play_wake) SetEvent(play_wake); }

/* ---------------------------------------------------------------- network */

static SOCKET dial(void)
{
    struct sockaddr_in to;
    struct timeval tv;
    fd_set wr_set, ex;
    u_long nonblocking = 1;
    int small_window = 32768;
    SOCKET s;
    if (!espnet_connected()) { strcpy(wr.error, "Datenmodul nicht verbunden"); return INVALID_SOCKET; }
    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(WR_PORT);
    to.sin_addr.s_addr = inet_addr(espnet_host());
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char *)&small_window, sizeof small_window);
    ioctlsocket(s, FIONBIO, &nonblocking);
    if (connect(s, (struct sockaddr *)&to, sizeof to) == SOCKET_ERROR) {
        FD_ZERO(&wr_set); FD_ZERO(&ex); FD_SET(s, &wr_set); FD_SET(s, &ex);
        tv.tv_sec = 5; tv.tv_usec = 0;
        if (WSAGetLastError() != WSAEWOULDBLOCK || select(0, NULL, &wr_set, &ex, &tv) <= 0 || !FD_ISSET(s, &wr_set)) {
            closesocket(s);
            strcpy(wr.error, "Datenmodul ohne Radio (neue Version n\xC3\xB6tig)");
            return INVALID_SOCKET;
        }
    }
    return s;
}

static void receive(SOCKET s, int channel)
{
    static char part[4096];
    char hello[16];
    unsigned last_rx = GetTickCount(), since = last_rx, got = 0;
    sprintf(hello, "RADIO %d\n", channel);
    if (send(s, hello, (int)strlen(hello), 0) == SOCKET_ERROR) return;
    while (active() && wr.channel == channel) {
        fd_set rd;
        struct timeval tv;
        int n, room = wr_room();
        if (room < (int)sizeof part) { Sleep(60); last_rx = GetTickCount(); continue; }   /* full: TCP slows the ESP32 down */
        FD_ZERO(&rd); FD_SET(s, &rd);
        tv.tv_sec = 0; tv.tv_usec = 200000;
        n = select(0, &rd, NULL, NULL, &tv);
        if (n == SOCKET_ERROR) break;
        if (n == 0) { if (GetTickCount() - last_rx > 25000) { plat_log("webradio: nothing for 25 s"); break; } continue; }
        n = recv(s, part, sizeof part, 0);
        if (n == 0) { plat_log("webradio: the ESP32 closed the line"); break; }
        if (n == SOCKET_ERROR) { if (WSAGetLastError() == WSAEWOULDBLOCK) continue; plat_log("webradio: receive error %d", WSAGetLastError()); break; }
        last_rx = GetTickCount();
        got += n;
        if (!wr_feed(part, n)) { plat_log("webradio: %s", wr.error); break; }
        if (wr.state == WR_CONNECTING && wr_stored() > 0) { wr.error[0] = 0; wr.state = WR_BUFFERING; }
        SetEvent(play_wake);
        if (last_rx - since >= 20000) {              /* what the Bluetooth link really carries */
            plat_log("webradio: %u KB/s, %d KB stored", got / 1024 * 1000 / (last_rx - since), wr_stored() / 1024);
            wr.rate = (int)(got / 1024 * 1000 / (last_rx - since));
            since = last_rx; got = 0;
        }
    }
}

static DWORD WINAPI net_thread(LPVOID unused)
{
    int misses = 0;
    (void)unused;
    for (;;) {
        SOCKET s;
        int channel;
        if (!active()) { misses = 0; WaitForSingleObject(net_wake, 2000); continue; }
        channel = wr.channel;
        if (misses) wr.state = misses < 4 ? WR_CONNECTING : WR_FAILED;
        link_up = 0;
        SetEvent(play_wake);
        while (!player_idle) Sleep(10);              /* it lets go of the ring within one buffer */
        wr_link_begin();
        link_up = 1;
        s = dial();
        if (s != INVALID_SOCKET) {
            unsigned before = wr.bytes;
            wr.state = WR_CONNECTING;
            receive(s, channel);
            closesocket(s);
            if (wr.bytes != before) misses = 0;
        }
        if (active() && wr.channel == channel) { misses++; WaitForSingleObject(net_wake, misses < 4 ? 2000 : 8000); }
        else misses = 0;
    }
    return 0;
}

/* ---------------------------------------------------------------- sound */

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
    MMRESULT mr;
    memset(&fmt, 0, sizeof fmt);
    fmt.wFormatTag = WAVE_FORMAT_PCM; fmt.nChannels = (WORD)ch; fmt.nSamplesPerSec = r;
    fmt.wBitsPerSample = 16; fmt.nBlockAlign = (WORD)(ch * 2); fmt.nAvgBytesPerSec = r * ch * 2;
    mr = waveOutOpen(&out, WAVE_MAPPER, &fmt, (DWORD)play_wake, 0, CALLBACK_EVENT);
    plat_log("webradio: sound %d Hz %d ch: %u", r, ch, (unsigned)mr);
    if (mr != MMSYSERR_NOERROR) { out = NULL; return -1; }
    rate = r; channels = ch;
    return 0;
}

static DWORD WINAPI play_thread(LPVOID unused)
{
    media_decoder_t *dec = NULL;
    int volume = -1;
    (void)unused;
    for (;;) {
        int k, busy = 0, dry = 0;
        WaitForSingleObject(play_wake, out ? 100 : 500);
        if (!active() || !link_up) {                 /* off, or a new connection: nothing old may go on */
            if (dec || out) { close_out(); if (dec) media_close(dec); dec = NULL; volume = -1; }
            player_idle = 1;
            continue;
        }
        if (wr.state == WR_BUFFERING && wr_stored() >= WR_START) { wr.state = WR_PLAYING; plat_log("webradio: plays"); }
        if (wr.state != WR_PLAYING) continue;
        player_idle = 0;
        if (!link_up) { player_idle = 1; continue; }
        if (!dec && !(dec = media_open_stream(wr_take, NULL))) { strcpy(wr.error, "Zu wenig Speicher"); player_idle = 1; wr.wanted = 0; wr.state = WR_FAILED; continue; }
        for (k = 0; k < BUFFERS; k++) {
            int n;
            if (queued[k] && !(hdr[k].dwFlags & WHDR_DONE)) { busy = 1; continue; }
            if (queued[k]) { waveOutUnprepareHeader(out, &hdr[k], sizeof hdr[k]); queued[k] = 0; }
            n = media_decode(dec, pcm[k], BUF_SAMPLES);
            if (n <= 0) { dry = 1; continue; }
            if (!out || media_rate(dec) != rate || media_channels(dec) != channels) {
                close_out(); volume = -1;
                if (open_out(media_rate(dec), media_channels(dec))) { strcpy(wr.error, "Tonausgabe belegt"); wr.wanted = 0; wr.state = WR_FAILED; break; }
            }
            if (volume != ducked) { volume = ducked; waveOutSetVolume(out, ducked ? 0x40004000 : 0xFFFFFFFF); }
            memset(&hdr[k], 0, sizeof hdr[k]);
            hdr[k].lpData = (LPSTR)pcm[k];
            hdr[k].dwBufferLength = n * 2;
            waveOutPrepareHeader(out, &hdr[k], sizeof hdr[k]);
            waveOutWrite(out, &hdr[k], sizeof hdr[k]);
            queued[k] = busy = 1;
        }
        if (out && volume != ducked) { volume = ducked; waveOutSetVolume(out, ducked ? 0x40004000 : 0xFFFFFFFF); }
        if (dry && !busy && wr.state == WR_PLAYING) { wr.state = WR_BUFFERING; wr.dry++; plat_log("webradio: ran dry, filling up again"); }
    }
    return 0;
}

void webradio_ce_start(void)
{
    HANDLE t;
    net_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    play_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    t = CreateThread(NULL, 0, net_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    t = CreateThread(NULL, 0, play_thread, NULL, 0, NULL);
    if (t) { SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); CloseHandle(t); }
}
