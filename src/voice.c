/* voice - prompt queue and speed-camera list (see voice.h). Platform independent. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform_file.h"
#include "voice.h"

#ifdef _WIN32_WCE
#define snprintf _snprintf
#endif

#define QUEUE 4

static char dir[260];
static int available;
static char queue[QUEUE][24];
static int queued;

void voice_init(const char *d)
{
    strncpy(dir, d, sizeof dir - 1);
    available = voice_have("now_left") || voice_have("start");
    plat_log("voice: %s in %s", available ? "prompts found" : "no prompts", dir);
}

int voice_available(void) { return available; }

static void path_of(const char *id, char *out, int size)
{
    snprintf(out, size, "%s%s.mp3", dir, id);
}

int voice_have(const char *id)
{
    char p[300];
    FILE *f;
    path_of(id, p, sizeof p);
    f = plat_fopen(p);
    if (!f) return 0;
    fclose(f);
    return 1;
}

void voice_say(const char *id, int urgent)
{
    if (!available) return;
    if (urgent) queued = 0;
    if (queued == QUEUE) return;
    strncpy(queue[queued], id, sizeof queue[0] - 1);
    queue[queued][sizeof queue[0] - 1] = 0;
    queued++;
    plat_log("voice: say %s%s", id, urgent ? " (urgent)" : "");
    voice_tick();
}

void voice_say_any(const char *base, int urgent)
{
    char id[24];
    int n = 0, k;
    for (k = 1; k <= 9; k++) {
        snprintf(id, sizeof id, "%s_%d", base, k);
        if (!voice_have(id)) break;
        n = k;
    }
    if (n) { snprintf(id, sizeof id, "%s_%d", base, 1 + rand() % n); voice_say(id, urgent); }
    else voice_say(base, urgent);
}

void voice_tick(void)
{
    char p[300];
    if (!queued || vp_busy()) return;
    path_of(queue[0], p, sizeof p);
    memmove(queue[0], queue[1], sizeof queue[0] * (QUEUE - 1));
    queued--;
    if (vp_play(p)) plat_log("voice: cannot play %s", p);
}

int voice_busy(void) { return queued > 0 || vp_busy(); }

/* ---------------------------------------------------------------- speed cameras */

typedef struct { int lat, lon; unsigned short maxspeed; short direction; } cam_rec_t;   /* as in the file */
static cam_rec_t *cams;
static int ncams;

int cam_load(const char *path)
{
    FILE *f = plat_fopen(path);
    unsigned char h[8];
    int k;
    if (!f) return -1;
    if (fread(h, 1, 8, f) != 8 || memcmp(h, "BLZ1", 4)) { fclose(f); return -1; }
    ncams = h[4] | h[5] << 8 | h[6] << 16 | h[7] << 24;
    if (ncams < 0 || ncams > 200000) { ncams = 0; fclose(f); return -1; }
    cams = (cam_rec_t *)malloc(sizeof *cams * (ncams ? ncams : 1));
    for (k = 0; k < ncams; k++) {
        unsigned char r[12];
        if (fread(r, 1, 12, f) != 12) break;
        cams[k].lat = (int)(r[0] | r[1] << 8 | r[2] << 16 | (unsigned)r[3] << 24);
        cams[k].lon = (int)(r[4] | r[5] << 8 | r[6] << 16 | (unsigned)r[7] << 24);
        cams[k].maxspeed = (unsigned short)(r[8] | r[9] << 8);
        cams[k].direction = (short)(r[10] | r[11] << 8);
    }
    ncams = k;
    fclose(f);
    plat_log("cameras: %d from %s", ncams, path);
    return 0;
}

int cam_count(void) { return ncams; }

int cam_near(double lat, double lon, double radius_m, camera_t *out, int max)
{
    int lo = 0, hi = ncams, n = 0, k;
    double dlat = radius_m / 111320.0, coslat = cos(lat * 3.14159265 / 180);
    int from = (int)((lat - dlat) * 1e6);
    while (lo < hi) {                          /* first camera at or above lat - dlat */
        int mid = (lo + hi) / 2;
        if (cams[mid].lat < from) lo = mid + 1; else hi = mid;
    }
    for (k = lo; k < ncams && cams[k].lat <= (lat + dlat) * 1e6 && n < max; k++) {
        double cla = cams[k].lat / 1e6, clo = cams[k].lon / 1e6;
        double dy = (cla - lat) * 111320.0, dx = (clo - lon) * 111320.0 * coslat;
        if (dx * dx + dy * dy > radius_m * radius_m) continue;
        out[n].lat = cla; out[n].lon = clo;
        out[n].maxspeed = cams[k].maxspeed; out[n].direction = cams[k].direction;
        n++;
    }
    return n;
}
