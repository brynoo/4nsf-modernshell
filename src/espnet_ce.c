/* espnet - see espnet.h */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "espnet.h"

void plat_log(const char *fmt, ...);

#define IN_SIZE  32768          /* when full the socket is not read any more: TCP slows the sender down */
#define OUT_SIZE 8192
#define QUIET_MS 50000          /* the ESP32 answers every $PING (15 s with music, else 5): longer silence = dead link */

static CRITICAL_SECTION lock;
static char in_buf[IN_SIZE], out_buf[OUT_SIZE];
static int in_len, out_len;
static char host[32];
static int port, (*prepare)(void);
static volatile int restart;
static volatile int allowed, connected, failures;
static volatile unsigned generation;

static SOCKET open_socket(void)
{
    struct sockaddr_in to;
    struct timeval tv;
    fd_set wr, ex;
    u_long nonblocking = 1;
    int err = 0, len = sizeof err;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons((u_short)port);
    to.sin_addr.s_addr = inet_addr(host);
    ioctlsocket(s, FIONBIO, &nonblocking);
    if (connect(s, (struct sockaddr *)&to, sizeof to) == SOCKET_ERROR) {
        err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
            FD_ZERO(&wr); FD_ZERO(&ex); FD_SET(s, &wr); FD_SET(s, &ex);
            tv.tv_sec = 5; tv.tv_usec = 0;
            err = 0;
            if (select(0, NULL, &wr, &ex, &tv) <= 0) err = WSAETIMEDOUT;
            else if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len) == SOCKET_ERROR) err = WSAGetLastError();
            else if (!err && !FD_ISSET(s, &wr)) err = WSAECONNREFUSED;
        }
        if (err) {
            static int logged, last;
            if (logged < 10 || err != last) { plat_log("espnet: connect failed (%d)", err); logged++; last = err; }
            closesocket(s);
            return INVALID_SOCKET;
        }
    }
    return s;
}

/* one connection until it breaks; returns why */
static const char *run(SOCKET s)
{
    unsigned last_rx = GetTickCount();
    static char part[2048];
    for (;;) {
        fd_set rd;
        struct timeval tv;
        int n, room;
        if (!allowed) return "link down";
        if (restart) { restart = 0; return "restart asked for"; }
        EnterCriticalSection(&lock);
        room = IN_SIZE - in_len;
        n = out_len > (int)sizeof part ? (int)sizeof part : out_len;
        memcpy(part, out_buf, n);
        LeaveCriticalSection(&lock);
        if (n) {
            n = send(s, part, n, 0);
            if (n == SOCKET_ERROR) {
                if (WSAGetLastError() != WSAEWOULDBLOCK) { static char why[40]; sprintf(why, "send error %d", WSAGetLastError()); return why; }
                n = 0;
            }
            if (n > 0) {
                EnterCriticalSection(&lock);          /* only this thread takes bytes out */
                memmove(out_buf, out_buf + n, out_len - n);
                out_len -= n;
                LeaveCriticalSection(&lock);
            }
        }
        if (!room) { Sleep(50); last_rx = GetTickCount(); continue; }
        FD_ZERO(&rd); FD_SET(s, &rd);
        tv.tv_sec = 0; tv.tv_usec = 100000;
        n = select(0, &rd, NULL, NULL, &tv);
        if (n == SOCKET_ERROR) { static char why[40]; sprintf(why, "select error %d", WSAGetLastError()); return why; }
        if (n > 0) {
            n = recv(s, part, room < (int)sizeof part ? room : (int)sizeof part, 0);
            if (n == 0) return "closed by the ESP32";
            if (n == SOCKET_ERROR) {
                { int e = WSAGetLastError(); static char why[40]; if (e != WSAEWOULDBLOCK) { sprintf(why, "receive error %d", e); return why; } }
                continue;
            }
            last_rx = GetTickCount();
            EnterCriticalSection(&lock);
            memcpy(in_buf + in_len, part, n);         /* room can only have grown */
            in_len += n;
            LeaveCriticalSection(&lock);
        } else if (GetTickCount() - last_rx > QUIET_MS) return "no answer for 50 s";
    }
}

static DWORD WINAPI net_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        SOCKET s;
        if (!allowed) { Sleep(200); continue; }
        if (prepare && !prepare()) { Sleep(500); continue; }
        s = open_socket();
        if (s == INVALID_SOCKET) { failures++; Sleep(3000); continue; }
        failures = 0;
        EnterCriticalSection(&lock);
        in_len = out_len = 0;
        connected = 1;                     /* first: a new generation is always connected (esp_poll() reads them unlocked) */
        generation++;
        LeaveCriticalSection(&lock);
        plat_log("espnet: connected to port %d", port);
        {
            const char *why = run(s);
            connected = 0;
            closesocket(s);
            plat_log("espnet: ended: %s", why);
        }
        Sleep(1000);
    }
    return 0;
}

int espnet_start(const char *ip, int tcp_port, int (*prepare_fn)(void))
{
    static int started;
    WSADATA wsa;
    HANDLE t;
    if (started) return 0;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { plat_log("espnet: no Winsock"); return -1; }
    strncpy(host, ip, sizeof host - 1);
    port = tcp_port;
    prepare = prepare_fn;
    InitializeCriticalSection(&lock);
    t = CreateThread(NULL, 0, net_thread, NULL, 0, NULL);
    if (!t) return -1;
    CloseHandle(t);
    started = 1;
    return 0;
}

void espnet_allow(int up) { if (allowed != up) failures = 0; allowed = up; }
int espnet_failures(int reset) { int n = failures; if (reset) failures = 0; return n; }
void espnet_restart(void) { restart = 1; }
int espnet_connected(void) { return connected; }
const char *espnet_host(void) { return host; }
unsigned espnet_generation(void) { return generation; }

int espnet_send(const char *data, int length)
{
    int ok = 0;
    if (!connected) return 0;
    EnterCriticalSection(&lock);
    if (out_len + length <= OUT_SIZE) { memcpy(out_buf + out_len, data, length); out_len += length; ok = 1; }
    LeaveCriticalSection(&lock);
    return ok;
}

int espnet_read(char *out, int size)
{
    int n;
    if (!generation) return 0;
    EnterCriticalSection(&lock);
    n = in_len < size ? in_len : size;
    memcpy(out, in_buf, n);
    memmove(in_buf, in_buf + n, in_len - n);
    in_len -= n;
    LeaveCriticalSection(&lock);
    return n;
}
