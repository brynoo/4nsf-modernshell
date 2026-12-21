/* radio - see radio.h */
#include "radio.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#ifdef ESP_PLATFORM
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#define SECONDS(n) vTaskDelay(pdMS_TO_TICKS(1000 * (n)))
#else
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#define SECONDS(n) sleep(n)
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

#define PORT 8098

/* the stations of enricoostendorf.de (17.12.2026). Plain HTTP: TLS would cost 40 KB and time, the sound is public.
 * The same order as wr_channels in the shell's webradio.c. */
static const char *const station[] = {
    "http://play.megaradiomix.de/megaradiomix-hamburg/mp3-192/",
    "http://v2.radiodienst.de:8005/megaradiomix-90sinthemix/mp3-192/",
    "http://v2.radiodienst.de:8130/megaradiomix-80sinthemix/mp3-192/",
};

static char piece[2048];

static bool put(int fd, const char *p, int n)          /* waits while the Garmin's buffer is full */
{
    int idle = 0;
    while (n > 0) {
        int k = send(fd, p, n, MSG_NOSIGNAL);
        if (k > 0) { p += k; n -= k; idle = 0; continue; }
        if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && ++idle < 6) continue;      /* SO_SNDTIMEO is 5 s */
        return false;
    }
    return true;
}

static int dial(const char *host, int port)
{
    struct addrinfo hint = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *a = NULL;
    struct timeval tv = { .tv_sec = 8 };
    char number[8];
    int fd;
    snprintf(number, sizeof number, "%d", port);
    if (getaddrinfo(host, number, &hint, &a) || !a) { radio_log("Radio: Name nicht gefunden", 0); return -1; }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);       /* also limits connect() in lwIP */
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (connect(fd, a->ai_addr, a->ai_addrlen) < 0) { radio_log("Radio: keine Verbindung, errno", errno); close(fd); fd = -1; }
    }
    freeaddrinfo(a);
    return fd;
}

/* opens a station; the socket stands at the first byte of the sound. -1 = failed */
static int open_station(const char *from, int *metaint)
{
    static char url[256];
    int hops;
    snprintf(url, sizeof url, "%s", from);
    for (hops = 0; hops < 4; hops++) {
        char host[80], line[300], next[256] = "", *slash, *colon;
        int fd, port = 80, status = 0, n = 0, lines = 0;
        if (strncasecmp(url, "http://", 7)) { radio_log("Radio: Umleitung auf https, nicht moeglich", 0); return -1; }
        snprintf(host, sizeof host, "%s", url + 7);
        if ((slash = strchr(host, '/'))) *slash = 0;
        if ((colon = strchr(host, ':'))) { *colon = 0; port = atoi(colon + 1); }
        slash = strchr(url + 7, '/');
        if ((fd = dial(host, port)) < 0) return -1;
        n = snprintf(piece, sizeof piece, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: Mozilla/5.0 (compatible)\r\nIcy-MetaData: 1\r\nAccept: */*\r\nConnection: close\r\n\r\n",
                     slash ? slash : "/", host);
        if (!put(fd, piece, n)) { close(fd); return -1; }
        *metaint = 0;
        for (n = 0;;) {                                /* byte by byte: the sound follows right behind */
            char c;
            if (recv(fd, &c, 1, 0) != 1 || lines > 60) { radio_log("Radio: keine Antwort, Zeile", lines); close(fd); return -1; }
            if (c == '\r') continue;
            if (c != '\n') { if (n < (int)sizeof line - 1) line[n++] = c; continue; }
            line[n] = 0;
            if (!lines++) { char *sp = strchr(line, ' '); status = sp ? atoi(sp + 1) : 0; }
            else if (!strncasecmp(line, "icy-metaint:", 12)) *metaint = atoi(line + 12);
            else if (!strncasecmp(line, "location:", 9)) { const char *p = line + 9; while (*p == ' ') p++; snprintf(next, sizeof next, "%s", p); }
            if (!n) break;
            n = 0;
        }
        if (status == 200) return fd;
        close(fd);
        if (status < 300 || status > 399 || !next[0]) { radio_log("Radio: HTTP", status); return -1; }
        memcpy(url, next, sizeof url);
    }
    return -1;
}

static int read_wish(int fd)                           /* "RADIO n\n" */
{
    char t[16];
    int n = 0;
    while (n < (int)sizeof t - 1) {
        if (recv(fd, t + n, 1, 0) != 1) return -1;
        if (t[n] == '\n') break;
        n++;
    }
    t[n] = 0;
    if (strncmp(t, "RADIO ", 6)) return -1;
    n = atoi(t + 6);
    return n >= 0 && n < (int)(sizeof station / sizeof *station) ? n : -1;
}

static void serve(int fd, int server)
{
    int which = read_wish(fd), up, metaint = 0, n;
    char text[64];
    if (which < 0) return;
    radio_log("Radio: Sender", which);
    if (!radio_internet()) { put(fd, "MSRADIO ERR Kein Internet\n", 26); return; }
    if ((up = open_station(station[which], &metaint)) < 0) { put(fd, "MSRADIO ERR Sender nicht erreichbar\n", 36); return; }
    n = snprintf(text, sizeof text, "MSRADIO OK %d\n", metaint);
    long long t0 = radio_us(), wait_up = 0, wait_down = 0, t;
    unsigned sent = 0;
    if (put(fd, text, n))
        for (;;) {
            struct timeval tv = { .tv_sec = 15 };
            fd_set rd;
            int top = up > fd ? up : fd;
            if (server > top) top = server;
            FD_ZERO(&rd); FD_SET(up, &rd); FD_SET(fd, &rd); FD_SET(server, &rd);
            t = radio_us();
            if (select(top + 1, &rd, NULL, NULL, &tv) <= 0) { radio_log("Radio: Sender schweigt", 0); break; }
            wait_up += radio_us() - t;
            if (FD_ISSET(fd, &rd) || FD_ISSET(server, &rd)) break;          /* the Garmin hung up or wants another one */
            n = recv(up, piece, sizeof piece, 0);
            if (n <= 0) { radio_log("Radio: Sender weg, errno", n ? errno : 0); break; }
            radio_flicker();
            t = radio_us();
            if (!put(fd, piece, n)) break;
            wait_down += radio_us() - t;
            sent += n;
            if (radio_us() - t0 >= 20000000) {      /* where the time goes: internet or Bluetooth */
                radio_rate((int)(sent / 20 / 1024), (int)(wait_up / 1000), (int)(wait_down / 1000));
                t0 = radio_us(); wait_up = wait_down = 0; sent = 0;
            }
        }
    close(up);
    radio_log("Radio: aus", which);
}

void radio_task(void *arg)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    int server = socket(AF_INET, SOCK_STREAM, 0), yes = 1;
    (void)arg;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    while (server < 0 || bind(server, (struct sockaddr *)&a, sizeof a) < 0 || listen(server, 1) < 0) {
        radio_log("Radio: Anschluss belegt, errno", errno);
        SECONDS(10);
        if (server < 0) server = socket(AF_INET, SOCK_STREAM, 0);
    }
    for (;;) {
        struct sockaddr_in from;
        struct timeval tv = { .tv_sec = 5 };
        socklen_t len = sizeof from;
        int fd = accept(server, (struct sockaddr *)&from, &len);
        if (fd < 0) { SECONDS(1); continue; }
        if (radio_peer_ok(ntohl(from.sin_addr.s_addr))) {
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
            serve(fd, server);
        }
        close(fd);
    }
}
