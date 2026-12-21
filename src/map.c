/* map - see map.h. Drawing: one full-screen coverage buffer; each layer (one road class, water,
 * green) is rasterised into it with anti-aliasing (distance to the segment for strokes, 4x
 * vertical supersampling for areas) and then blended once in its colour, so the overlaps
 * inside one layer stay even - the same idea as the icons in gfx.c.
 * The 3D view is a perspective of the ground plane: after turning the map, a point `ry` pixels
 * ahead of the focus is drawn at 1 / (1 + k * ry) of its size. That keeps straight lines straight,
 * so segments and polygon edges only need their end points transformed. */
#include "map.h"
#include "platform_file.h"
#include "inflate.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32_WCE
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define R_EARTH 6378137.0
#define PI_D    3.14159265358979323846

/* ---------------------------------------------------------------- file */

static const uint8_t *file;             /* a plain .msm, mapped */
static long file_size;
static int packed;                      /* a .msz: pages read through the cache below */
static struct {
    int32_t min_x, min_y, max_x, max_y;
    uint32_t tile_m, tiles_x, tiles_y, off_index;
    uint32_t off_nodes, node_count, off_edges, edge_count, off_grid, off_names, name_count;
    uint32_t off_infos, info_count, off_junc, junc_count;
    uint32_t off_addr, addr_count, off_places, place_count;   /* format 3; 0 in format 2 */
    uint32_t version, off_short, short_nodes, short_edges;    /* format 4: shortcut graph */
    uint32_t off_words, word_count, off_streets, street_count; /* format 4: search index */
} H;

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* A plain map is mapped, not read: the system pages in only what is touched. */
#ifdef _WIN32_WCE
static HANDLE map_fh = INVALID_HANDLE_VALUE, map_mh;
static void unmap_file(void)
{
    if (file) UnmapViewOfFile((LPCVOID)file);
    if (map_mh) CloseHandle(map_mh);
    if (map_fh != INVALID_HANDLE_VALUE) CloseHandle(map_fh);
    file = NULL; map_mh = NULL; map_fh = INVALID_HANDLE_VALUE;
}
static int map_file(const char *path)
{
    wchar_t w[300];
    int k;
    for (k = 0; path[k] && k < 299; k++) w[k] = (wchar_t)(unsigned char)path[k];    /* ASCII paths */
    w[k] = 0;
    map_fh = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (map_fh == INVALID_HANDLE_VALUE) return -1;
    file_size = (long)GetFileSize(map_fh, NULL);
    map_mh = CreateFileMappingW(map_fh, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!map_mh) { unmap_file(); return -1; }
    file = (const uint8_t *)MapViewOfFile(map_mh, FILE_MAP_READ, 0, 0, 0);
    if (!file) { unmap_file(); return -1; }
    return 0;
}
static unsigned long this_thread(void) { return (unsigned long)GetCurrentThreadId(); }
static CRITICAL_SECTION ctx_lock;
static void lock_init(void) { static int done; if (!done) { InitializeCriticalSection(&ctx_lock); done = 1; } }
static void lock(void) { EnterCriticalSection(&ctx_lock); }
static void unlock(void) { LeaveCriticalSection(&ctx_lock); }
#else
#include <pthread.h>
static void unmap_file(void)
{
    if (file) munmap((void *)file, (size_t)file_size);
    file = NULL;
}
static int map_file(const char *path)
{
    char p[512];
    size_t k;
    int fd;
    struct stat st;
    void *m;
    strncpy(p, path, sizeof p - 1); p[sizeof p - 1] = 0;
    for (k = 0; p[k]; k++) if (p[k] == '\\') p[k] = '/';
    fd = open(p, O_RDONLY);
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    file_size = (long)st.st_size;
    m = mmap(NULL, (size_t)file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return -1;
    file = (const uint8_t *)m;
    return 0;
}
static unsigned long this_thread(void) { return (unsigned long)(uintptr_t)pthread_self(); }
static pthread_mutex_t ctx_mutex = PTHREAD_MUTEX_INITIALIZER;
static void lock_init(void) {}
static void lock(void) { pthread_mutex_lock(&ctx_mutex); }
static void unlock(void) { pthread_mutex_unlock(&ctx_mutex); }
#endif

/* ---- packed map (.msz, map/pack_map.py): fixed logical pages, each raw-deflated.
 * Every thread that reads the map (drawing, route search, address search) gets its own page
 * cache, file handle and scratch buffers, so no thread can evict a page another one is reading.
 * A pointer from at() stays good until that thread has touched about CACHE_SLOTS other pages. */
#define CTX_MAX     4
#define SCRATCH_N   16
#define SCRATCH_SZ  1024
typedef struct {
    unsigned long thread;
    FILE *f;
    int slots;
    uint8_t *mem;                       /* slots x page */
    uint32_t *page_of;                  /* slot -> page (0xFFFFFFFF free) */
    uint16_t *slot_of;                  /* page -> slot (0xFFFF none) */
    uint8_t *used;                      /* clock bits */
    int hand;
    uint8_t *zbuf;                      /* one packed page */
    uint8_t scratch[SCRATCH_N][SCRATCH_SZ];
    int scratch_k;
    uint8_t *big;                       /* spans larger than a scratch buffer (tile draw data) */
    uint32_t big_cap;
    unsigned misses, hits;
} ctx_t;
static ctx_t *ctx[CTX_MAX];
static char pk_path[300];
static uint32_t pk_page, pk_size, pk_count, *pk_off;
static const uint8_t zero_page[64];

static void ctx_free(ctx_t *c)
{
    if (!c) return;
    if (c->f) fclose(c->f);
    free(c->mem); free(c->page_of); free(c->slot_of); free(c->used); free(c->zbuf); free(c->big);
    free(c);
}

#ifndef MAP_UI_SLOTS
#define MAP_UI_SLOTS 96           /* first reader = the window thread: 3 MB (drawn tiles are kept unpacked: 8 MB) */
#endif
#ifndef MAP_WORKER_SLOTS
#define MAP_WORKER_SLOTS 1536     /* route / search workers: 48 MB (Germany, 417 km: 512 slots = 12335 page loads, 1536 = 3539; 160 slots made a 120 km route 13x slower) */
#endif
static ctx_t *ctx_get(void)
{
    unsigned long me = this_thread();
    ctx_t *c;
    int k, free_k = -1;
    for (k = 0; k < CTX_MAX; k++) if (ctx[k] && ctx[k]->thread == me) return ctx[k];
    lock();
    for (k = 0; k < CTX_MAX; k++) if (ctx[k] && ctx[k]->thread == me) { unlock(); return ctx[k]; }
    for (k = 1; k < CTX_MAX; k++)                        /* a cache a finished worker gave back */
        if (ctx[k] && ctx[k]->thread == 0) { ctx[k]->thread = me; unlock(); return ctx[k]; }
    for (k = 0; k < CTX_MAX; k++) if (!ctx[k]) { free_k = k; break; }
    if (free_k < 0) free_k = CTX_MAX - 1;                 /* more threads than expected: share the last */
    if (ctx[free_k]) { c = ctx[free_k]; unlock(); return c; }       /* all busy: share (rare) */
    c = (ctx_t *)calloc(1, sizeof *c);
    if (c) {
        uint32_t k2;
        c->thread = me;
        c->slots = free_k == 0 ? MAP_UI_SLOTS : free_k == 1 ? MAP_WORKER_SLOTS : 160;   /* pages of pk_page (32 KB) */
        c->mem = (uint8_t *)malloc((size_t)c->slots * pk_page);
        while (!c->mem && c->slots > 256) {             /* little memory free: a smaller cache */
            c->slots /= 2;
            c->mem = (uint8_t *)malloc((size_t)c->slots * pk_page);
        }
        if (c->mem && free_k == 1) plat_log("map: route page cache %d pages", c->slots);
        c->page_of = (uint32_t *)malloc(c->slots * sizeof *c->page_of);
        c->slot_of = (uint16_t *)malloc(pk_count * sizeof *c->slot_of);
        c->used = (uint8_t *)calloc(c->slots, 1);
        c->zbuf = (uint8_t *)malloc(pk_page + 64);
        c->f = plat_fopen(pk_path);
        if (!c->mem || !c->page_of || !c->slot_of || !c->used || !c->zbuf || !c->f) {
            plat_log("map: no memory for a page cache");
            ctx_free(c); c = NULL;
        } else {
            for (k = 0; k < c->slots; k++) c->page_of[k] = 0xFFFFFFFF;
            for (k2 = 0; k2 < pk_count; k2++) c->slot_of[k2] = 0xFFFF;
        }
    }
    ctx[free_k] = c;
    unlock();
    return c;
}

static volatile unsigned page_fails;                       /* pieces of the map that could not be read, after all tries */

/* one page from the card into dst; 1 = ok */
static const char *page_why = "";                           /* where the last read failed, for the log */
static int page_read(ctx_t *c, uint32_t page, uint8_t *dst, uint32_t want, uint32_t len)
{
    page_why = !c->f ? "open" : len > pk_page ? "length" : "seek";
    if (!c->f || len > pk_page || fseek(c->f, (long)pk_off[page], SEEK_SET) != 0) return 0;
    page_why = "read";
    if (fread(len == want ? dst : c->zbuf, 1, len, c->f) != len) return 0;
    page_why = "unpack";
    return len == want || inflate_raw(c->zbuf, len, dst, want) == (int)want;
}

static const uint8_t *page_get(ctx_t *c, uint32_t page)
{
    uint16_t s = c->slot_of[page];
    uint32_t want, len;
    uint8_t *dst;
    if (s != 0xFFFF) { c->used[s] = 1; c->hits++; return c->mem + (size_t)s * pk_page; }
    c->misses++;
    for (;;) {                                            /* clock: a slot not used since the last round */
        if (c->page_of[c->hand] == 0xFFFFFFFF || !c->used[c->hand]) break;
        c->used[c->hand] = 0;
        c->hand = (c->hand + 1) % c->slots;
    }
    s = (uint16_t)c->hand;
    c->hand = (c->hand + 1) % c->slots;
    if (c->page_of[s] != 0xFFFFFFFF) c->slot_of[c->page_of[s]] = 0xFFFF;
    c->page_of[s] = page; c->slot_of[page] = s; c->used[s] = 1;
    dst = c->mem + (size_t)s * pk_page;
    want = page + 1 < pk_count ? pk_page : pk_size - page * pk_page;
    len = pk_off[page + 1] - pk_off[page];
    /* A read fails now and then on the unit though the card is fine (57 pages in the log of 2026-12-21, all of them
     * good on the Mac). The empty page used to stay in the cache: holes in the map and in the way. Now: once more,
     * then with the file opened anew, and what still fails is not kept. */
    if (!page_read(c, page, dst, want, len) && !page_read(c, page, dst, want, len)) {
        const char *why = page_why;
        if (c->f) fclose(c->f);
        c->f = plat_fopen(pk_path);
        if (!page_read(c, page, dst, want, len)) {
            if (page_fails++ < 40) plat_log("map: page %u unreadable (%s, then %s)", (unsigned)page, why, page_why);
            memset(dst, 0, pk_page);
            c->slot_of[page] = 0xFFFF; c->page_of[s] = 0xFFFFFFFF;
        } else { static unsigned again; if (again++ < 40) plat_log("map: page %u read after opening the file again (%s)", (unsigned)page, why); }
    }
    return dst;
}

/* len bytes of the logical map at off; never NULL (zeros outside the file) */
static const uint8_t *at(uint32_t off, uint32_t len)
{
    ctx_t *c;
    uint32_t page, in;
    uint8_t *out;
    if (file) return off + len <= (uint32_t)file_size ? file + off : zero_page;
    if (!packed || (uint64_t)off + len > pk_size || len > (64u << 20)) return zero_page;
    c = ctx_get();
    if (!c) return zero_page;
    page = off / pk_page; in = off % pk_page;
    if (in + len <= pk_page) return page_get(c, page) + in;
    if (len <= SCRATCH_SZ) { out = c->scratch[c->scratch_k]; c->scratch_k = (c->scratch_k + 1) % SCRATCH_N; }
    else {
        if (len > c->big_cap) {
            uint8_t *b = (uint8_t *)realloc(c->big, len);
            if (!b) return zero_page;
            c->big = b; c->big_cap = len;
        }
        out = c->big;
    }
    {
        uint32_t done = 0;
        while (done < len) {
            uint32_t o = off + done, n = pk_page - o % pk_page;
            if (n > len - done) n = len - done;
            memcpy(out + done, page_get(c, o / pk_page) + o % pk_page, n);
            done += n;
        }
    }
    return out;
}
static uint32_t at32(uint32_t off) { return rd32(at(off, 4)); }

static void tiles_clear(void);
static int cache_ok;                     /* the last map picture can be reused */
static void close_map(void)
{
    int k;
    tiles_clear(); cache_ok = 0;
    unmap_file();
    for (k = 0; k < CTX_MAX; k++) { ctx_free(ctx[k]); ctx[k] = NULL; }
    free(pk_off); pk_off = NULL;
    packed = 0;
}

static int open_packed(const char *path)
{
    uint8_t h[32];
    FILE *f = plat_fopen(path);
    if (!f) return -1;
    if (fread(h, 1, 32, f) != 32 || memcmp(h, "MSZ1", 4) || rd32(h + 4) != 1) { fclose(f); return -2; }
    pk_page = rd32(h + 8); pk_size = rd32(h + 12); pk_count = rd32(h + 16);
    pk_off = (uint32_t *)malloc((pk_count + 1) * sizeof *pk_off);
    if (!pk_off || pk_page < 4096 || pk_page > 65536 || pk_count >= 0xFFFF0000u / pk_page ||
        fread(pk_off, 4, pk_count + 1, f) != pk_count + 1) {
        free(pk_off); pk_off = NULL; fclose(f); return -2;
    }
    fclose(f);
    {   /* the table is little-endian on disk; both targets are too, but stay honest */
        uint32_t k;
        for (k = 0; k <= pk_count; k++) pk_off[k] = rd32((const uint8_t *)&pk_off[k]);
    }
    strncpy(pk_path, path, sizeof pk_path - 1);
    packed = 1;
    lock_init();
    return 0;
}

int map_load(const char *path)
{
    size_t n = strlen(path);
    const uint8_t *h;
    close_map();
    if (n > 4 && !strcmp(path + n - 4, ".msz")) {
        int r = open_packed(path);
        if (r) return r;
    } else if (map_file(path) != 0) return -1;
    h = at(0, 96);
    if ((file && file_size < 96) || memcmp(h, "MSM1", 4) || rd32(h + 4) < 2 || rd32(h + 4) > 4) {
        close_map(); return -2;
    }
    H.min_x = (int32_t)rd32(h + 8);  H.min_y = (int32_t)rd32(h + 12);
    H.max_x = (int32_t)rd32(h + 16); H.max_y = (int32_t)rd32(h + 20);
    H.tile_m = rd32(h + 24); H.tiles_x = rd32(h + 28); H.tiles_y = rd32(h + 32);
    H.off_index = rd32(h + 36);
    H.off_nodes = rd32(h + 40); H.node_count = rd32(h + 44);
    H.off_edges = rd32(h + 48); H.edge_count = rd32(h + 52);
    H.off_grid = rd32(h + 56);
    H.off_names = rd32(h + 60); H.name_count = rd32(h + 64);
    H.off_infos = rd32(h + 68); H.info_count = rd32(h + 72);
    H.off_junc = rd32(h + 76); H.junc_count = rd32(h + 80);
    H.off_addr = H.addr_count = H.off_places = H.place_count = 0;
    H.version = rd32(h + 4);
    H.off_short = H.short_nodes = H.short_edges = 0;
    H.off_words = H.word_count = H.off_streets = H.street_count = 0;
    if (H.version >= 4) {
        const uint8_t *h2 = at(96, 28);
        H.off_short = rd32(h2); H.short_nodes = rd32(h2 + 4); H.short_edges = rd32(h2 + 8);
        H.off_words = rd32(h2 + 12); H.word_count = rd32(h2 + 16);
        H.off_streets = rd32(h2 + 20); H.street_count = rd32(h2 + 24);
        h = at(0, 96);
    }
    if (rd32(h + 4) >= 3) {
        H.off_addr = rd32(h + 84); H.addr_count = rd32(h + 88);
        H.off_places = rd32(h + 92);
        H.place_count = at32(H.off_places);
    }
    plat_log("map: %s %s, %u nodes, %u edges, %u names, %u addresses", path, packed ? "packed" : "mapped",
             (unsigned)H.node_count, (unsigned)H.edge_count, (unsigned)H.name_count, (unsigned)H.addr_count);
    return 0;
}

/* a worker thread is done with the map: its page cache goes to the next worker (pages stay warm) */
void map_thread_done(void)
{
    unsigned long me = this_thread();
    int k;
    if (!packed) return;
    lock();
    for (k = 1; k < CTX_MAX; k++) if (ctx[k] && ctx[k]->thread == me) ctx[k]->thread = 0;
    unlock();
}

void map_cache_stats(unsigned *hits, unsigned *misses)
{
    int k;
    *hits = *misses = 0;
    for (k = 0; k < CTX_MAX; k++) if (ctx[k]) { *hits += ctx[k]->hits; *misses += ctx[k]->misses; }
}

int map_loaded(void) { return file != NULL || packed; }

void map_center(double *x, double *y)
{
    *x = map_loaded() ? (H.min_x + (double)H.max_x) / 2 : 0;
    *y = map_loaded() ? (H.min_y + (double)H.max_y) / 2 : 0;
}

int map_covers(double x, double y)
{
    return map_loaded() && x >= H.min_x && x <= H.max_x && y >= H.min_y && y <= H.max_y;
}

void map_geo_to_merc(double lat, double lon, double *x, double *y)
{
    if (lat > 85) lat = 85;
    if (lat < -85) lat = -85;
    *x = R_EARTH * lon * PI_D / 180;
    *y = R_EARTH * log(tan(PI_D / 4 + lat * PI_D / 360));
}

void map_merc_to_geo(double x, double y, double *lat, double *lon)
{
    *lon = x / R_EARTH * 180 / PI_D;
    *lat = (2 * atan(exp(y / R_EARTH)) - PI_D / 2) * 180 / PI_D;
}

/* true metres per Mercator metre at y */
static double merc_scale(double y) { return cos(2 * atan(exp(y / R_EARTH)) - PI_D / 2); }

/* ---- graph access */
static int32_t node_x(uint32_t n) { return (int32_t)at32(H.off_nodes + 12 * n); }
static int32_t node_y(uint32_t n) { return (int32_t)at32(H.off_nodes + 12 * n + 4); }
static uint32_t node_first(uint32_t n) { return at32(H.off_nodes + 12 * n + 8); }
static const uint8_t *edge(uint32_t e) { return at(H.off_edges + 12 * e, 12); }
#define E_TO(p)    rd32(p)
#define E_M(p)     rd16((p) + 4)
#define E_CLASS(p) ((p)[6])
#define E_FLAGS(p) ((p)[7])
#define E_INFO(p)  (H.version >= 4 ? rd32((p) + 8) & 0xFFFFFF : rd32((p) + 8))
#define E_BWD(p)   ((E_FLAGS(p) & 4) != 0)

static const char *str(uint32_t id)
{
    uint32_t off;
    if (id >= H.name_count) return "";
    off = H.off_names + at32(H.off_names + 4 * id);
    if (file) return (const char *)file + off;
    {   /* packed: the string may run over a page end - copy it into one of the thread's scratch buffers */
        const uint8_t *p = at(off, 1);
        uint32_t in = off % pk_page, room = pk_page - in, k;
        ctx_t *c;
        for (k = 0; k < room; k++) if (!p[k]) return (const char *)p;      /* ends inside the page */
        c = ctx_get();
        if (!c) return "";
        {
            uint8_t *out = c->scratch[c->scratch_k];
            c->scratch_k = (c->scratch_k + 1) % SCRATCH_N;
            for (k = 0; k < SCRATCH_SZ - 1; k++) {
                out[k] = at(off + k, 1)[0];
                if (!out[k]) break;
            }
            out[k] = 0;
            return (const char *)out;
        }
    }
}

/* way info record: name, ref, lanes fwd/bwd, dest, dest_ref, maxspeed fwd/bwd */
enum { I_NAME, I_REF, I_LANES_F, I_LANES_B, I_DEST, I_DEST_REF };
static uint32_t info_field(const uint8_t *e, int f)
{
    uint32_t i = E_INFO(e);
    if (i >= H.info_count) return 0;
    return at32(H.off_infos + 28 * i + 4 * f);
}
static const char *edge_name(const uint8_t *e) { return str(info_field(e, I_NAME)); }
static const char *edge_ref(const uint8_t *e) { return str(info_field(e, I_REF)); }
static const char *edge_lanes(const uint8_t *e) { return str(info_field(e, E_BWD(e) ? I_LANES_B : I_LANES_F)); }
static int edge_maxspeed(const uint8_t *e)
{
    uint32_t i = E_INFO(e);
    if (H.version >= 4) return e[11];                    /* the speed in the edge's direction */
    if (i >= H.info_count) return 0;
    return at(H.off_infos + 28 * i + 24 + (E_BWD(e) ? 1 : 0), 1)[0];
}

static int junction_at(uint32_t node, const char **ref, const char **name)
{
    uint32_t lo = 0, hi = H.junc_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2, n = at32(H.off_junc + 12 * mid);
        if (n == node) {
            *ref = str(at32(H.off_junc + 12 * mid + 4));
            *name = str(at32(H.off_junc + 12 * mid + 8));
            return 1;
        }
        if (n < node) lo = mid + 1; else hi = mid;
    }
    return 0;
}

/* ---------------------------------------------------------------- view transform */

typedef struct {
    double cx, cy;
    float s, c, inv;                     /* sin/cos(heading), pixels per Mercator metre */
    float ox, oy;                        /* focus on the screen */
    float k;                             /* perspective: 0 = flat */
    float rmin, rmax;                    /* depth range drawn (pixels ahead of the focus) */
} xf_t;

#define TILT_K    (1.0f / 220.0f)        /* full tilt: horizon 220 px above the focus */
#define FAR_W     3.6f                   /* nothing farther than 1/3.6 of its size */

static xf_t make_xf(const map_view_t *v)
{
    xf_t t;
    float a = v->heading * (float)PI_D / 180.0f;
    t.cx = v->cx; t.cy = v->cy;
    t.s = sinf(a); t.c = cosf(a);
    t.inv = 1.0f / v->mpp;
    t.ox = v->x + v->fx; t.oy = v->y + v->fy;
    t.k = v->tilt * TILT_K;
    if (t.k > 0) {
        float d = t.oy - (v->y + v->h);                      /* bottom edge, negative */
        t.rmin = 1.4f * d / (1 - t.k * d);
        t.rmax = (FAR_W - 1) / t.k;
        if (t.rmax > 1098) t.rmax = 1098;                    /* = the depth tables; with little tilt far above the screen */
    } else {
        t.rmin = -1e9f; t.rmax = 1e9f;
    }
    return t;
}

static void rot(const xf_t *t, double mx, double my, float *rx, float *ry)
{
    float dx = (float)(mx - t->cx) * t->inv, dy = (float)(my - t->cy) * t->inv;
    *rx = dx * t->c - dy * t->s;
    *ry = dx * t->s + dy * t->c;
}

/* returns the size factor at that depth */
static float proj(const xf_t *t, float rx, float ry, float *sx, float *sy)
{
    float sc = t->k > 0 ? 1.0f / (1 + t->k * ry) : 1.0f;
    *sx = t->ox + rx * sc;
    *sy = t->oy - ry * sc;
    return sc;
}

int map_to_screen(const map_view_t *v, double mx, double my, float *sx, float *sy)
{
    xf_t t = make_xf(v);
    float rx, ry;
    rot(&t, mx, my, &rx, &ry);
    if (t.k > 0 && (ry < t.rmin || ry > t.rmax)) { *sx = *sy = -1000; return 0; }
    proj(&t, rx, ry, sx, sy);
    return 1;
}

float map_scale_at(const map_view_t *v, float sy)
{
    xf_t t = make_xf(v);
    float Y = t.oy - sy;
    if (t.k <= 0) return 1;
    return 1 - t.k * Y > 1.0f / FAR_W ? 1 - t.k * Y : 1.0f / FAR_W;      /* sc = 1 - kY on the plane */
}

static void unproj(const xf_t *t, float sx, float sy, float *rx, float *ry)
{
    float X = sx - t->ox, Y = t->oy - sy;
    if (t->k > 0) {
        float w;
        *ry = t->k * Y < 1 - 1.0f / FAR_W ? Y / (1 - t->k * Y) : t->rmax;
        if (*ry > t->rmax) *ry = t->rmax;
        w = 1 + t->k * *ry;
        *rx = X * w;
    } else {
        *rx = X; *ry = Y;
    }
}

void map_from_screen(const map_view_t *v, float sx, float sy, double *mx, double *my)
{
    xf_t t = make_xf(v);
    float rx, ry;
    unproj(&t, sx, sy, &rx, &ry);
    *mx = t.cx + (rx * t.c + ry * t.s) * v->mpp;
    *my = t.cy + (-rx * t.s + ry * t.c) * v->mpp;
}

/* ---------------------------------------------------------------- coverage raster
 * Everything per point, segment and pixel is integer arithmetic: the unit's compiler does floating
 * point in software. Q6 = 1/64 pixel, Q8, Q14, Q16, Q18 accordingly. */

static uint32_t cov_w[GFX_W * GFX_H / 4];    /* words, so empty stretches can be skipped four at a time */
#define cov ((uint8_t *)cov_w)
static int cx0, cy0, cx1, cy1;           /* clip = view rectangle */
static int16_t span0[GFX_H], span1[GFX_H];   /* touched pixels of the current layer, per row */
static int dy0, dy1;                     /* touched rows */

static void layer_begin(void)
{
    int y;
    for (y = cy0; y <= cy1; y++) { span0[y] = GFX_W; span1[y] = -1; }
    dy0 = cy1 + 1; dy1 = cy0 - 1;
}

static void layer_end(color_t c)
{
    int x, y;
    unsigned crb = c & 0xFF00FF, cg = c & 0x00FF00;
    for (y = dy0; y <= dy1; y++) {
        uint8_t *cp = cov + y * GFX_W;
        color_t *fp = gfx_fb + y * GFX_W;
        int e = span1[y];
        for (x = span0[y]; x <= e; x++) {
            unsigned a = cp[x];
            if (!a) {                    /* nothing here: four pixels at a time */
                while (!(x & 3) && x + 4 <= e && !*(const uint32_t *)(const void *)(cp + x)) x += 4;
                if (!(a = cp[x])) continue;
            }
            cp[x] = 0;
            if (a >= 255) fp[x] = c;
            else {
                color_t d = fp[x];
                unsigned u = 256 - a;
                fp[x] = (((d & 0xFF00FF) * u + crb * a) >> 8 & 0xFF00FF) | (((d & 0x00FF00) * u + cg * a) >> 8 & 0x00FF00);
            }
        }
    }
}

static unsigned isqrt32(uint32_t v)
{
    uint32_t r = 0, b = 1u << 30;
    while (b > v) b >>= 2;
    while (b) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1;
        b >>= 2;
    }
    return r;
}

/* square root to about 0.3 % by table: the round caps need one per pixel */
static uint8_t sqrt_tab[256];            /* sqrt(k) * 16, k = 64..255 */
static void tables_init(void)
{
    int k;
    if (sqrt_tab[255]) return;
    for (k = 64; k < 256; k++) sqrt_tab[k] = (uint8_t)isqrt32((uint32_t)k * 256 + 128);
}
static unsigned fsqrt(uint32_t v)
{
    int s = 0;
    if (v < 256) return isqrt32(v);
    if (v >> 24) { v >>= 16; s = 8; }
    if (v >> 16) { v >>= 8; s += 4; }
    while (v >= 256) { v >>= 2; s++; }           /* 64..255 left */
    return ((unsigned)sqrt_tab[v] << s) >> 4;
}

/* moves the end (p, q) of a segment onto p = lim; (r, s) is the other end. Rare: 64-bit is fine */
#define CUT(p, q, r, s, lim) do { if ((p) == (r)) return; \
        q = s + (int)((long long)(q - s) * ((lim) - r) / (p - r)); p = (lim); } while (0)

/* one segment in screen Q6, half width Q8, round caps. Coverage = hw + 0.5 - distance: along (S) and
 * across (L) the segment both change by a constant per pixel, so the inner loop only adds. */
static void stroke_seg(int ax, int ay, int bx, int by, int hw8)
{
    int m = (hw8 >> 2) + 128, X0 = cx0 * 64 - m, X1 = (cx1 + 1) * 64 + m, Y0 = cy0 * 64 - m, Y1 = (cy1 + 1) * 64 + m, side;
    int ex, ey, len10, ux, uy, i0, i1, j0, j1, i, j, DS, DL, LEN, HW, band = 0;
    int32_t Srow, Lrow, XA = 0, KX = 0, HALF = 0;
    uint32_t HW2, IN2;
    if ((ax < X0 && bx < X0) || (ax > X1 && bx > X1) || (ay < Y0 && by < Y0) || (ay > Y1 && by > Y1)) return;
    for (side = 0; side < 2; side++) {       /* cut to the screen plus the line's width */
        int t;
        if (ax < X0) CUT(ax, ay, bx, by, X0); else if (ax > X1) CUT(ax, ay, bx, by, X1);
        if (ay < Y0) CUT(ay, ax, by, bx, Y0); else if (ay > Y1) CUT(ay, ax, by, bx, Y1);
        t = ax; ax = bx; bx = t; t = ay; ay = by; by = t;
    }
    if ((ax < X0 && bx < X0) || (ax > X1 && bx > X1)) return;
    ex = bx - ax; ey = by - ay;
    {
        uint32_t d2 = (uint32_t)(ex * ex) + (uint32_t)(ey * ey);
        len10 = d2 < 1u << 24 ? (int)isqrt32(d2 << 8) : (int)isqrt32(d2) << 4;
    }
    if (len10 < 10) { ux = 65536; uy = 0; len10 = 0; }
    else if (len10 < 1 << 15) { ux = ex * (1 << 20) / len10; uy = ey * (1 << 20) / len10; }
    else { ux = ex * (1 << 15) / (len10 >> 5); uy = ey * (1 << 15) / (len10 >> 5); }
    {
        int w = (hw8 >> 2) + 64;
        i0 = ((ax < bx ? ax : bx) - w) >> 6; i1 = ((ax > bx ? ax : bx) + w + 63) >> 6;
        j0 = ((ay < by ? ay : by) - w) >> 6; j1 = ((ay > by ? ay : by) + w + 63) >> 6;
    }
    if (i0 < cx0) i0 = cx0;
    if (j0 < cy0) j0 = cy0;
    if (i1 > cx1) i1 = cx1;
    if (j1 > cy1) j1 = cy1;
    if (i0 > i1 || j0 > j1) return;
    DS = ux; DL = uy; LEN = len10 << 6; HW = hw8 + 128;
    HW2 = (uint32_t)(HW * HW); IN2 = HW > 256 ? (uint32_t)((HW - 256) * (HW - 256)) : 0;
    {
        int px0 = i0 * 64 + 32 - ax, py0 = j0 * 64 + 32 - ay, aey = ey < 0 ? -ey : ey, aex = ex < 0 ? -ex : ex;
        Srow = (px0 * (ux >> 2) + py0 * (uy >> 2)) >> 4;
        Lrow = (px0 * (uy >> 2) - py0 * (ux >> 2)) >> 4;
        if (aey > 32 && aex < 64 * aey) {
            int half8 = hw8 * (len10 >> 4) / aey;
            if (half8 < 2000 * 256) {
                KX = ex * (1 << 15) / ey * 2;
                XA = (ax << 10) + (int32_t)((long long)KX * py0 >> 6);
                HALF = (half8 << 8) + 2 * 65536;
                band = 1;
            }
        }
    }
    if (j0 < dy0) dy0 = j0;
    if (j1 > dy1) dy1 = j1;
    for (j = j0; j <= j1; j++, Srow += uy, Lrow -= ux, XA += KX) {
        uint8_t *row = cov + j * GFX_W;
        int a0 = i0, a1 = i1, S, L;
        if (band) {                       /* x range of the band around the segment on this row */
            int lo = (XA - HALF) >> 16, hi = ((XA + HALF) >> 16) + 1;
            if (lo > a0) a0 = lo;
            if (hi < a1) a1 = hi;
            if (a0 > a1) continue;
        }
        if (a0 < span0[j]) span0[j] = (int16_t)a0;
        if (a1 > span1[j]) span1[j] = (int16_t)a1;
        S = Srow + (a0 - i0) * DS;
        L = Lrow + (a0 - i0) * DL;
        for (i = a0; i <= a1; i++, S += DS, L += DL) {
            int d, c;
            if (row[i] == 255) continue;          /* covered already: bends, crossings */
            if ((uint32_t)S <= (uint32_t)LEN) d = (L < 0 ? -L : L) >> 8;
            else {
                int s8 = (S < 0 ? S : S - LEN) >> 8, l8 = L >> 8;
                uint32_t q;
                if (s8 > HW || s8 < -HW || l8 > HW || l8 < -HW) continue;
                q = (uint32_t)(s8 * s8 + l8 * l8);
                if (q >= HW2) continue;                  /* a corner of the box around the round end */
                if (q <= IN2) { row[i] = 255; continue; }      /* well inside it: no root needed */
                d = (int)fsqrt(q);
            }
            c = HW - d;                       /* 1/256 px = alpha */
            if (c <= 0) continue;
            if (c > 255) c = 255;
            if (c > row[i]) row[i] = (uint8_t)c;
        }
    }
}

/* areas: edges of all rings of one area, even-odd, 4 sub-scanlines per pixel row, fixed point.
 * The edges wait in one list per starting sub-scanline (no sorting). */
#define MAX_AREA_EDGES 8192
typedef struct { int ybot; int32_t x, dx; int16_t next; } aedge_t;    /* sub-scanlines; x 16.16 at the start line */
static aedge_t ae[MAX_AREA_EDGES];
static int16_t ae_first[GFX_H * 4];
static int ae_n, ae_top, ae_bot;

static void area_begin(void)
{
    ae_n = 0; ae_top = (cy1 + 1) * 4; ae_bot = cy0 * 4;
}

static void area_edge(int x0, int y0, int x1, int y1)      /* screen Q6 */
{
    int yt, yb, dx, dy, slope;
    aedge_t *e;
    if (ae_n >= MAX_AREA_EDGES) return;
    if (y0 > y1) { int t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    /* sub-scanline n samples y = (n + 0.5) / 4 px = 16 n + 8 in Q6 */
    yt = (y0 + 7) >> 4;
    yb = (y1 + 7) >> 4;                                /* exclusive */
    if (yt < cy0 * 4) yt = cy0 * 4;
    if (yb > (cy1 + 1) * 4) yb = (cy1 + 1) * 4;
    if (yt >= yb) return;
    dx = x1 - x0; dy = y1 - y0;
    if (dx > -32768 && dx < 32768) slope = dx * 65536 / dy;
    else {
        long long s = (long long)dx * 65536 / dy;
        slope = s > 0x3FFFFFFF ? 0x3FFFFFFF : s < -0x3FFFFFFF ? -0x3FFFFFFF : (int)s;
    }
    if (!ae_n) memset(ae_first + cy0 * 4, 0xFF, (size_t)(cy1 + 1 - cy0) * 4 * sizeof *ae_first);
    e = &ae[ae_n];
    e->ybot = yb;
    e->x = x0 * 1024 + (int32_t)((long long)slope * (16 * yt + 8 - y0) >> 6);
    e->dx = slope >> 2;                                /* per sub-scanline */
    e->next = ae_first[yt]; ae_first[yt] = (int16_t)ae_n;
    if (yt < ae_top) ae_top = yt;
    if (yb > ae_bot) ae_bot = yb;
    ae_n++;
}

static void area_fill(void)
{
    static int acc[GFX_W + 2];                          /* differences: summed up once per pixel row */
    static int16_t act[MAX_AREA_EDGES];
    int32_t xs[512];
    int nact = 0, y, lo = cx1 + 1, hi = cx0 - 1;
    if (ae_n < 2) { area_begin(); return; }
    for (y = ae_top; y < ae_bot; y++) {
        int n = 0, p, a;
        for (a = ae_first[y]; a >= 0; a = ae[a].next) act[nact++] = (int16_t)a;
        for (a = 0; a < nact; ) {
            aedge_t *e = &ae[act[a]];
            if (e->ybot <= y) { act[a] = act[--nact]; continue; }
            if (n < 512) {               /* insertion sort: few crossings per line */
                int32_t x = e->x;
                int q = n++;
                while (q > 0 && xs[q - 1] > x) { xs[q] = xs[q - 1]; q--; }
                xs[q] = x;
            }
            e->x += e->dx;
            a++;
        }
        for (p = 0; p + 1 < n; p += 2) {
            int32_t xa = xs[p], xb = xs[p + 1];
            int ia, ib, fa, fb;
            if (xb <= cx0 << 16 || xa >= (cx1 + 1) << 16) continue;
            if (xa < cx0 << 16) xa = cx0 << 16;
            if (xb > (cx1 + 1) << 16) xb = (cx1 + 1) << 16;
            ia = xa >> 16; ib = xb >> 16;
            if (ia < lo) lo = ia;
            if (ib > hi) hi = ib;
            /* coverage of [xa, inf) minus coverage of [xb, inf), 64 = one full sub-scanline */
            fa = xa >> 10 & 63; fb = xb >> 10 & 63;
            acc[ia] += 64 - fa; acc[ia + 1] += fa;
            acc[ib] -= 64 - fb; acc[ib + 1] -= fb;
        }
        if ((y & 3) == 3 || y == ae_bot - 1) {     /* end of a pixel row: move into the coverage */
            if (hi >= lo) {
                int j = y >> 2, i, sum = 0, top = hi;
                uint8_t *row = cov + j * GFX_W;
                if (top > cx1) top = cx1;
                if (j < dy0) dy0 = j;
                if (j > dy1) dy1 = j;
                if (lo < span0[j]) span0[j] = (int16_t)lo;
                if (top > span1[j]) span1[j] = (int16_t)top;
                for (i = lo; i <= top; i++) {
                    int v;
                    sum += acc[i]; acc[i] = 0;
                    v = sum > 255 ? 255 : sum;
                    if (v > row[i]) row[i] = (uint8_t)v;
                }
                for (; i <= hi + 1; i++) acc[i] = 0;
            }
            lo = cx1 + 1; hi = cx0 - 1;
        }
    }
    area_begin();
}

/* ---------------------------------------------------------------- styles (artifact "Navigation") */

static int map_light;                    /* the light map (day): own colours, see map_set_light() */
void map_set_light(int on) { map_light = on != 0; }
#define C_MAP_GROUND (map_light ? 0xE3E6E0 : 0x0C1312)
#define C_MAP_GREEN  (map_light ? 0xCFE5C8 : 0x10201A)
#define C_MAP_WATER  (map_light ? 0xA9CFEA : 0x10303A)
#define C_ROUTE      (map_light ? 0x1F8FF0 : 0x45D4C8)
#define C_ROUTE_EDGE (map_light ? 0x0B4F94 : 0x0B3A36)
#define C_SKY_TOP    (map_light ? 0xBFD9EE : 0x07090B)
#define C_SKY_LOW    (map_light ? 0xE2ECF1 : 0x111A1A)

typedef struct { int cls; float width_m, min_px; color_t c; float max_mpp; } style_t;
/* drawn in this order; max_mpp: not drawn where the map is coarser (zoomed out, or far away in 3D) */
static const style_t layers[] = {
    { 22, 0, 0, 0x10201A, 30 },
    { 20, 0, 0, 0x10303A, 1e9f },
    { 21, 12, 1.2f, 0x10303A, 30 },
    { 7, 5, 0.8f, 0x18211F, 3 },
    { 6, 8, 1.2f, 0x1F2B29, 10 },
    { 5, 10, 1.6f, 0x263431, 20 },
    { 8, 9, 1.6f, 0x2C3C38, 40 },
    { 4, 12, 2.0f, 0x2C3C38, 40 },
    { 3, 14, 2.4f, 0x34473F, 80 },
    { 2, 17, 2.8f, 0x3A5048, 1e9f },
    { 1, 20, 3.2f, 0x41584E, 1e9f },
};
#define LAYER_COUNT ((int)(sizeof layers / sizeof layers[0]))
/* the same layers by day: white streets, main roads yellow, motorways orange (like printed maps) */
static const color_t layers_light[] = { 0xCFE5C8, 0xA9CFEA, 0xA9CFEA, 0xF7F7F4, 0xFFFFFF, 0xFFFFFF, 0xFFFFFF,
                                        0xFFFFFF, 0xFFF0B8, 0xFCD69A, 0xF6B26B };

static unsigned last_draw_ms;
static char draw_stats[96];
unsigned map_last_draw_ms(void) { return last_draw_ms; }
const char *map_draw_stats(void) { return draw_stats; }

/* ---- the perspective as tables over the depth ry (whole pixels, interpolated) */
#define DEPTH_LO (-512)
#define DEPTH_HI 1100
#define RX_LIM   (4000 * 64)
static struct {
    float k, rmin, rmax;                 /* what the tables were made for */
    int lo, hi;                          /* drawn depth range, Q6 */
    int ox, oy;                          /* focus on the screen, Q6 */
    uint16_t inv[DEPTH_HI - DEPTH_LO + 2];     /* size factor Q14 */
    uint32_t thr2[DEPTH_HI - DEPTH_LO + 2];    /* (1.2 screen pixels at that depth)^2, Q12 */
} P;

static void persp_init(const xf_t *t)
{
    int r;
    float lo = t->k > 0 ? t->rmin : DEPTH_LO + 2, hi = t->k > 0 ? t->rmax : DEPTH_HI - 2;
    tables_init();
    P.ox = (int)(t->ox * 64); P.oy = (int)(t->oy * 64);
    if (lo < DEPTH_LO + 2) lo = DEPTH_LO + 2;
    if (hi > DEPTH_HI - 2) hi = DEPTH_HI - 2;
    if (P.inv[0] && P.k == t->k && P.rmin == lo && P.rmax == hi) return;
    P.k = t->k; P.rmin = lo; P.rmax = hi;
    P.lo = (int)(lo * 64); P.hi = (int)(hi * 64);
    for (r = (int)lo - 2; r <= (int)hi + 2; r++) {
        float w = 1 + t->k * r;
        int q;
        if (w < 0.3f) w = 0.3f;
        q = (int)(16384 / w);
        P.inv[r - DEPTH_LO] = (uint16_t)(q > 65535 ? 65535 : q);
        P.thr2[r - DEPTH_LO] = (uint32_t)(1.44f * w * w * 4096);
    }
    P.inv[0] = 1;
}

static int scale_at(int ry)              /* Q14 */
{
    const uint16_t *p = P.inv + (ry >> 6) - DEPTH_LO;
    return p[0] + (((int)p[1] - (int)p[0]) * (ry & 63) >> 6);
}

static int project(int rx, int ry, int *sx, int *sy)     /* Q6 in and out; returns the size factor */
{
    int sc = scale_at(ry);
    *sx = P.ox + (rx < 32000 && rx > -32000 ? rx * sc >> 14 : rx * (sc >> 2) >> 12);
    *sy = P.oy - (ry * sc >> 14);
    return sc;
}

/* a line in turned-map Q6: cut to the drawn depth, put in perspective, stroke. The half width (Q8)
 * shrinks with distance; segments where the map is coarser than the layer allows are left out. */
static void line_r(int ax, int ay, int bx, int by, int hw8, int min_hw8, int sc_min)
{
    int sa, sb, x0, y0, x1, y1, side;
    if ((ay < P.lo && by < P.lo) || (ay > P.hi && by > P.hi)) return;
    if ((ax < -RX_LIM && bx < -RX_LIM) || (ax > RX_LIM && bx > RX_LIM)) return;
    for (side = 0; side < 2; side++) {
        int t;
        if (ay < P.lo) CUT(ay, ax, by, bx, P.lo); else if (ay > P.hi) CUT(ay, ax, by, bx, P.hi);
        if (ax < -RX_LIM) CUT(ax, ay, bx, by, -RX_LIM); else if (ax > RX_LIM) CUT(ax, ay, bx, by, RX_LIM);
        t = ax; ax = bx; bx = t; t = ay; ay = by; by = t;
    }
    if ((ax <= -RX_LIM && bx <= -RX_LIM) || (ax >= RX_LIM && bx >= RX_LIM)) return;
    sa = project(ax, ay, &x0, &y0);
    sb = project(bx, by, &x1, &y1);
    {
        int sc = (sa + sb) >> 1;
        if (sc < sc_min) return;
        if (sc < 16384) hw8 = hw8 * sc >> 14;     /* no wider than at the focus: saves pixels up front */
        if (hw8 < min_hw8) hw8 = min_hw8;
    }
    stroke_seg(x0, y0, x1, y1, hw8);
}

/* one ring of an area: turned Q6 in, cut to the depth range, perspective, edges */
#define RING_MAX 8192
static int ring_a[2 * RING_MAX], ring_b[2 * RING_MAX];

static int clip_ring_y(const int *in, int n, int *out, int lim, int keep_above)
{
    int k, m = 0;
    const int *a = in + 2 * (n - 1);
    for (k = 0; k < n && m < RING_MAX - 2; k++) {
        const int *b = in + 2 * k;
        int ia = keep_above ? a[1] >= lim : a[1] <= lim, ib = keep_above ? b[1] >= lim : b[1] <= lim;
        if (ia != ib) {
            out[2 * m] = a[0] + (int)((long long)(b[0] - a[0]) * (lim - a[1]) / (b[1] - a[1])); out[2 * m + 1] = lim; m++;
        }
        if (ib) { out[2 * m] = b[0]; out[2 * m + 1] = b[1]; m++; }
        a = b;
    }
    return m;
}

static void ring_r(int n, int y0, int y1)       /* ring in ring_a, its depth range */
{
    int *p = ring_a, fx = 0, fy = 0, px = 0, py = 0, k;
    if (y0 < P.lo || y1 > P.hi) {
        n = clip_ring_y(ring_a, n, ring_b, P.lo, 1);
        if (n < 3) return;
        n = clip_ring_y(ring_b, n, ring_a, P.hi, 0);
        if (n < 3) return;
    }
    for (k = 0; k < n; k++) {
        int sx, sy, rx = p[2 * k];
        if (rx < -RX_LIM) rx = -RX_LIM; else if (rx > RX_LIM) rx = RX_LIM;
        project(rx, p[2 * k + 1], &sx, &sy);
        if (k) area_edge(px, py, sx, sy); else { fx = sx; fy = sy; }
        px = sx; py = sy;
    }
    area_edge(px, py, fx, fy);
}

/* ---- tiles: unpacked copies of the draw data with their parts sorted by layer, kept between
 * frames. Before, every frame walked every tile once per layer through the page cache. */
typedef struct { uint32_t off; int16_t x0, y0, x1, y1; } part_t;     /* off: the part's u16 n; bit 31 = area, last ring */
typedef struct {
    int i, j;
    uint32_t len, used;                  /* 0 bytes = empty tile */
    uint8_t *data;
    part_t *part;                        /* grouped by layer: first[k] .. first[k + 1] */
    uint32_t first[LAYER_COUNT + 1], bytes;
} tile_t;
#define TILE_SLOTS  512
#define TILE_BYTES  (8u << 20)
#define TILE_MAX    (20u << 20)                 /* even if more is in view */
static tile_t tiles[TILE_SLOTS];
static uint32_t tile_clock, tile_bytes;
static unsigned tile_loads;
static int16_t tile_hash[1024];          /* (i, j) -> slot + 1; checked, else all are searched */

static void tile_drop(tile_t *t)
{
    free(t->data); free(t->part);
    tile_bytes -= t->bytes;
    memset(t, 0, sizeof *t);
}
static void tiles_clear(void)
{
    int k;
    for (k = 0; k < TILE_SLOTS; k++) if (tiles[k].used) tile_drop(&tiles[k]);
    memset(tile_hash, 0, sizeof tile_hash);
}

/* walks the features of a tile; with part != NULL fills the sorted list, else only counts */
static int tile_parts(const uint8_t *d, uint32_t len, uint32_t *count, part_t *part, uint32_t *at_k)
{
    const uint8_t *p = d, *end = d + len;
    while (p + 4 <= end) {
        int cls = p[0], kind = p[1], parts = rd16(p + 2), r, k;
        for (k = 0; k < LAYER_COUNT && layers[k].cls != cls; k++) {}
        p += 4;
        for (r = 0; r < parts; r++) {
            int n, q;
            if (p + 2 > end) return -1;
            n = rd16(p);
            if (p + 2 + 4 * n > end) return -1;
            if (k < LAYER_COUNT && n > (kind ? 2 : 1)) {
                if (part) {
                    part_t *o = &part[at_k[k]];
                    int x0 = 32767, y0 = 32767, x1 = -32768, y1 = -32768;
                    for (q = 0; q < n; q++) {
                        int x = (int16_t)rd16(p + 2 + 4 * q), y = (int16_t)rd16(p + 4 + 4 * q);
                        if (x < x0) x0 = x;
                        if (x > x1) x1 = x;
                        if (y < y0) y0 = y;
                        if (y > y1) y1 = y;
                    }
                    o->off = (uint32_t)(p - d) | (kind && r == parts - 1 ? 0x80000000u : 0);
                    o->x0 = (int16_t)x0; o->y0 = (int16_t)y0; o->x1 = (int16_t)x1; o->y1 = (int16_t)y1;
                }
                at_k[k]++;
            } else if (k < LAYER_COUNT && kind && r == parts - 1 && part && at_k[k] > count[k])
                part[at_k[k] - 1].off |= 0x80000000u;   /* a broken last ring: the one before closes the area */
            p += 2 + 4 * n;
        }
    }
    return 0;
}

/* A tile whose pages could not be read is not kept: the next picture asks again (map_incomplete()), after a short
 * pause. Until 2026-12-21 it stayed as an empty tile until the shell was started again (white squares on a drive). */
static unsigned tile_fail_ms;
static tile_t *tile_failed(int i, int j)
{
    static unsigned n;
    if (n++ < 40) plat_log("map: tile %d,%d not read, again soon", i, j);
    tile_fail_ms = map_now_ms() | 1;
    return NULL;
}

static tile_t *tile_get(int i, int j, int load)
{
    unsigned h = ((unsigned)i * 31 + (unsigned)j * 17) & 1023;
    int k = tile_hash[h] - 1, best = -1;
    const uint8_t *idx, *src;
    uint32_t toff, tlen;
    unsigned fails = page_fails;
    tile_t *t;
    if (k >= 0 && tiles[k].used && tiles[k].i == i && tiles[k].j == j) { tiles[k].used = tile_clock; return &tiles[k]; }
    for (k = 0; k < TILE_SLOTS; k++)
        if (tiles[k].used && tiles[k].i == i && tiles[k].j == j) { tile_hash[h] = (int16_t)(k + 1); tiles[k].used = tile_clock; return &tiles[k]; }
    if (!load || (tile_fail_ms && map_now_ms() - tile_fail_ms < 400)) return NULL;
    tile_fail_ms = 0;
    tile_loads++;
    idx = at(H.off_index + 8 * (j * H.tiles_x + i), 8);
    if (page_fails != fails || idx == zero_page) return tile_failed(i, j);
    toff = rd32(idx); tlen = rd32(idx + 4);
    if (tlen > 4u << 20) tlen = 0;                     /* damaged index */
    for (;;) {                                         /* a free slot; the oldest tiles go when memory is used up */
        int old = -1;
        best = -1;
        for (k = 0; k < TILE_SLOTS; k++) {
            if (!tiles[k].used) best = k;
            else if (tiles[k].used != tile_clock && (old < 0 || tiles[k].used < tiles[old].used)) old = k;
        }
        if (best >= 0 && (tile_bytes + 2 * tlen < TILE_BYTES || (old < 0 && tile_bytes + 2 * tlen < TILE_MAX))) break;
        if (old < 0) return NULL;                       /* everything is on the screen right now */
        tile_drop(&tiles[old]);
    }
    t = &tiles[best];
    if (tlen) {
        uint32_t cnt[LAYER_COUNT], base[LAYER_COUNT], sum = 0;
        src = at(toff, tlen);
        if (src == zero_page || page_fails != fails) return tile_failed(i, j);
        {
            t->data = (uint8_t *)malloc(tlen);
            if (!t->data) return NULL;
            memcpy(t->data, src, tlen);
            memset(cnt, 0, sizeof cnt); memset(base, 0, sizeof base);
            if (tile_parts(t->data, tlen, base, NULL, cnt) != 0) { plat_log("map: tile %d,%d damaged", i, j); memset(cnt, 0, sizeof cnt); tlen = 0; }
            for (k = 0; k < LAYER_COUNT; k++) { t->first[k] = base[k] = sum; sum += cnt[k]; }
            t->first[LAYER_COUNT] = sum;
            if (sum) {
                t->part = (part_t *)malloc(sum * sizeof *t->part);
                if (!t->part) { free(t->data); memset(t, 0, sizeof *t); return NULL; }
                memcpy(cnt, base, sizeof cnt);
                tile_parts(t->data, tlen, base, t->part, cnt);
            }
            t->bytes = tlen + sum * (uint32_t)sizeof *t->part;
        }
    }
    t->len = tlen;
    t->i = i; t->j = j; t->used = tile_clock;
    tile_bytes += t->bytes;
    tile_hash[h] = (int16_t)(best + 1);
    return t;
}

/* tiles in view, with their nearest depth (3D: far tiles skip the small roads) */
#define MAX_VIEW_TILES 480
static struct { const tile_t *t; float near_w; int rx0, ry0; } vt[MAX_VIEW_TILES];
static int vt_n;
static int rot_c, rot_s;                 /* turn and scale, Q14 pixels per Mercator metre */

static void draw_layer(const map_view_t *v, const xf_t *t, const style_t *st, int layer, float scale)
{
    int q, any = 0;
    float hw = st->width_m / scale / v->mpp / 2, min_hw = st->min_px / 2, mm = st->max_mpp * (t->k > 0 ? 0.6f : 1);
    int hw8, min8, sc_min;
    if (hw < min_hw) hw = min_hw;
    hw8 = (int)(hw * 256); min8 = t->k > 0 ? (int)(min_hw * 0.6f * 256) : hw8;
    sc_min = t->k > 0 && v->mpp / mm * 16384 < 60000 ? (int)(v->mpp / mm * 16384) : 0;
    for (q = 0; q < vt_n; q++) {
        const tile_t *tl = vt[q].t;
        uint32_t e, e1 = tl->first[layer + 1];
        int rx0 = vt[q].rx0, ry0 = vt[q].ry0;
        if (tl->first[layer] == e1 || v->mpp * vt[q].near_w > mm) continue;
        if (!any) { layer_begin(); area_begin(); any = 1; }
#define ROT_PT(pt, k, X, Y) do { int dx_ = (int16_t)rd16((pt) + 4 * (k)), dy_ = (int16_t)rd16((pt) + 4 * (k) + 2); \
        X = rx0 + ((dx_ * rot_c - dy_ * rot_s) >> 8); Y = ry0 + ((dx_ * rot_s + dy_ * rot_c) >> 8); } while (0)
        for (e = tl->first[layer]; e < e1; e++) {
            const part_t *pa = &tl->part[e];
            const uint8_t *pt = tl->data + (pa->off & 0x7FFFFFFF);
            int n = rd16(pt), k, mx, my, hx, hy;
            /* outside the view? centre of the box, and how far it reaches in any direction */
            hx = (pa->x1 - pa->x0 + 1) >> 1; hy = (pa->y1 - pa->y0 + 1) >> 1;
            {
                int cx = (pa->x0 + pa->x1) >> 1, cy = (pa->y0 + pa->y1) >> 1, ac = rot_c < 0 ? -rot_c : rot_c, as = rot_s < 0 ? -rot_s : rot_s;
                int rx, ry, far_y, lim;
                mx = rx0 + ((cx * rot_c - cy * rot_s) >> 8); my = ry0 + ((cx * rot_s + cy * rot_c) >> 8);
                rx = ((hx * ac + hy * as) >> 8) + 64; ry = ((hx * as + hy * ac) >> 8) + 64;
                if (my + ry < P.lo || my - ry > P.hi) goto next;
                far_y = my + ry > P.hi ? P.hi : my + ry;
                lim = v->w * 64 + (t->k > 0 && far_y > 0 ? (int)(((long long)v->w * 64 * (far_y >> 6)) * 5 / 1100) : 0) + (hw8 >> 2);
                if (mx - rx > lim || mx + rx < -lim) goto next;
            }
            pt += 2;
            if (layers[layer].cls != 20 && layers[layer].cls != 22) {
                int ax, ay;
                ROT_PT(pt, 0, ax, ay);
                for (k = 1; k < n; k++) {
                    int bx, by, dx, dy;
                    ROT_PT(pt, k, bx, by);
                    /* points closer than ~1.2 px on the screen: skip (far away in 3D there are many) */
                    dx = bx - ax; dy = by - ay;
                    if (k < n - 1 && dx < 1024 && dx > -1024 && dy < 1024 && dy > -1024 && by > P.lo && by < P.hi &&
                        (uint32_t)(dx * dx + dy * dy) < P.thr2[(by >> 6) - DEPTH_LO]) continue;
                    line_r(ax, ay, bx, by, hw8, min8, sc_min);
                    ax = bx; ay = by;
                }
                continue;
            }
            {
                int m = 0, lx = 0, ly = 0, y0 = 0x7FFFFFFF, y1 = -0x7FFFFFFF;
                if (n > RING_MAX - 4) n = RING_MAX - 4;
                for (k = 0; k < n; k++) {
                    int bx, by, dx, dy;
                    ROT_PT(pt, k, bx, by);
                    dx = bx - lx; dy = by - ly;
                    if (m && dx < 1024 && dx > -1024 && dy < 1024 && dy > -1024 && by > P.lo && by < P.hi &&
                        (uint32_t)(dx * dx + dy * dy) < P.thr2[(by >> 6) - DEPTH_LO] >> 1) continue;
                    ring_a[2 * m] = lx = bx; ring_a[2 * m + 1] = ly = by; m++;
                    if (by < y0) y0 = by;
                    if (by > y1) y1 = by;
                }
                if (m > 2) ring_r(m, y0, y1);
            }
        next:
            if (pa->off & 0x80000000u) area_fill();
        }
    }
    if (any) layer_end(map_light && layer < (int)(sizeof layers_light / sizeof layers_light[0]) ? layers_light[layer] : st->c);
}

/* the last map picture: redraws for a tap or the clock reuse it (the unit draws slowly) */
static color_t cache[GFX_W * GFX_H];
static map_view_t cache_view;
static int route_gen, cache_gen, cache_turn, cache_light;
static int turn_shown(void);
static int turn_line(int turn, double before, double after, double *xy, int max);

/* loading new map tiles may take this long per picture (ms, 0 = load everything) */
#ifndef LOAD_MS
#ifdef PREVIEW
#define LOAD_MS 0u
#else
#define LOAD_MS 60u
#endif
#endif
static int map_missing;
int map_incomplete(void) { return map_missing; }
static int route_ipoints(const int32_t **xy);

static int same_view(const map_view_t *a, const map_view_t *b)
{
    return a->cx == b->cx && a->cy == b->cy && a->mpp == b->mpp && a->heading == b->heading && a->tilt == b->tilt &&
           a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h && a->fx == b->fx && a->fy == b->fy;
}

static void sky_and_fog(const xf_t *t, const map_view_t *v)
{
    float ys = t->oy - t->rmax / (1 + t->k * t->rmax);     /* screen row of the far edge */
    int yf = (int)ys, y, x, fog = 26;
    if (yf > v->y) gfx_vgradient(v->x, v->y, v->w, yf - v->y + 1, C_SKY_TOP, C_SKY_LOW);
    for (y = yf < v->y ? v->y : yf; y < yf + fog && y < v->y + v->h; y++) {
        unsigned q = (unsigned)(fog - (y - yf)), a = q * q * 256 / (unsigned)(fog * fog), u = 256 - a;
        unsigned crb = (C_SKY_LOW & 0xFF00FF) * a, cg = (C_SKY_LOW & 0x00FF00) * a;
        color_t *p = gfx_fb + y * GFX_W + v->x;
        for (x = 0; x < v->w; x++, p++)
            *p = (((*p & 0xFF00FF) * u + crb) >> 8 & 0xFF00FF) | (((*p & 0x00FF00) * u + cg) >> 8 & 0x00FF00);
    }
}

static void map_draw_inner(const map_view_t *v);
static int map_moving;                   /* gliding: the next picture is another one, no copy is kept */
void map_set_moving(int on) { map_moving = on; }
void map_draw(const map_view_t *v)
{
    gfx_keep(1);                         /* the map has its own day and night colours */
    map_draw_inner(v);
    gfx_keep(0);
}
static void map_draw_inner(const map_view_t *v)
{
    unsigned t0 = map_now_ms();
    xf_t t = make_xf(v);
    double bx0 = 1e30, by0 = 1e30, bx1 = -1e30, by1 = -1e30;
    int k, row, tx0, ty0, tx1, ty1, i, j, pass, missing = 0;

    if (cache_ok && cache_gen == route_gen && cache_turn == turn_shown() && cache_light == map_light && same_view(v, &cache_view)) {
        for (row = v->y; row < v->y + v->h; row++)
            memcpy(gfx_fb + row * GFX_W + v->x, cache + row * GFX_W + v->x, v->w * sizeof(color_t));
        return;
    }
    cx0 = v->x; cy0 = v->y; cx1 = v->x + v->w - 1; cy1 = v->y + v->h - 1;
    gfx_clip(v->x, v->y, v->w, v->h);
    gfx_fill_rect(v->x, v->y, v->w, v->h, C_MAP_GROUND);
    if (!map_loaded()) { gfx_noclip(); return; }

    /* map area under the view: the screen corners on the ground (3D: the far edge at most) */
    {
        float sxs[2] = { (float)v->x, (float)(v->x + v->w) }, sys[2] = { (float)v->y, (float)(v->y + v->h) };
        for (k = 0; k < 4; k++) {
            float rx, ry;
            double mx, my;
            unproj(&t, sxs[k & 1], sys[k >> 1], &rx, &ry);
            mx = t.cx + (rx * t.c + ry * t.s) * v->mpp;
            my = t.cy + (-rx * t.s + ry * t.c) * v->mpp;
            if (mx < bx0) bx0 = mx;
            if (my < by0) by0 = my;
            if (mx > bx1) bx1 = mx;
            if (my > by1) by1 = my;
        }
    }
    tx0 = (int)floor((bx0 - H.min_x) / H.tile_m); tx1 = (int)floor((bx1 - H.min_x) / H.tile_m);
    ty0 = (int)floor((by0 - H.min_y) / H.tile_m); ty1 = (int)floor((by1 - H.min_y) / H.tile_m);
    if (tx0 < 0) tx0 = 0;
    if (ty0 < 0) ty0 = 0;
    if (tx1 >= (int)H.tiles_x) tx1 = H.tiles_x - 1;
    if (ty1 >= (int)H.tiles_y) ty1 = H.tiles_y - 1;

    persp_init(&t);
    rot_c = (int)(t.c * t.inv * 16384); rot_s = (int)(t.s * t.inv * 16384);
    tile_clock++;
    vt_n = 0;
    /* near tiles first; loading new ones may take LOAD_MS per picture, the rest comes with the next
     * one - a stretch of new map must not hold up the touch screen and the animation */
    for (pass = 0; pass < 2; pass++)
    for (j = ty0; j <= ty1; j++) {
        float lx0, ly0, stepx = H.tile_m * t.c * t.inv, stepy = H.tile_m * t.s * t.inv;
        rot(&t, H.min_x + (double)tx0 * H.tile_m, H.min_y + (double)j * H.tile_m, &lx0, &ly0);
        for (i = tx0; i <= tx1 && vt_n < MAX_VIEW_TILES; i++) {
            /* corners: (x, y), + (stepx, stepy) to the east, + (-stepy, stepx) to the north */
            float x = lx0 + (i - tx0) * stepx, y = ly0 + (i - tx0) * stepy, wn = 1;
            float rmin = y + (stepy < 0 ? stepy : 0) + (stepx < 0 ? stepx : 0);
            float rmaxc = y + (stepy > 0 ? stepy : 0) + (stepx > 0 ? stepx : 0);
            float rxmin = x + (stepx < 0 ? stepx : 0) - (stepy > 0 ? stepy : 0);
            float rxmax = x + (stepx > 0 ? stepx : 0) - (stepy < 0 ? stepy : 0);
            const tile_t *tl;
            if (t.k > 0) {
                float half;
                if (rmaxc < t.rmin || rmin > t.rmax) continue;       /* behind or beyond */
                if (rmin < t.rmin) rmin = t.rmin;
                wn = 1 + t.k * rmin;
                half = v->w * (1 + t.k * (rmaxc < t.rmax ? rmaxc : t.rmax)) / 2 + 40;
                /* measured from the focus, which is not the middle with the card on the left */
                half += fabsf(v->fx - v->w / 2.0f) * (1 + t.k * (rmaxc < t.rmax ? rmaxc : t.rmax));
                if (rxmin > half || rxmax < -half) continue;          /* beside the view */
            }
            if ((wn < 1.6f) != (pass == 0)) continue;
            tl = tile_get(i, j, !LOAD_MS || map_now_ms() - t0 < LOAD_MS);
            if (!tl) { missing++; continue; }
            if (!tl->len) continue;
            vt[vt_n].t = tl; vt[vt_n].near_w = wn;
            vt[vt_n].rx0 = (int)(x * 64); vt[vt_n].ry0 = (int)(y * 64);
            vt_n++;
        }
    }

    {
        unsigned ta = 0, tw = 0, tm = 0, tr = 0;
        float scale = (float)merc_scale(v->cy);           /* true metres per Mercator metre */
        for (k = 0; k < LAYER_COUNT; k++)
            if (v->mpp <= layers[k].max_mpp) {
                unsigned t1 = map_now_ms(), d;
                draw_layer(v, &t, &layers[k], k, scale);
                d = map_now_ms() - t1;
                if (layers[k].cls == 22) ta += d;
                else if (layers[k].cls >= 20) tw += d;
                else if (layers[k].cls >= 6 && layers[k].cls <= 7) tm += d;
                else tr += d;
            }
        sprintf(draw_stats, "t%d l%u g%u w%u m%u r%u", vt_n, tile_loads, ta, tw, tm, tr);
        tile_loads = 0;
    }

    /* the route on top: a dark edge, then the colour */
    {
        unsigned trt = map_now_ms();
        const int32_t *xy;
        int n = route_ipoints(&xy);
        if (n > 1) {
            int bcx = (int)floor(v->cx), bcy = (int)floor(v->cy), hw8, min8 = (int)(1.2f * 256);
            int X0 = (int)bx0, Y0 = (int)by0, X1 = (int)bx1 + 1, Y1 = (int)by1 + 1;
            float fx0, fy0;
            rot(&t, bcx, bcy, &fx0, &fy0);
            for (pass = 0; pass < 2; pass++) {
                int rx0 = (int)(fx0 * 64), ry0 = (int)(fy0 * 64), have = 0, ax = 0, ay = 0;
                hw8 = (int)((pass ? 3.6f : 5.2f) * (t.k > 0 ? 1.25f : 1) * 256);
                layer_begin();
                for (k = 1; k < n; k++) {
                    const int32_t *a = xy + 2 * k - 2, *b = xy + 2 * k;
                    int bx, by;
                    if ((a[0] < X0 && b[0] < X0) || (a[0] > X1 && b[0] > X1) ||
                        (a[1] < Y0 && b[1] < Y0) || (a[1] > Y1 && b[1] > Y1)) { have = 0; continue; }
#define ROT_M(p, X, Y) do { int dx_ = (p)[0] - bcx, dy_ = (p)[1] - bcy; \
        X = rx0 + ((dx_ * rot_c - dy_ * rot_s) >> 8); Y = ry0 + ((dx_ * rot_s + dy_ * rot_c) >> 8); } while (0)
                    if (!have) ROT_M(a, ax, ay);
                    ROT_M(b, bx, by);
                    line_r(ax, ay, bx, by, hw8, min8, 0);
                    ax = bx; ay = by; have = 1;
                }
                layer_end(pass ? C_ROUTE : C_ROUTE_EDGE);
            }
            /* a white arrow on the road where the next turn is */
            if (turn_shown() >= 0) {
                static double tl[2 * 96];
                double tmpp = v->mpp * merc_scale(v->cy), before = 30 * tmpp, after = 36 * tmpp;      /* pixels -> metres */
                int m = turn_line(turn_shown(), before < 16 ? 16 : before, after < 20 ? 20 : after, tl, 96);
                if (m > 2) {
                    float px[2 * 96], len = 0, ux, uy, hx, hy;
                    const float head = 15;                       /* length of the tip, pixels at the focus */
                    for (k = 0; k < m; k++) rot(&t, tl[2 * k], tl[2 * k + 1], &px[2 * k], &px[2 * k + 1]);
                    hx = px[2 * m - 2]; hy = px[2 * m - 1];
                    while (m > 2) {                              /* the shaft ends where the tip begins */
                        ux = hx - px[2 * m - 4]; uy = hy - px[2 * m - 3]; len = sqrtf(ux * ux + uy * uy);
                        if (len >= head) break;
                        m--;
                    }
                    ux = hx - px[2 * m - 4]; uy = hy - px[2 * m - 3]; len = sqrtf(ux * ux + uy * uy);
                    if (len > 1) {
                        float bx, by;
                        ux /= len; uy /= len;
                        bx = hx - ux * (len < head ? len : head); by = hy - uy * (len < head ? len : head);
                        px[2 * m - 2] = bx + ux * 2; px[2 * m - 1] = by + uy * 2;
                        for (pass = 0; pass < 2; pass++) {
                            float o = pass ? 0 : 1.8f, w = 9.5f + o;
                            int r[6], lo, hi;
                            layer_begin();
                            for (k = 1; k < m; k++)
                                line_r((int)(px[2 * k - 2] * 64), (int)(px[2 * k - 1] * 64), (int)(px[2 * k] * 64), (int)(px[2 * k + 1] * 64),
                                       (int)((3.4f + o) * 256), 384, 0);
                            r[0] = (int)((hx + ux * o * 1.6f) * 64); r[1] = (int)((hy + uy * o * 1.6f) * 64);
                            r[2] = (int)((bx - ux * o - uy * w) * 64); r[3] = (int)((by - uy * o + ux * w) * 64);
                            r[4] = (int)((bx - ux * o + uy * w) * 64); r[5] = (int)((by - uy * o - ux * w) * 64);
                            lo = hi = r[1];
                            for (k = 0; k < 6; k++) { ring_a[k] = r[k]; if (k & 1) { if (r[k] < lo) lo = r[k]; if (r[k] > hi) hi = r[k]; } }
                            if (hi > P.lo && lo < P.hi) { ring_r(3, lo, hi); area_fill(); }
                            layer_end(pass ? 0xFFFFFF : C_ROUTE_EDGE);
                        }
                    }
                }
            }
        }
        sprintf(draw_stats + strlen(draw_stats), " R%u", map_now_ms() - trt);
    }
    {
        unsigned t1 = map_now_ms();
        if (t.k > 0) sky_and_fog(&t, v);
        sprintf(draw_stats + strlen(draw_stats), " f%u", map_now_ms() - t1);
    }
    gfx_noclip();
    if (!map_moving) for (row = v->y; row < v->y + v->h; row++)
        memcpy(cache + row * GFX_W + v->x, gfx_fb + row * GFX_W + v->x, v->w * sizeof(color_t));
    cache_view = *v; cache_ok = !missing && !map_moving; cache_gen = route_gen; cache_turn = turn_shown(); cache_light = map_light;
    map_missing = missing;
    last_draw_ms = map_now_ms() - t0;
}

/* ================================================================ routing */

route_t route;

typedef struct {
    int at, end, type, exit;             /* from node at to node end (roundabout, turn across two carriageways) */
    char street[64], ref[24], exit_ref[12], sign[96], sign_ref[32];
    int lane_count;
    uint8_t lane_turn[12];
    uint16_t lane_use;
} man_t;

/* One computed route. The worker thread builds a new one (W) while the window thread keeps guiding
 * along the old one (R); route_adopt() swaps them. So a new calculation on the way never stops the
 * display, and nothing the window thread reads changes under it. */
enum { RC_MOTORWAY, RC_RURAL, RC_TOWN, RC_N };                /* kinds of road for the arrival time */
typedef struct { uint32_t name, ref; uint8_t cls, flags, maxspeed, kind; } seg_t;
typedef struct {
    double *pts;                         /* polyline, Mercator */
    int32_t *ipts;                       /* the same in whole metres, for drawing */
    uint32_t *nodes;                     /* graph nodes along the route */
    uint32_t *edges;                     /* edge used to leave nodes[k] (count - 1 of them) */
    float *dist;                         /* metres from the start to nodes[k] */
    float *time[RC_N];                   /* expected seconds up to nodes[k], per kind of road */
    seg_t *seg;                          /* what the guidance shows of edges[k]: no map reads on the way */
    int count;
    man_t mans[256];
    int nman;
    double dest_x, dest_y;
    char dest_name[64];
} rd_t;
static rd_t rd_a, rd_b, *R = &rd_a, *W = &rd_b;
static int rpos;                         /* index of the segment we are on */
static int off_count, wrong_count, man_next;
static volatile int rd_ready, rd_abort, rv_ok;          /* rv_ok: W still holds the route before the last one */

#define rpts   (W->pts)                  /* the building functions below work on W */
#define rnodes (W->nodes)
#define redges (W->edges)
#define rdist  (W->dist)
#define rcount (W->count)
#define mans   (W->mans)
#define man_count (W->nman)

int route_points(const double **xy) { *xy = R->pts; return route.active && !route.calculating ? R->count : 0; }
static int route_ipoints(const int32_t **xy) { *xy = R->ipts; return route.active && !route.calculating ? R->count : 0; }

static int class_kmh(int cls)
{
    static const int s[] = { 30, 120, 100, 70, 60, 50, 35, 15, 60 };
    return cls >= 1 && cls <= 8 ? s[cls] : 30;
}

/* What cars really average there, m/s: for the arrival time and, since 2026-12-21, for the choice of the way too
 * (pace_sc() brings the shortcuts of the map file to the same speeds). Measured from the logged drives of
 * 2026-12-19 to 21 (170 km): town 38 at "50", country 82 at "100", 72 at "80", 70 at "70", motorway 109.
 * route_learn() corrects it further. */
static float eta_speed(const uint8_t *e, int *kind)
{
    int ms = edge_maxspeed(e), cls = E_CLASS(e);
    float v;
    if (cls == 1 || (cls == 8 && (E_FLAGS(e) & 2)) || (cls == 2 && (ms == 0 || ms > 100))) {
        *kind = RC_MOTORWAY;
        v = ms == 255 ? 109 : ms == 0 ? (cls == 8 ? 55 : 100) : ms > 120 ? 109 : ms > 100 ? 103 : ms * 0.9f;
    } else if (ms > 50 || (ms == 0 && cls >= 2 && cls <= 4)) {
        *kind = RC_RURAL;
        v = ms == 0 ? (cls == 2 ? 88 : cls == 3 ? 72 : 64) : ms >= 100 ? 88 : ms > 70 ? ms * 0.91f : ms * 0.95f;
        if (cls >= 5 && v > 58) v = 58;                       /* lanes without a sign are "100" on paper */
    } else {
        *kind = RC_TOWN;
        v = ms == 0 ? class_kmh(cls) * 0.72f : ms > 40 ? ms * 0.69f : ms * 0.6f;
    }
    if (v < 5) v = 5;
    return v / 3.6f;
}

static uint32_t nearest_node(double x, double y)
{
    int tx = (int)floor((x - H.min_x) / H.tile_m), ty = (int)floor((y - H.min_y) / H.tile_m), r, i, j;
    uint32_t best = 0xFFFFFFFF;
    double bd = 1e30;
    for (r = 0; r <= 3 && best == 0xFFFFFFFF; r++)
        for (j = ty - r; j <= ty + r; j++)
            for (i = tx - r; i <= tx + r; i++) {
                uint32_t a, b, k;
                if (i < 0 || j < 0 || i >= (int)H.tiles_x || j >= (int)H.tiles_y) continue;
                a = at32(H.off_grid + 4 * (j * H.tiles_x + i));
                b = at32(H.off_grid + 4 * (j * H.tiles_x + i + 1));
                for (k = a; k < b; k++) {
                    uint32_t n = at32(H.off_grid + 4 * (H.tiles_x * H.tiles_y + 1) + 4 * k);
                    double dx = node_x(n) - x, dy = node_y(n) - y, d = dx * dx + dy * dy;
                    if (node_first(n + 1) == node_first(n)) continue;      /* no way out */
                    if (E_CLASS(edge(node_first(n))) == 7 && d > 400) continue;  /* not onto a service road */
                    if (d < bd) { bd = d; best = n; }
                }
            }
    return best;
}

static float bearing(double ax, double ay, double bx, double by)
{
    float d = (float)(atan2(bx - ax, by - ay) * 180 / PI_D);
    return d < 0 ? d + 360 : d;
}

static float turn_angle(float in, float out)      /* -180..180, positive = right */
{
    float d = out - in;
    while (d > 180) d -= 360;
    while (d < -180) d += 360;
    return d;
}

/* the road piece the car is driving on: near, and leading where it is heading. Taking the nearest
 * node instead often started on the other carriageway or a side road, so the new route did not fit
 * and the next calculation followed (log 2026-12-15: 17 in a row). Returns the edge or 0xFFFFFFFF. */
static uint32_t nearest_edge(double x, double y, float course, uint32_t *from)
{
    int tx = (int)floor((x - H.min_x) / H.tile_m), ty = (int)floor((y - H.min_y) / H.tile_m), i, j;
    int ix = (int)x, iy = (int)y;
    uint32_t best = 0xFFFFFFFF;
    float bs = 1e9f, sc = (float)merc_scale(y);
    for (j = ty - 1; j <= ty + 1; j++)
        for (i = tx - 1; i <= tx + 1; i++) {
            uint32_t a, b, k;
            if (i < 0 || j < 0 || i >= (int)H.tiles_x || j >= (int)H.tiles_y) continue;
            a = at32(H.off_grid + 4 * (j * H.tiles_x + i));
            b = at32(H.off_grid + 4 * (j * H.tiles_x + i + 1));
            for (k = a; k < b; k++) {
                uint32_t n = at32(H.off_grid + 4 * (H.tiles_x * H.tiles_y + 1) + 4 * k), e, e1;
                int ax = node_x(n) - ix, ay = node_y(n) - iy;
                if (ax > 1200 || ax < -1200 || ay > 1200 || ay < -1200) continue;
                e1 = node_first(n + 1);
                for (e = node_first(n); e < e1; e++) {
                    const uint8_t *p = edge(e);
                    uint32_t to = E_TO(p);
                    int cls = E_CLASS(p), bx = node_x(to) - ix, by = node_y(to) - iy;
                    float ex, ey, l2, t, qx, qy, score, turn;
                    if ((ax > 150 && bx > 150) || (ax < -150 && bx < -150) || (ay > 150 && by > 150) || (ay < -150 && by < -150)) continue;
                    ex = (float)(bx - ax); ey = (float)(by - ay);
                    l2 = ex * ex + ey * ey;
                    t = l2 > 0 ? -(ax * ex + ay * ey) / l2 : 0;
                    if (t < 0) t = 0; else if (t > 1) t = 1;
                    qx = ax + t * ex; qy = ay + t * ey;
                    score = sqrtf(qx * qx + qy * qy) * sc;
                    if (score > 90) continue;
                    turn = fabsf(turn_angle(course, bearing(ax, ay, bx, by)));
                    score += turn > 110 ? 80 : turn > 50 ? 30 : turn * 0.2f;
                    if (cls == 7) score += 15;
                    if (score < bs) { bs = score; best = e; *from = n; }
                }
            }
        }
    return best;
}

/* binary heap of (cost, node) */
/* search state per visited node only (all of Germany has tens of millions of nodes): an open hash
 * node -> {cost, how it was reached}. "from" is a full edge, or SHORTCUT | shortcut index. */
#define SHORTCUT 0x80000000u
#define ST_MAX   (1u << 21)                  /* 2M visited nodes = 25 MB at most */
static uint32_t *st_key;                 /* node + 1, 0 = free */
static float *st_cost;
static uint32_t *st_from;
static uint8_t *st_done;                 /* ST_* */
static float *st_h;                      /* seconds to the destination at best; kept: the node need not be read again */
enum { ST_DONE = 1, ST_REMOTE = 2, ST_NEAR2 = 4, ST_FAR2 = 8 };
static uint32_t st_cap, st_n;
static int st_full;

static void st_free(void)
{
    free(st_key); free(st_cost); free(st_from); free(st_done); free(st_h); st_h = NULL;
    st_key = NULL; st_cost = NULL; st_from = NULL; st_done = NULL; st_cap = 0;
}
static int st_alloc(uint32_t cap)
{
    st_free();
    st_key = calloc(cap, sizeof *st_key); st_cost = malloc(cap * sizeof *st_cost);
    st_from = malloc(cap * sizeof *st_from); st_done = malloc(cap); st_h = malloc(cap * sizeof *st_h);
    if (!st_key || !st_cost || !st_from || !st_done || !st_h) { st_free(); return -1; }
    st_cap = cap;
    return 0;
}
static void st_reset(void) { memset(st_key, 0, st_cap * sizeof *st_key); st_n = 0; st_full = 0; }
/* slot of node n; creates it (cost infinite) when new. Returns -1 when the table is full. */
static int32_t st_slot(uint32_t n, int create)
{
    uint32_t k = (n * 2654435761u) & (st_cap - 1);
    while (st_key[k]) {
        if (st_key[k] == n + 1) return (int32_t)k;
        k = (k + 1) & (st_cap - 1);
    }
    if (!create) return -1;
    if (st_n * 4 >= st_cap * 3) {                    /* grow, or give up */
        uint32_t *ok = st_key, *of = st_from, oc = st_cap, i;
        float *oco = st_cost, *oh = st_h;
        uint8_t *od = st_done;
        if (st_cap >= ST_MAX) { st_full = 1; return -1; }
        st_key = calloc(oc * 2, sizeof *st_key); st_cost = malloc(oc * 2 * sizeof *st_cost);
        st_from = malloc(oc * 2 * sizeof *st_from); st_done = malloc(oc * 2); st_h = malloc(oc * 2 * sizeof *st_h);
        if (!st_key || !st_cost || !st_from || !st_done || !st_h) {
            free(st_key); free(st_cost); free(st_from); free(st_done); free(st_h); st_h = oh;
            st_key = ok; st_cost = oco; st_from = of; st_done = od; st_full = 1; return -1;
        }
        st_cap = oc * 2;
        for (i = 0; i < oc; i++) if (ok[i]) {
            uint32_t j = ((ok[i] - 1) * 2654435761u) & (st_cap - 1);
            while (st_key[j]) j = (j + 1) & (st_cap - 1);
            st_key[j] = ok[i]; st_cost[j] = oco[i]; st_from[j] = of[i]; st_done[j] = od[i]; st_h[j] = oh[i];
        }
        free(ok); free(oco); free(of); free(od); free(oh);
        return st_slot(n, 1);
    }
    st_key[k] = n + 1; st_cost[k] = 1e30f; st_from[k] = 0xFFFFFFFF; st_done[k] = 0;
    st_n++;
    return (int32_t)k;
}
static uint32_t st_from_of(uint32_t n) { int32_t k = st_slot(n, 0); return k < 0 ? 0xFFFFFFFF : st_from[k]; }

/* shortcut graph (format 4): node list, first index, edges {to, cost ds, metres, chain offset} */
static int32_t short_index(uint32_t n)
{
    uint32_t lo = 0, hi = H.short_nodes;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2, v = at32(H.off_short + 4 * mid);
        if (v == n) return (int32_t)mid;
        if (v < n) lo = mid + 1; else hi = mid;
    }
    return -1;
}
#define SC_FIRST(i) at32(H.off_short + 4 * H.short_nodes + 4 * (i))
#define SC_EDGE(q)  (H.off_short + 8 * H.short_nodes + 4 + 16 * (q))
static uint32_t *heap_n;
static float *heap_k;
static int heap_len, heap_cap;

static void heap_push(uint32_t n, float k)
{
    int i;
    if (heap_len >= heap_cap) {
        heap_cap = heap_cap ? heap_cap * 2 : 65536;
        heap_n = realloc(heap_n, heap_cap * sizeof *heap_n);
        heap_k = realloc(heap_k, heap_cap * sizeof *heap_k);
    }
    i = heap_len++;
    while (i > 0) {
        int p = (i - 1) / 2;
        if (heap_k[p] <= k) break;
        heap_n[i] = heap_n[p]; heap_k[i] = heap_k[p]; i = p;
    }
    heap_n[i] = n; heap_k[i] = k;
}

static uint32_t heap_pop(void)
{
    uint32_t top = heap_n[0], n = heap_n[--heap_len];
    float k = heap_k[heap_len];
    int i = 0;
    for (;;) {
        int c = 2 * i + 1;
        if (c >= heap_len) break;
        if (c + 1 < heap_len && heap_k[c + 1] < heap_k[c]) c++;
        if (heap_k[c] >= k) break;
        heap_n[i] = heap_n[c]; heap_k[i] = heap_k[c]; i = c;
    }
    heap_n[i] = n; heap_k[i] = k;
    return top;
}

/* point on the route about `metres` before/after node index k, for steadier bearings */
static void route_point_near(int k, int dir, double metres, double *x, double *y)
{
    double left = metres / merc_scale(rpts[2 * k + 1]);
    int i = k;
    *x = rpts[2 * k]; *y = rpts[2 * k + 1];
    while (left > 0) {
        int j = i + dir;
        double dx, dy, d;
        if (j < 0 || j >= rcount) break;
        dx = rpts[2 * j] - rpts[2 * i]; dy = rpts[2 * j + 1] - rpts[2 * i + 1];
        d = sqrt(dx * dx + dy * dy);
        if (d >= left) { *x = rpts[2 * i] + dx * left / d; *y = rpts[2 * i + 1] + dy * left / d; return; }
        left -= d; i = j;
        *x = rpts[2 * i]; *y = rpts[2 * i + 1];
    }
}

/* angle of the other way out of node k that is closest to straight on (for "keep left / right") */
static int other_branch(int k, float in_bearing, float *angle, int *cls)
{
    uint32_t n = rnodes[k], e, prev = rnodes[k - 1], next = rnodes[k + 1];
    float best = 1e9f;
    int found = 0;
    for (e = node_first(n); e < node_first(n + 1); e++) {
        uint32_t to = E_TO(edge(e));
        float a;
        if (to == prev || to == next || E_CLASS(edge(e)) == 7) continue;
        a = turn_angle(in_bearing, bearing(node_x(n), node_y(n), node_x(to), node_y(to)));
        if (fabsf(a) < fabsf(best)) { best = a; found = 1; *cls = E_CLASS(edge(e)); }
    }
    *angle = best;
    return found;
}

/* ---- lanes */
static int parse_lanes(const char *s, uint8_t *turn)
{
    int n = 0;
    if (!s || !*s) return 0;
    turn[0] = 0;
    while (*s && n < 12) {
        const char *e = s;
        size_t len;
        while (*e && *e != '|' && *e != ';') e++;
        len = (size_t)(e - s);
#define IS(w) (len == sizeof w - 1 && !strncmp(s, w, len))
        if (IS("left")) turn[n] |= LANE_LEFT;
        else if (IS("slight_left")) turn[n] |= LANE_SLIGHT_LEFT;
        else if (IS("sharp_left")) turn[n] |= LANE_SHARP_LEFT;
        else if (IS("through") || IS("merge_to_left") || IS("merge_to_right")) turn[n] |= LANE_THROUGH;
        else if (IS("slight_right")) turn[n] |= LANE_SLIGHT_RIGHT;
        else if (IS("right")) turn[n] |= LANE_RIGHT;
        else if (IS("sharp_right")) turn[n] |= LANE_SHARP_RIGHT;
        else if (IS("reverse")) turn[n] |= LANE_UTURN;
#undef IS
        if (*e == '|') { n++; if (n < 12) turn[n] = 0; }
        if (!*e) { n++; break; }
        s = e + 1;
    }
    return n;
}

static uint16_t lanes_matching(const uint8_t *turn, int n, int bits)
{
    uint16_t m = 0;
    int k;
    for (k = 0; k < n; k++)
        if (turn[k] & bits) m |= (uint16_t)(1 << k);
    return m;
}

static uint16_t lanes_for(int type, int exit_no, const uint8_t *turn, int n)
{
    uint16_t m = 0, unmarked = 0;
    int k;
    for (k = 0; k < n; k++) if (!turn[k]) unmarked |= (uint16_t)(1 << k);
    switch (type) {
    case MAN_LEFT: m = lanes_matching(turn, n, LANE_LEFT | LANE_SHARP_LEFT); if (!m) m = lanes_matching(turn, n, LANE_SLIGHT_LEFT); break;
    case MAN_SHARP_LEFT: m = lanes_matching(turn, n, LANE_SHARP_LEFT | LANE_LEFT); break;
    case MAN_UTURN: m = lanes_matching(turn, n, LANE_UTURN); if (!m) m = lanes_matching(turn, n, LANE_LEFT); break;
    case MAN_RIGHT: m = lanes_matching(turn, n, LANE_RIGHT | LANE_SHARP_RIGHT); if (!m) m = lanes_matching(turn, n, LANE_SLIGHT_RIGHT); break;
    case MAN_SHARP_RIGHT: m = lanes_matching(turn, n, LANE_SHARP_RIGHT | LANE_RIGHT); break;
    case MAN_SLIGHT_LEFT: case MAN_KEEP_LEFT: case MAN_EXIT_LEFT:
        m = lanes_matching(turn, n, LANE_SLIGHT_LEFT);
        if (!m) m = lanes_matching(turn, n, LANE_LEFT);
        if (!m && n > 1) m = (uint16_t)((lanes_matching(turn, n, LANE_THROUGH) | unmarked) & ~(1 << (n - 1)));
        break;
    case MAN_SLIGHT_RIGHT: case MAN_KEEP_RIGHT: case MAN_EXIT_RIGHT:
        m = lanes_matching(turn, n, LANE_SLIGHT_RIGHT);
        if (!m) m = lanes_matching(turn, n, LANE_RIGHT);
        if (!m && n > 1) m = (uint16_t)((lanes_matching(turn, n, LANE_THROUGH) | unmarked) & ~1);
        break;
    case MAN_ROUNDABOUT:
        if (exit_no <= 1) { m = lanes_matching(turn, n, LANE_RIGHT | LANE_SLIGHT_RIGHT); if (!m) m = lanes_matching(turn, n, LANE_THROUGH); }
        else if (exit_no >= 3) { m = lanes_matching(turn, n, LANE_LEFT | LANE_SLIGHT_LEFT); if (!m) m = lanes_matching(turn, n, LANE_THROUGH); }
        else { m = lanes_matching(turn, n, LANE_THROUGH); if (!m) m = unmarked; }
        break;
    case MAN_ARRIVE: return 0;
    default: m = lanes_matching(turn, n, LANE_THROUGH); if (!m) m = unmarked; break;
    }
    return m;
}

static void copy_text(char *dst, size_t size, const char *src)
{
    size_t k = 0, j = 0;
    /* OSM lists destinations with ';': show them with a middle dot */
    while (src[j] && k + 4 < size) {
        if (src[j] == ';') { memcpy(dst + k, " \xC2\xB7 ", 4); k += 4; j++; continue; }
        dst[k++] = src[j++];
    }
    dst[k] = 0;
}

static void set_man(int k, int type, int exit_no, const uint8_t *ein, const uint8_t *eout)
{
    man_t *m = &mans[man_count];
    const char *ref = "", *jname = "";
    int j;
    memset(m, 0, sizeof *m);
    m->at = m->end = k; m->type = type; m->exit = exit_no;
    copy_text(m->street, sizeof m->street, eout ? edge_name(eout) : "");
    copy_text(m->ref, sizeof m->ref, eout ? edge_ref(eout) : "");
    if (!m->street[0] && m->ref[0]) strcpy(m->street, m->ref);
    /* signposts: exits and forks on fast roads, or links with a destination */
    if (eout && (type == MAN_EXIT_LEFT || type == MAN_EXIT_RIGHT || type == MAN_KEEP_LEFT || type == MAN_KEEP_RIGHT ||
                 E_CLASS(eout) == 8 || (E_FLAGS(ein) & 2))) {
        for (j = k; j < rcount - 1 && j < k + 8; j++) {          /* the sign often sits a little later on the link */
            const uint8_t *e = edge(redges[j]);
            if (str(info_field(e, I_DEST))[0] || str(info_field(e, I_DEST_REF))[0]) {
                copy_text(m->sign, sizeof m->sign, str(info_field(e, I_DEST)));
                copy_text(m->sign_ref, sizeof m->sign_ref, str(info_field(e, I_DEST_REF)));
                break;
            }
        }
        for (j = k - 2; j <= k + 2; j++)
            if (j > 0 && j < rcount && junction_at(rnodes[j], &ref, &jname)) {
                copy_text(m->exit_ref, sizeof m->exit_ref, ref);
                if (!m->sign[0]) copy_text(m->sign, sizeof m->sign, jname);
                break;
            }
    }
    /* lanes: on the way into the manoeuvre; the tag often sits on the piece just before */
    if (ein && type != MAN_ARRIVE) {
        const char *ls = edge_lanes(ein);
        float back = 0;
        for (j = k - 1; !ls[0] && j > 0 && back < 120; j--) {
            const uint8_t *e = edge(redges[j - 1]);
            back += E_M(e);
            if (info_field(e, I_NAME) != info_field(ein, I_NAME)) break;
            ls = edge_lanes(e);
        }
        m->lane_count = parse_lanes(ls, m->lane_turn);
        if (m->lane_count) {
            m->lane_use = lanes_for(type, exit_no, m->lane_turn, m->lane_count);
            if (!m->lane_use || m->lane_count < 2) m->lane_count = 0;
        }
    }
    man_count++;
}

/* change of direction at node k alone, seen over 12 m */
static float node_bend(int k)
{
    double ax, ay, bx, by;
    if (k < 1 || k >= rcount - 1) return 0;
    route_point_near(k, -1, 12, &ax, &ay);
    route_point_near(k, +1, 12, &bx, &by);
    return turn_angle(bearing(ax, ay, rpts[2 * k], rpts[2 * k + 1]), bearing(rpts[2 * k], rpts[2 * k + 1], bx, by));
}
static int node_ways(int k) { uint32_t n = rnodes[k]; return (int)(node_first(n + 1) - node_first(n)); }

/* How far the car really turns from node k on. The 25 m around the node alone said "slight" for real turns: wide corners
 * are drawn as a curve, a right turn over a slip road starts almost straight, and a left turn across a road with two
 * carriageways is two half turns. *end = the node where it is over. */
static float turn_whole(int k, float a, int *end)
{
    double ax, ay, bx, by, cx, cy, dx, dy;
    float back = 45, ahead = 45, in_b, t;
    int j, e = k;
    *end = k;
    if (E_CLASS(edge(redges[k])) == 8 && !(E_FLAGS(edge(redges[k - 1])) & 2) && E_CLASS(edge(redges[k - 1])) != 8) {
        for (j = k + 1; j < rcount - 1 && E_CLASS(edge(redges[j])) == 8 && rdist[j] - rdist[k] < 150; j++) { }
        if (rdist[j] - rdist[k] < 150) e = j;                    /* a slip road: up to where it joins the other road */
    } else {
        for (j = k + 1; j < rcount - 1 && rdist[j] - rdist[k] < (fabsf(a) < 45 ? 45 : 28); j++) {       /* the second half of the turn */
            float b = node_bend(j);
            if (node_ways(j) > 1 && fabsf(b) >= 20 && (b > 0) == (a > 0)) { e = j; break; }
        }
    }
    for (j = k - 1; j > 0 && rdist[k] - rdist[j] < back; j--)     /* not into the turn before or after this one */
        if (node_ways(j) > 2 && fabsf(node_bend(j)) > 25) { back = rdist[k] - rdist[j] - 1; break; }
    for (j = e + 1; j < rcount - 1 && rdist[j] - rdist[e] < ahead; j++)
        if (node_ways(j) > 2 && fabsf(node_bend(j)) > 25) { ahead = rdist[j] - rdist[e] - 1; break; }
    if (back < 10) back = 10;
    if (ahead < 10) ahead = 10;
    route_point_near(k, -1, back, &ax, &ay); route_point_near(k, -1, back * 0.35, &bx, &by);
    route_point_near(e, +1, ahead * 0.35, &cx, &cy); route_point_near(e, +1, ahead, &dx, &dy);
    in_b = bearing(ax, ay, bx, by);
    t = turn_angle(in_b, bearing(cx, cy, dx, dy));
    if (e != k && fabsf(t) > 150 && (a < 0) != (t < 0)) t = -t;   /* half a circle: the sign is chance */
    if ((t > 0) != (a > 0) || fabsf(t) <= fabsf(a)) return a;     /* a bend the other way belongs to the road */
    *end = e;
    return t;
}

static void build_manoeuvres(void)
{
    int k;
    man_count = 0;
    for (k = 1; k + 1 < rcount && man_count < 254; k++) {
        const uint8_t *ein = edge(redges[k - 1]), *eout = edge(redges[k]);
        uint32_t n = rnodes[k];
        int rb_in = E_FLAGS(ein) & 1, rb_out = E_FLAGS(eout) & 1, choices = (int)(node_first(n + 1) - node_first(n));
        double ax, ay, bx, by;
        float a, in_b, other;
        int type = MAN_NONE, other_cls = 0, has_other, end = k, same_road;
        float whole;
        if (rdist[k] < 30) continue;                              /* right at the start */
        if (rb_out && !rb_in) {                                   /* into a roundabout: count exits */
            int exits = 0, j;
            for (j = k + 1; j + 1 < rcount && (E_FLAGS(edge(redges[j])) & 1); j++) {
                uint32_t m = rnodes[j], e;
                for (e = node_first(m); e < node_first(m + 1); e++)
                    if (!(E_FLAGS(edge(e)) & 1)) { exits++; break; }
            }
            set_man(k, MAN_ROUNDABOUT, exits ? exits : 1, ein, edge(redges[j < rcount - 1 ? j : rcount - 2]));
            mans[man_count - 1].end = j < rcount - 1 ? j : rcount - 1;
            k = j;
            continue;
        }
        if (rb_in) continue;
        route_point_near(k, -1, 25, &ax, &ay);
        route_point_near(k, +1, 25, &bx, &by);
        in_b = bearing(ax, ay, rpts[2 * k], rpts[2 * k + 1]);
        a = turn_angle(in_b, bearing(rpts[2 * k], rpts[2 * k + 1], bx, by));
        if (choices < 2 && fabsf(a) < 60) continue;                /* no other way: just a bend */
        has_other = other_branch(k, in_b, &other, &other_cls);
        whole = fabsf(a) >= 12 && !(E_FLAGS(ein) & 2) ? turn_whole(k, a, &end) : a;
        same_road = info_field(ein, I_NAME) == info_field(eout, I_NAME) && info_field(ein, I_REF) == info_field(eout, I_REF) &&
                    (info_field(ein, I_NAME) || info_field(ein, I_REF)) && E_CLASS(ein) == E_CLASS(eout);
        /* our own road bends and the side street leaves more sharply: nothing to say */
        if (same_road && end == k && fabsf(a) < 55 && (!has_other || fabsf(other) > fabsf(a) + 20)) continue;
        if (fabsf(a) < 45 && fabsf(whole) < 45 && has_other && fabsf(other) < 60) {
            /* staying on the road while a ramp or slip road leaves: nothing to say */
            if (E_CLASS(eout) != 8 && other_cls == 8 &&
                (E_CLASS(eout) == E_CLASS(ein) || info_field(ein, I_NAME) == info_field(eout, I_NAME)))
                continue;
            /* a fork: which side of the other branch we take */
            int right = a > other;
            if ((E_FLAGS(ein) & 2) && E_CLASS(ein) != 8 && E_CLASS(eout) == 8) type = right ? MAN_EXIT_RIGHT : MAN_EXIT_LEFT;
            else if (E_FLAGS(ein) & 2) type = right ? MAN_KEEP_RIGHT : MAN_KEEP_LEFT;
            else if (fabsf(a) < 15) type = right ? MAN_KEEP_RIGHT : MAN_KEEP_LEFT;
            else type = a < 0 ? MAN_SLIGHT_LEFT : MAN_SLIGHT_RIGHT;
        } else if (fabsf(a) < 20) {
            if (info_field(ein, I_NAME) != info_field(eout, I_NAME) && info_field(eout, I_NAME) && !(E_FLAGS(eout) & 2) && choices > 2)
                type = MAN_STRAIGHT;
        } else if (fabsf(whole) < 40) type = a < 0 ? MAN_SLIGHT_LEFT : MAN_SLIGHT_RIGHT;
        else if (fabsf(whole) < 135) type = a < 0 ? MAN_LEFT : MAN_RIGHT;
        else if (fabsf(whole) < 165) type = a < 0 ? MAN_SHARP_LEFT : MAN_SHARP_RIGHT;
        else type = MAN_UTURN;
        if (type == MAN_NONE) continue;
        if (type == MAN_KEEP_LEFT || type == MAN_KEEP_RIGHT || type == MAN_STRAIGHT) end = k;
#ifdef TURN_TEST
        { extern void nav_test_man(int, float, float, int, double, double); nav_test_man(type, a, whole, end - k, rpts[2 * k], rpts[2 * k + 1]); }
#endif
        set_man(k, type, 0, ein, edge(redges[end < rcount - 1 ? end : k]));
        mans[man_count - 1].end = end;
        if (end > k) k = end;
    }
    set_man(rcount - 1, MAN_ARRIVE, 0, NULL, NULL);
    copy_text(mans[man_count - 1].street, sizeof mans[0].street, W->dest_name);
}

static uint32_t edge_owner(uint32_t ed)
{
    uint32_t lo = 0, hi = H.node_count;
    while (hi - lo > 1) { uint32_t mid = (lo + hi) / 2; if (node_first(mid) <= ed) lo = mid; else hi = mid; }
    return lo;
}

#define NEAR_M  12000.0
#define FAR_M   35000.0
/* with shortcuts: every road within 6 km of start or goal; the smaller roads are often the way on after leaving the
 * route (2 km only: 20 km detour and back to the old way, log 2026-12-19). In a big city that would be 100,000 road
 * points, so after LOCAL_MAX of them only 2 km count. */
#define SHORT_WIDE_M 6000.0
#define SHORT_NEAR_M 2000.0
#define LOCAL_MAX    20000
static double short_m = SHORT_WIDE_M;
#define TURN_BACK_S  45                          /* turning round right at the start: costs this much */
static uint32_t turn_back = 0xFFFFFFFF;          /* the road point the car comes from */
static unsigned last_settled;
/* how far the running search is: nodes near start and goal are cheap, the through-road network between them reads all
 * over the map. Expected numbers measured on the German map (9 to 670 km), times on the unit (2026-12-15). */
static volatile unsigned pr_local, pr_remote, pr_start, pr_fallback, pr_running;
static volatile float pr_km;

int map_route_progress(int *left_s)          /* 0..1000; left_s = seconds still to go, -1 = cannot say */
{
    float want_l, want_r, l = (float)pr_local, r = (float)pr_remote, spent, plan, rest, km = pr_km;
    *left_s = -1;
    if (!pr_running) return 0;
    spent = (map_now_ms() - pr_start) / 1000.0f;
    want_l = 4000 + 1200 * km; if (want_l > 30000) want_l = 30000;
    want_r = 0.6f * km * km;
    if (want_l < l * 1.1f) want_l = l * 1.1f;
    if (want_r < r * 1.1f) want_r = r * 1.1f;
    plan = 0.0003f * l + 0.0026f * r;
    rest = 0.0003f * (want_l - l) + 0.0026f * (want_r - r);
    rest *= (spent + 1) / (plan + 1) < 0.1f ? 0.1f : (spent + 1) / (plan + 1) > 8 ? 8 : (spent + 1) / (plan + 1);   /* this unit, now */
    if (!pr_fallback) *left_s = (int)(rest + 0.9f);
    return (int)(1000 * spent / (spent + rest + 0.01f));
}

static float pen_of(uint32_t e, int with_closed);
static float psc_of(uint32_t q);
static int pen_n, psc_n;
/* where a closed piece was met: around it every road counts again, as near the start - the way around it is often a small street */
#define OPEN_MAX 6
#define OPEN_M   1500.0
static double open_xy[2 * OPEN_MAX];
static int open_n;
static double open_near(double r2, double x, double y)
{
    int k;
    for (k = 0; k < open_n; k++) {
        double dx = x - open_xy[2 * k], dy = y - open_xy[2 * k + 1], d = dx * dx + dy * dy;
        d *= (short_m / OPEN_M) * (short_m / OPEN_M);
        if (d < r2) r2 = d;
    }
    return r2;
}
/* ---- route options: no motorway, the thrifty way, another way than the one driven now.
 * With any of them the shortcuts of the map file (built for the fastest way) are not used. */
static int ro_opts;                                     /* ROUTE_* for the next route_compute() */
static uint32_t *ro_old;                                /* ROUTE_ALT: the current route's edges, sorted */
static int ro_old_n;
void route_opts_set(int opts) { ro_opts = opts; }
static int u32_cmp(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
static int ro_on_old(uint32_t e)
{
    int lo = 0, hi = ro_old_n;
    while (lo < hi) { int m = (lo + hi) / 2; if (ro_old[m] < e) lo = m + 1; else hi = m; }
    return lo < ro_old_n && ro_old[lo] == e;
}
static int is_motorway(const uint8_t *p) { return E_CLASS(p) == 1 || (E_CLASS(p) == 8 && (E_FLAGS(p) & 2)); }
/* seconds an edge costs under the options; t = its plain time */
static float ro_cost(uint32_t e, const uint8_t *p, float t)
{
    if ((ro_opts & ROUTE_NO_MOTORWAY) && is_motorway(p)) t = t * 6 + 30;
    if (ro_opts & ROUTE_ECO) {                          /* fuel: distance counts, high speed costs extra */
        int kind;
        float v = eta_speed(p, &kind) * 3.6f;
        t = t * 0.5f + E_M(p) / 16.0f + (v > 80 ? t * (v - 80) / 50 : 0);
    }
    if (ro_old_n && ro_on_old(e)) t = t * 1.6f + 2;     /* another way: the old one costs more */
    return t;
}

static float eta_f[RC_N], eta_today;             /* the driver's own pace, defined further down */
/* seconds a shortcut really takes. The map file has its time at the signs' speeds (cost, s); the speed that
 * gives is brought to eta_speed() between fixed points. */
static float pace_sc(float cost, float m)
{
    static const float a[9][2] = { { 130, 109 }, { 120, 103 }, { 100, 88 }, { 80, 73 }, { 70, 67 }, { 60, 56 }, { 50, 34.5f }, { 30, 18 }, { 15, 10.5f } };
    static const unsigned char kind[9] = { RC_MOTORWAY, RC_MOTORWAY, RC_RURAL, RC_RURAL, RC_RURAL, RC_RURAL, RC_TOWN, RC_TOWN, RC_TOWN };
    float p, x;
    int k;
    if (m < 1 || cost <= 0) return cost;
    p = cost / m * 3.6f;                                    /* hours per 1000 km: adds up along the way, speeds do not */
    if (p <= 3.6f * 3.6f / 130) return cost * 130 / 109 * eta_f[RC_MOTORWAY];
    p /= 3.6f * 3.6f;                                       /* 1 / km/h */
    for (k = 0; k < 8; k++) {
        float p0 = 1 / a[k][0], p1 = 1 / a[k + 1][0];
        if (p > p1) continue;
        x = (p - p0) / (p1 - p0);
        return m * 3.6f * ((1 - x) * eta_f[kind[k]] / a[k][1] + x * eta_f[kind[k + 1]] / a[k + 1][1]);
    }
    return cost * 1.4f;
}
/* the fastest anything can go, m/s: the search looks that far ahead */
static float pace_max(void)
{
    static const float top[RC_N] = { 109, 91, 40 };
    float v = 0;
    int k;
    for (k = 0; k < RC_N; k++) if (top[k] / eta_f[k] > v) v = top[k] / eta_f[k];
    return v / 3.6f;
}
/* does this way out of the first road point turn straight back? */
static int turns_back(const uint8_t *e) { return turn_back != 0xFFFFFFFF && E_TO(e) == turn_back; }

static int astar(uint32_t s, uint32_t d, double from_x, double from_y, double dest_x, double dest_y, int levels)
{
    uint32_t n, e;
    float vtop = pace_max(), vmax = (ro_opts & ROUTE_ECO) ? 1 / (0.5f / vtop + 1 / 16.0f) : vtop;
    double sc = merc_scale(from_y), near2 = NEAR_M / sc, far2 = FAR_M / sc, short2;
    int shortcuts = levels && H.short_nodes > 0 && !ro_opts;
    int32_t k0;
    short_m = SHORT_WIDE_M;
    short2 = short_m / sc;
    near2 *= near2; far2 *= far2; short2 *= short2;
/* what a new node needs from the map: read once, not at every edge that leads to it */
#define ST_NEW(slot, node) do { \
        double nx = node_x(node), ny = node_y(node), ax = nx - from_x, ay = ny - from_y, bx = nx - dest_x, by = ny - dest_y; \
        double ra = ax * ax + ay * ay, rb = bx * bx + by * by, r2 = ra < rb ? ra : rb; \
        if (open_n) r2 = open_near(r2, nx, ny); \
        st_h[slot] = (float)(sqrt(rb) * sc) / vmax; \
        st_done[slot] = (uint8_t)((r2 > short2 ? ST_REMOTE : 0) | (r2 > near2 ? ST_NEAR2 : 0) | (r2 > far2 ? ST_FAR2 : 0)); \
    } while (0)
    st_reset();
    heap_len = 0;
    last_settled = 0;
    if (!levels) pr_fallback = 1;                /* every road of the map: no forecast */
    k0 = st_slot(s, 1);
    st_cost[k0] = 0; st_from[k0] = 0xFFFFFFFF;
    ST_NEW(k0, s);
    heap_push(s, 0);
    while (heap_len) {
        int min_class = 99, remote = 0, chain = 0;              /* classes above min_class are skipped here */
        int32_t kn;
        float gn;
        n = heap_pop();
        if (rd_abort) return 0;
        kn = st_slot(n, 0);
        if (kn < 0 || (st_done[kn] & ST_DONE)) continue;
        st_done[kn] |= ST_DONE;
        gn = st_cost[kn];
        last_settled++;
        if (n == d) return 1;
        if (levels) {
            if (shortcuts) remote = st_done[kn] & ST_REMOTE;
            else if (st_done[kn] & ST_FAR2) min_class = 4; else if (st_done[kn] & ST_NEAR2) min_class = 5;
        }
        if (remote) pr_remote++;
        else if (++pr_local > LOCAL_MAX && shortcuts && short_m > SHORT_NEAR_M) {
            short_m = SHORT_NEAR_M;
            short2 = short_m / sc; short2 *= short2;
        }
        if (shortcuts) {                          /* the folded through-road network */
            int32_t si = short_index(n);
            if (si >= 0) {
                uint32_t q, q1 = SC_FIRST(si + 1);
                for (q = SC_FIRST(si); q < q1; q++) {
                    const uint8_t *se = at(SC_EDGE(q), 16);
                    uint32_t to = rd32(se);
                    uint32_t ch = rd32(se + 12);
                    float c = gn + pace_sc(rd32(se + 4) * 0.1f, (float)rd32(se + 8)) + (psc_n ? psc_of(q) : 0);
                    int32_t kt;
                    if (n == s && turns_back(edge(at32(H.off_short + ch + 4)))) c += TURN_BACK_S;
                    kt = st_slot(to, 1);
                    if (kt < 0) return 0;
                    if (c < st_cost[kt]) {
                        if (st_cost[kt] >= 1e30f) ST_NEW(kt, to);
                        st_cost[kt] = c;
                        st_from[kt] = SHORTCUT | q;
                        heap_push(to, c + st_h[kt]);
                    }
                }
            }
            if (remote && si >= 0) continue;         /* far from start and goal: shortcuts only */
            /* between two branch points, e.g. on a motorway with the next exit far off: along the big road to it
             * (without this the search ended here and every road of the country was tried: 55 s, log 2026-12-19) */
            chain = remote;
        }
        for (e = node_first(n); e < node_first(n + 1); e++) {
            const uint8_t *p = edge(e);
            uint32_t to = E_TO(p);
            int cls = E_CLASS(p), kind;
            float c;
            int32_t kt;
            if (cls != 8 && cls > (chain ? 4 : min_class)) continue;
            c = E_M(p) / eta_speed(p, &kind);
            c *= eta_f[kind];
            if (ro_opts) c = ro_cost(e, p, c);
            c += gn;
            if (n == s && turns_back(p)) c += TURN_BACK_S;
            if (cls == 7) c += 20;                        /* service roads only when needed */
            if (pen_n) c += pen_of(e, 1);
            kt = st_slot(to, 1);
            if (kt < 0) return 0;
            if (c < st_cost[kt]) {
                if (st_cost[kt] >= 1e30f) ST_NEW(kt, to);
                st_cost[kt] = c;
                st_from[kt] = e;
                heap_push(to, c + st_h[kt]);
            }
        }
    }
    return 0;
}
unsigned map_route_settled(void) { return last_settled; }

/* Two levels: within NEAR_M of start or destination every road counts; farther away only the
 * through roads (tertiary and up, 12 km: no small streets; 35 km: secondary and up). That is how a
 * long route stays small enough for the unit; if it finds nothing, the full search runs. */
static void rd_free(rd_t *r)
{
    int c;
    free(r->pts); free(r->ipts); free(r->nodes); free(r->edges); free(r->dist); free(r->seg);
    for (c = 0; c < RC_N; c++) { free(r->time[c]); r->time[c] = NULL; }
    r->pts = NULL; r->ipts = NULL; r->nodes = NULL; r->edges = NULL; r->dist = NULL; r->seg = NULL;
    r->count = r->nman = 0;
}
static int rd_alloc(rd_t *r, int n)
{
    int c, ok;
    rd_free(r);
    r->pts = (double *)malloc(2 * n * sizeof *r->pts); r->ipts = (int32_t *)malloc(2 * n * sizeof *r->ipts);
    r->nodes = (uint32_t *)malloc(n * sizeof *r->nodes); r->edges = (uint32_t *)malloc(n * sizeof *r->edges);
    r->dist = (float *)malloc(n * sizeof *r->dist); r->seg = (seg_t *)calloc(n, sizeof *r->seg);
    ok = r->pts && r->ipts && r->nodes && r->edges && r->dist && r->seg;
    for (c = 0; c < RC_N; c++) { r->time[c] = (float *)malloc(n * sizeof(float)); ok = ok && r->time[c]; }
    if (!ok) { rd_free(r); return -1; }
    r->count = n;
    return 0;
}

/* ---- walking along a road without a route */

/* the edge that goes on from edge e (which starts at node `from`) the way the road does; 0xFFFFFFFF = it ends here */
static uint32_t road_next(uint32_t from, uint32_t e)
{
    uint32_t n = E_TO(edge(e)), k, k1 = node_first(n + 1), best = 0xFFFFFFFF, name = info_field(edge(e), I_NAME), ref = info_field(edge(e), I_REF);
    int cls = E_CLASS(edge(e)), ways = 0, same_best = 0;
    float in = bearing(node_x(from), node_y(from), node_x(n), node_y(n)), bs = 1e9f, ba = 0;
    for (k = node_first(n); k < k1; k++) {
        uint32_t to = E_TO(edge(k));
        int c = E_CLASS(edge(k)), same;
        float a, score;
        if (to == from || (c == 7 && cls != 7)) continue;
        ways++;
        a = fabsf(turn_angle(in, bearing(node_x(n), node_y(n), node_x(to), node_y(to))));
        same = (name && info_field(edge(k), I_NAME) == name) || (ref && info_field(edge(k), I_REF) == ref);
        score = a + (same ? 0 : 35) + (c == 8 && cls != 8 ? 45 : 0) + (c != cls ? 10 : 0);
        if (score < bs) { bs = score; best = k; ba = a; same_best = same; }
    }
    if (best != 0xFFFFFFFF && ways > 1 && ba > (same_best ? 100 : 50)) return 0xFFFFFFFF;     /* the driver has to choose */
    return best;
}

#define AH_N 400
#define AH_M 2600
static double ah_xy[2 * AH_N];
static float ah_d[AH_N], ah_pos;
static int ah_n;

static double line_dist2(const double *p, double x, double y, double *t_out)
{
    double ex = p[2] - p[0], ey = p[3] - p[1], l2 = ex * ex + ey * ey, t = l2 > 0 ? ((x - p[0]) * ex + (y - p[1]) * ey) / l2 : 0, qx, qy;
    if (t < 0) t = 0; else if (t > 1) t = 1;
    qx = p[0] + t * ex - x; qy = p[1] + t * ey - y;
    *t_out = t;
    return qx * qx + qy * qy;
}

static int ah_find(double x, double y, int from, double near_m, float *at, float *dir)
{
    double lim = near_m / merc_scale(y), best = lim * lim, t;
    int k, found = 0;
    for (k = from; k + 1 < ah_n; k++) {
        double d = line_dist2(ah_xy + 2 * k, x, y, &t);
        if (d < best) {
            best = d; found = 1; *at = ah_d[k] + (float)t * (ah_d[k + 1] - ah_d[k]);
            if (dir) *dir = bearing(ah_xy[2 * k], ah_xy[2 * k + 1], ah_xy[2 * k + 2], ah_xy[2 * k + 3]);
        }
    }
    return found;
}

void map_ahead_update(double x, double y, float course, int kmh)
{
    static unsigned tried;
    static int ends;
    unsigned now = map_now_ms();
    uint32_t e, from, n;
    float at, dir = 0;
    double sc;
    if (!map_loaded() || course < 0) { ah_n = 0; return; }
    if (ah_n > 1 && ah_find(x, y, 0, 30, &at, &dir) && fabsf(turn_angle(dir, course)) < 70) {
        ah_pos = at;
        if (ends || ah_d[ah_n - 1] - at > 2050) return;
        if (now - tried < 4000) return;
    } else {
        if (now - tried < 2000) { if (now - tried > 1200) ah_n = 0; return; }
        ah_n = 0;
        if (kmh < 5) return;
    }
    tried = now;
    e = nearest_edge(x, y, course, &from);
    if (e == 0xFFFFFFFF) { ah_n = 0; return; }
    sc = merc_scale(y);
    ah_xy[0] = node_x(from); ah_xy[1] = node_y(from); ah_d[0] = 0; ah_n = 1; ends = 0;
    for (;;) {
        double dx, dy;
        n = E_TO(edge(e));
        ah_xy[2 * ah_n] = node_x(n); ah_xy[2 * ah_n + 1] = node_y(n);
        dx = ah_xy[2 * ah_n] - ah_xy[2 * ah_n - 2]; dy = ah_xy[2 * ah_n + 1] - ah_xy[2 * ah_n - 1];
        ah_d[ah_n] = ah_d[ah_n - 1] + (float)(sqrt(dx * dx + dy * dy) * sc);
        ah_n++;
        if (ah_n == AH_N || ah_d[ah_n - 1] > AH_M) break;
        e = road_next(from, e);
        if (e == 0xFFFFFFFF) { ends = 1; break; }
        from = n;
    }
    if (!ah_find(x, y, 0, 60, &ah_pos, NULL)) ah_n = 0;
}

int map_ahead(double x, double y, int near_m)
{
    float at;
    if (ah_n < 2 || !ah_find(x, y, 0, near_m, &at, NULL) || at < ah_pos) return -1;
    return (int)(at - ah_pos);
}

/* ---- closed roads and delays on the way: extra seconds on single edges */
static route_avoid_t av[ROUTE_AVOID_MAX];
static int av_n;
#define PEN_MAX 1200
static uint32_t pen_e[PEN_MAX], pen_bits[64];           /* edges, and a quick "surely not" */
static float pen_s[PEN_MAX];
static uint8_t pen_closed[PEN_MAX];
#define PSC_MAX 64
static uint32_t psc_q[PSC_MAX];                         /* shortcuts that contain such edges, found as they turn up */
static float psc_s[PSC_MAX];

void route_avoid_set(const route_avoid_t *a, int n)
{
    if (n > ROUTE_AVOID_MAX) n = ROUTE_AVOID_MAX;
    if (n > 0) memcpy(av, a, n * sizeof *a);
    av_n = n < 0 ? 0 : n;
}

static void pen_add(uint32_t e, float s, int closed)
{
    if (pen_n == PEN_MAX) return;
    pen_e[pen_n] = e; pen_s[pen_n] = s; pen_closed[pen_n++] = (uint8_t)closed;
    pen_bits[e >> 5 & 63] |= 1u << (e & 31);
}
static float pen_of(uint32_t e, int with_closed)
{
    float s = 0;
    int k;
    if (!pen_n || !(pen_bits[e >> 5 & 63] >> (e & 31) & 1)) return 0;
    for (k = 0; k < pen_n; k++) if (pen_e[k] == e && (with_closed || !pen_closed[k])) s += pen_s[k];
    return s;
}

/* from edge e on along the road for `length` metres; seconds in all (closed: on every edge) */
static void pen_walk(uint32_t from, uint32_t e, int length, int closed, float seconds)
{
    float m = 0;
    int k;
    for (k = 0; k < 300 && e != 0xFFFFFFFF; k++) {
        float l = E_M(edge(e));
        uint32_t n = E_TO(edge(e));
        pen_add(e, closed ? seconds : seconds * (l < length - m ? l : length - m) / length, closed);
        m += l;
        if (m >= length) break;
        e = road_next(from, e);
        from = n;
    }
}

static void pen_build(void)
{
    int k;
    pen_n = psc_n = open_n = 0;
    memset(pen_bits, 0, sizeof pen_bits);
    for (k = 0; k < av_n && !rd_abort; k++) {
        const route_avoid_t *a = av + k;
        uint32_t e, from, b;
        int length = a->length_m < 30 ? 30 : a->length_m > 15000 ? 15000 : a->length_m;
        if (a->x != a->x2 || a->y != a->y2) {
            e = nearest_edge(a->x, a->y, bearing(a->x, a->y, a->x2, a->y2), &from);
            if (e != 0xFFFFFFFF) pen_walk(from, e, length, a->closed, (float)a->seconds);
            continue;
        }
        /* only a point: the road it lies on, both ways */
        {
            float c, bs = 1e9f;
            uint32_t be = 0xFFFFFFFF, bf = 0;
            double sc = merc_scale(a->y);
            for (c = 0; c < 360; c += 45) {
                double p[4], t, d;
                e = nearest_edge(a->x, a->y, c, &from);
                if (e == 0xFFFFFFFF) continue;
                p[0] = node_x(from); p[1] = node_y(from); p[2] = node_x(E_TO(edge(e))); p[3] = node_y(E_TO(edge(e)));
                d = sqrt(line_dist2(p, a->x, a->y, &t)) * sc;
                if (d < bs) { bs = (float)d; be = e; bf = from; }
            }
            if (be == 0xFFFFFFFF || bs > 30) continue;
            pen_add(be, (float)a->seconds, a->closed);
            b = E_TO(edge(be));
            for (e = node_first(b); e < node_first(b + 1); e++) if (E_TO(edge(e)) == bf) pen_add(e, (float)a->seconds, a->closed);
        }
    }
}

static float psc_of(uint32_t q)
{
    int k;
    for (k = 0; k < psc_n; k++) if (psc_q[k] == q) return psc_s[k];
    return 0;
}

/* shortcuts on the way just found that hide a closed road: remember them. 1 = search again */
static int psc_learn(uint32_t s, uint32_t d)
{
    uint32_t m = d;
    int more = 0, guard = 0;
    if (!pen_n) return 0;
    while (m != s && guard++ < 200000) {
        uint32_t f = st_from_of(m);
        if (f == 0xFFFFFFFF) return 0;
        if (f & SHORTCUT) {
            uint32_t q = f & ~SHORTCUT, chain = H.off_short + at32(SC_EDGE(q) + 12), cn = at32(chain), j;
            float sum = 0;
            uint32_t hit = 0;
            if (!cn) return 0;
            for (j = 1; j <= cn; j++) { float p = pen_of(at32(chain + 4 * j), 1); if (p > 0 && !hit) hit = at32(chain + 4 * j); sum += p; }
            if (sum > 0 && psc_of(q) == 0 && psc_n < PSC_MAX) { 
                psc_q[psc_n] = q; psc_s[psc_n++] = sum; more = 1;
                if (open_n < OPEN_MAX) { uint32_t at = E_TO(edge(hit)); open_xy[2 * open_n] = node_x(at); open_xy[2 * open_n + 1] = node_y(at); open_n++; }
            }
            m = edge_owner(at32(chain + 4));
        } else m = edge_owner(f);
    }
    return more;
}

/* worker thread: computes a route into W, nothing the window thread looks at changes. course =
 * direction of travel in degrees, or < 0 when the car stands. Then the window thread calls
 * route_adopt(). 0 = ok. */
static int route_search(double from_x, double from_y, float course, double dest_x, double dest_y, const char *name);
int route_compute(double from_x, double from_y, float course, double dest_x, double dest_y, const char *name)
{
    int rc;
    unsigned fails;
    double dx = dest_x - from_x, dy = dest_y - from_y;
    pr_local = pr_remote = pr_fallback = 0;
    pr_km = (float)(sqrt(dx * dx + dy * dy) * merc_scale(from_y) / 1000);
    pr_start = map_now_ms();
    pr_running = 1;
    fails = page_fails;
    rc = route_search(from_x, from_y, course, dest_x, dest_y, name);
    if (page_fails != fails && !rd_abort) {              /* a hole in the map on the way: do not trust it */
        plat_log("route: parts of the map were not readable, searching again");
        rc = route_search(from_x, from_y, course, dest_x, dest_y, name);
    }
    pr_running = 0;
    return rc;
}
static int route_search(double from_x, double from_y, float course, double dest_x, double dest_y, const char *name)
{
    uint32_t s, d, first = 0xFFFFFFFF, first_node = 0;
    int found = 0, k, c;
    rd_ready = 0;
    rv_ok = 0;                                          /* W is written: the old route is gone */
    if (!map_loaded()) return -1;
    free(ro_old); ro_old = NULL; ro_old_n = 0;
    if ((ro_opts & ROUTE_ALT) && R->count > 1) {         /* R is only read: it changes on the window thread after us */
        ro_old = (uint32_t *)malloc((R->count - 1) * sizeof *ro_old);
        if (ro_old) {
            memcpy(ro_old, R->edges, (R->count - 1) * sizeof *ro_old);
            ro_old_n = R->count - 1;
            qsort(ro_old, ro_old_n, sizeof *ro_old, u32_cmp);
        }
    }
    W->dest_x = dest_x; W->dest_y = dest_y;
    snprintf(W->dest_name, sizeof W->dest_name, "%s", name ? name : "");
    if (course >= 0) first = nearest_edge(from_x, from_y, course, &first_node);
    s = first != 0xFFFFFFFF ? E_TO(edge(first)) : nearest_node(from_x, from_y);
    d = nearest_node(dest_x, dest_y);
    turn_back = first != 0xFFFFFFFF ? first_node : 0xFFFFFFFF;
    if (s == 0xFFFFFFFF || d == 0xFFFFFFFF) return -2;
    if (!st_key && st_alloc(1u << 17) != 0) return -3;
    pen_build();
#ifndef NO_LEVELS
    for (k = 0; k < 8; k++) {
        found = astar(s, d, from_x, from_y, dest_x, dest_y, 1);
        if (!found || rd_abort || !psc_learn(s, d)) break;
    }
#endif
    if (!found && !st_full && !rd_abort) found = astar(s, d, from_x, from_y, dest_x, dest_y, 0);
    if (rd_abort) return -7;
    if (!found) return -4;

    {
        int count = 1;
        uint32_t m = d, *path = NULL, npath = 0, cap = 0;
        /* the full edges from d back to s; a shortcut stands for its chain of full edges */
        while (m != s) {
            uint32_t f = st_from_of(m);
            if (f == 0xFFFFFFFF) break;
            if (f & SHORTCUT) {
                const uint8_t *se = at(SC_EDGE(f & ~SHORTCUT), 16);
                uint32_t chain = H.off_short + rd32(se + 12), cn = at32(chain), j;
                for (j = cn; j > 0; j--) {
                    if (npath == cap) { cap = cap ? cap * 2 : 1024; path = realloc(path, cap * sizeof *path); if (!path) break; }
                    path[npath++] = at32(chain + 4 * j);
                }
                if (!path || !cn) break;
                m = edge_owner(at32(chain + 4));
            } else {
                if (npath == cap) { cap = cap ? cap * 2 : 1024; path = realloc(path, cap * sizeof *path); if (!path) break; }
                path[npath++] = f;
                m = edge_owner(f);
            }
        }
        if (m != s || (!path && s != d)) {
            free(path); return -5;
        }
        count = (int)npath + 1 + (first != 0xFFFFFFFF);
        if (count < 2) { free(path); return -6; }        /* start = destination */
        if (rd_alloc(W, count) != 0) { free(path); return -3; }
        if (first == 0xFFFFFFFF) first_node = s;
        rnodes[0] = first_node;
        rpts[0] = node_x(first_node); rpts[1] = node_y(first_node);
        for (k = 1; k < count; k++) {
            uint32_t ed = k > (int)npath ? first : path[npath - k];
            if (first != 0xFFFFFFFF) ed = k == 1 ? first : path[npath - (k - 1)];
            redges[k - 1] = ed;
            m = E_TO(edge(ed));
            rnodes[k] = m;
            rpts[2 * k] = node_x(m); rpts[2 * k + 1] = node_y(m);
        }
        free(path);
        if (st_cap > (1u << 19)) { st_free(); }   /* a long search grew the table: give the memory back */
        redges[count - 1] = redges[count - 2];
        rdist[0] = 0;
        for (c = 0; c < RC_N; c++) W->time[c][0] = 0;
        for (k = 0; k < count; k++) { W->ipts[2 * k] = (int32_t)rpts[2 * k]; W->ipts[2 * k + 1] = (int32_t)rpts[2 * k + 1]; }
        for (k = 1; k < count; k++) {
            uint8_t eb[12];
            const uint8_t *p = eb;
            seg_t *g = &W->seg[k - 1];
            float v;
            int kind;
            double dx = rpts[2 * k] - rpts[2 * k - 2], dy = rpts[2 * k + 1] - rpts[2 * k - 1];
            float m_;
            memcpy(eb, edge(redges[k - 1]), 12);          /* other map reads follow */
            m_ = (float)(sqrt(dx * dx + dy * dy) * merc_scale(rpts[2 * k + 1]));
            rdist[k] = rdist[k - 1] + m_;
            v = eta_speed(p, &kind);
            for (c = 0; c < RC_N; c++) W->time[c][k] = W->time[c][k - 1];
            W->time[kind][k] += m_ / v + (pen_n ? pen_of(redges[k - 1], 0) : 0);
            g->name = info_field(p, I_NAME); g->ref = info_field(p, I_REF);
            g->cls = E_CLASS(p); g->flags = E_FLAGS(p); g->maxspeed = (uint8_t)edge_maxspeed(p); g->kind = (uint8_t)kind;
        }
    }
    build_manoeuvres();
    if (rd_abort) return -7;
    rd_ready = 1;
    return 0;
}

#undef rpts
#undef rnodes
#undef redges
#undef rdist
#undef rcount
#undef mans
#undef man_count

void route_abort(int on) { rd_abort = on; }               /* makes a running route_compute() give up */

/* window thread: the route the worker finished becomes the one we follow */
int route_adopt(void)
{
    rd_t *t = R;
    if (!rd_ready) return -1;
    rd_ready = 0;
    R = W; W = t;
    rv_ok = route.active && W->count > 1;               /* the one before stays in W until the next search */
    route.dest_x = R->dest_x; route.dest_y = R->dest_y;
    strcpy(route.dest_name, R->dest_name);
    route.active = 1; route.calculating = 0; route.failed = 0;
    route.arrived = 0; route.on_route = 1; route.off_route = 0;
    rpos = 0; off_count = 0; wrong_count = 0; man_next = 0;
    route_gen++;
    return 0;
}

/* the route before the last route_adopt(), back again ("Route behalten"). 0 = ok */
int route_revert(void)
{
    rd_t *t = R;
    if (!rv_ok || rd_ready) return -1;
    rv_ok = 0;
    R = W; W = t;
    route.dest_x = R->dest_x; route.dest_y = R->dest_y;
    strcpy(route.dest_name, R->dest_name);
    route.active = 1; route.arrived = 0; route.on_route = 1; route.off_route = 0;
    rpos = 0; off_count = 0; wrong_count = 0; man_next = 0;
    route_gen++;
    return 0;
}

static float eta_rush[RC_N] = { 1, 1, 1 };              /* rush hour now: per kind of road */
void route_rush_set(const int f[3]) { int k; for (k = 0; k < RC_N && k < 3; k++) eta_rush[k] = f[k] >= 800 && f[k] <= 2000 ? f[k] / 1000.0f : 1; }
/* a route computed but not adopted yet: seconds and metres in all (for "another way: +4 min") */
int route_pending(int *secs, int *metres)
{
    float t = 0;
    int k;
    if (!rd_ready || W->count < 2) return -1;
    for (k = 0; k < RC_N; k++) t += W->time[k][W->count - 1] * eta_f[k] * eta_rush[k];
    *secs = (int)(t * eta_today);
    *metres = (int)W->dist[W->count - 1];
    return 0;
}
void route_pending_drop(void) { rd_ready = 0; }
/* metres from a point to the pending route, if it is within near_m; else -1 (traffic on that way?) */
int route_pending_near(double x, double y, int near_m)
{
    int k;
    double sc, best = 1e30;
    if (!rd_ready || W->count < 2) return -1;
    sc = merc_scale(y);
    for (k = 0; k + 1 < W->count; k++) {
        const double *q = W->pts + 2 * k;
        double ex = q[2] - q[0], ey = q[3] - q[1], l2 = ex * ex + ey * ey, t = l2 > 0 ? ((x - q[0]) * ex + (y - q[1]) * ey) / l2 : 0, dx, dy;
        if (t < 0) t = 0; else if (t > 1) t = 1;
        dx = q[0] + t * ex - x; dy = q[1] + t * ey - y;
        if (dx * dx + dy * dy < best) best = dx * dx + dy * dy;
    }
    best = sqrt(best) * sc;
    return best <= near_m ? (int)best : -1;
}

/* both at once (tests, preview) */
int route_to(double from_x, double from_y, double dest_x, double dest_y, const char *name)
{
    int rc = route_compute(from_x, from_y, -1, dest_x, dest_y, name);
    route.calculating = 0;
    if (rc) { route.failed = 1; route.active = 0; return rc; }
    route_adopt();
    route_update(from_x, from_y, 0, -1, NULL);
    return 0;
}

void route_clear(void)
{
    route.active = 0;
    route.arrived = 0;
    route.off_route = 0;
    route_gen++;
}

/* ---- arrival time: expected seconds per kind of road times how long this driver really needs
 * there (learned, slow), times how today goes (fast, mostly for the next quarter of an hour) */
static float eta_f[RC_N] = { 1, 1, 1 }, eta_today = 1;
static float learn_real, learn_exp;
static int learn_kind = -1, learn_have;
static float learn_t[RC_N];
static unsigned learn_ms;
static int learn_still;                  /* ms standing */
static float here_t[RC_N];               /* expected seconds up to the car */

void route_factors_set(const int f[3])
{
    int k;
    for (k = 0; k < RC_N; k++) eta_f[k] = f[k] >= 600 && f[k] <= 1800 ? f[k] / 1000.0f : 1;
}
void route_factors_get(int f[3])
{
    int k;
    for (k = 0; k < RC_N; k++) f[k] = (int)(eta_f[k] * 1000 + 0.5f);
}

static void learn_flush(void)
{
    if (learn_kind >= 0 && learn_exp > 0) {
        float r = learn_real / learn_exp, f = eta_f[learn_kind], w = learn_exp / (learn_exp + 900), q, wq = learn_exp / (learn_exp + 240);
        if (r < 0.5f) r = 0.5f; else if (r > 4) r = 4;
        q = r / f;                                        /* against what we expected of this driver */
        eta_today += (q - eta_today) * wq;
        if (eta_today < 0.75f) eta_today = 0.75f; else if (eta_today > 1.7f) eta_today = 1.7f;
        f += ((r > 2.2f ? 2.2f : r) - f) * w;             /* one jam is not how the road usually is */
        eta_f[learn_kind] = f < 0.6f ? 0.6f : f > 1.8f ? 1.8f : f;
    }
    learn_real = learn_exp = 0;
}

void route_learn(unsigned now_ms)
{
    int k, kind;
    float exp_s = 0;
    unsigned dt = now_ms - learn_ms;
    if (!route.active || route.calculating || !route.on_route || route.arrived) { learn_have = 0; return; }
    kind = R->seg[rpos].kind;
    if (learn_have && dt > 0 && dt < 6000) {
        for (k = 0; k < RC_N; k++) exp_s += here_t[k] - learn_t[k];
        if (exp_s >= 0 && exp_s < 60) {                   /* not a jump on the route */
            if (exp_s < 0.02f * dt / 1000) learn_still += (int)dt; else learn_still = 0;
            if (learn_still < 180000) {                   /* longer than 3 minutes: a break, not traffic */
                if (kind != learn_kind) { if (learn_exp >= 10) learn_flush(); learn_kind = kind; }
                learn_real += dt / 1000.0f; learn_exp += exp_s;
                if (learn_exp >= 30) learn_flush();
            }
        }
    }
    for (k = 0; k < RC_N; k++) learn_t[k] = here_t[k];
    learn_ms = now_ms; learn_have = 1;
}

static int eta_left(void)
{
    float t = 0, near_t;
    int k;
    for (k = 0; k < RC_N; k++) t += (R->time[k][R->count - 1] - here_t[k]) * eta_f[k] * eta_rush[k];
    near_t = t < 900 ? t : 900;
    return (int)(near_t * eta_today + (t - near_t) * (1 + (eta_today - 1) * 0.3f));
}

/* squared distance (Mercator) from (x, y) to segment k of the route, *t = where on it (0..1) */
static double seg_dist2(int k, double x, double y, double *t_out)
{
    const double *p = R->pts + 2 * k;
    double ax = p[0], ay = p[1], ex = p[2] - ax, ey = p[3] - ay;
    double l2 = ex * ex + ey * ey, t = l2 > 0 ? ((x - ax) * ex + (y - ay) * ey) / l2 : 0, qx, qy;
    if (t < 0) t = 0; else if (t > 1) t = 1;
    qx = ax + t * ex - x; qy = ay + t * ey - y;
    *t_out = t;
    return qx * qx + qy * qy;
}

int route_ahead(double x, double y, int near_m)
{
    int k, best_k = -1, ix = (int)x, iy = (int)y, lim;
    double best, bt = 0, sc;
    const int32_t *p = R->ipts;
    if (!route.active || route.calculating || R->count < 2) return -1;
    sc = merc_scale(y);
    lim = (int)(near_m / sc) + 1;
    best = (double)lim * lim;
    for (k = rpos; k < R->count - 1; k++) {
        int ax = p[2 * k] - ix, ay = p[2 * k + 1] - iy, bx = p[2 * k + 2] - ix, by = p[2 * k + 3] - iy;
        double d, t;
        if ((ax > lim && bx > lim) || (ax < -lim && bx < -lim) || (ay > lim && by > lim) || (ay < -lim && by < -lim)) continue;
        d = seg_dist2(k, x, y, &t);
        if (d < best) { best = d; best_k = k; bt = t; }
    }
    if (best_k < 0) return -1;
    k = (int)(R->dist[best_k] + bt * (R->dist[best_k + 1] - R->dist[best_k]) - (R->dist[R->count - 1] - route.left_m));
    return k < 0 ? -1 : k;
}

/* the turn whose arrow lies on the map: the next one when it is near, or the one the car is in. -1 = none */
static int turn_shown(void)
{
    int k = man_next, t;
    if (!route.active || route.calculating || !route.on_route || R->count < 2 || k >= R->nman) return -1;
    if (k > 0 && R->mans[k - 1].end > rpos) k--;
    else if (route.next_m > (route.motorway ? 900 : 500)) return -1;
    t = R->mans[k].type;
    return t == MAN_NONE || t == MAN_STRAIGHT || t == MAN_ARRIVE ? -1 : k;
}

/* the route from `before` metres ahead of a turn to `after` metres behind it; returns the number of points */
static int turn_line(int turn, double before, double after, double *xy, int max)
{
    const man_t *m = &R->mans[turn];
    double a = R->dist[m->at] - before, b = R->dist[m->end] + after;
    int n = 0, k;
    if (a < 0) a = 0;
    if (b > R->dist[R->count - 1]) b = R->dist[R->count - 1];
    for (k = m->at; k > 0 && R->dist[k] > a; k--) { }
    for (; k < R->count - 1 && n < max - 1; k++) {
        double d0 = R->dist[k], d1 = R->dist[k + 1], l = d1 - d0, u;
        if (d1 < a || l <= 0) continue;
        if (!n) {
            u = a > d0 ? (a - d0) / l : 0;
            xy[0] = R->pts[2 * k] + u * (R->pts[2 * k + 2] - R->pts[2 * k]); xy[1] = R->pts[2 * k + 1] + u * (R->pts[2 * k + 3] - R->pts[2 * k + 1]); n = 1;
        }
        u = d1 > b ? (b - d0) / l : 1;
        xy[2 * n] = R->pts[2 * k] + u * (R->pts[2 * k + 2] - R->pts[2 * k]); xy[2 * n + 1] = R->pts[2 * k + 1] + u * (R->pts[2 * k + 3] - R->pts[2 * k + 1]); n++;
        if (d1 >= b) break;
    }
    return n;
}

int route_sample(int from_m, int step_m, double *xy, int max)
{
    double here, want;
    int k, n = 0;
    if (!route.active || route.calculating || R->count < 2) return 0;
    here = R->dist[R->count - 1] - route.left_m;
    want = here + from_m;
    for (k = rpos; k < R->count - 1 && n < max; k++)
        while (n < max && want <= R->dist[k + 1]) {
            double l = R->dist[k + 1] - R->dist[k], u = l > 0 ? (want - R->dist[k]) / l : 0;
            if (u < 0) u = 0;
            xy[2 * n] = R->pts[2 * k] + u * (R->pts[2 * k + 2] - R->pts[2 * k]);
            xy[2 * n + 1] = R->pts[2 * k + 1] + u * (R->pts[2 * k + 3] - R->pts[2 * k + 1]);
            n++; want += step_m;
        }
    if (n < max) { xy[2 * n] = R->pts[2 * R->count - 2]; xy[2 * n + 1] = R->pts[2 * R->count - 1]; n++; }
    return n;
}

#define OFF_M 40
int route_update(double x, double y, int kmh, float course, float *heading_out)
{
    double sc = merc_scale(y), best = 1e30, bt = 0;
    int k, best_k = rpos, lo, hi, old_type = route.next_type, old_m = route.next_m;
    float dir;
    if (!route.active || route.calculating || R->count < 2) return 0;
    lo = rpos - 3 < 0 ? 0 : rpos - 3;
    hi = rpos + 80 > R->count - 1 ? R->count - 1 : rpos + 80;
    for (k = lo; k < hi; k++) {
        double t, d = seg_dist2(k, x, y, &t);
        if (d < best) { best = d; best_k = k; bt = t; }
    }
    if (sqrt(best) * sc > OFF_M) {           /* further along (GPS back after a tunnel)? */
        int ix = (int)x, iy = (int)y, lim = (int)(OFF_M / sc) + 1;
        const int32_t *p = R->ipts;
        for (k = hi; k < R->count - 1; k++) {
            int ax = p[2 * k] - ix, ay = p[2 * k + 1] - iy, bx = p[2 * k + 2] - ix, by = p[2 * k + 3] - iy;
            double t, d;
            if ((ax > lim && bx > lim) || (ax < -lim && bx < -lim) || (ay > lim && by > lim) || (ay < -lim && by < -lim)) continue;
            d = seg_dist2(k, x, y, &t);
            if (d < best) { best = d; best_k = k; bt = t; }
        }
    }
    route.snap_x = R->pts[2 * best_k] + bt * (R->pts[2 * best_k + 2] - R->pts[2 * best_k]);
    route.snap_y = R->pts[2 * best_k + 1] + bt * (R->pts[2 * best_k + 3] - R->pts[2 * best_k + 1]);
    best = sqrt(best) * sc;
    route.on_route = best < OFF_M;
    dir = bearing(R->pts[2 * best_k], R->pts[2 * best_k + 1], R->pts[2 * best_k + 2], R->pts[2 * best_k + 3]);
    if (!route.on_route) off_count++;
    else { off_count = 0; route.off_route = 0; }
    /* on the line but driving against it: the way back was taken */
    if (route.on_route && course >= 0 && kmh > 15 && fabsf(turn_angle(dir, course)) > 130) wrong_count++;
    else wrong_count = 0;
    if (off_count >= 3 || wrong_count >= 5) route.off_route = 1;
    rpos = best_k;
    if (heading_out && ((route.on_route && !wrong_count) || course < 0)) *heading_out = dir;
    {
        double here = R->dist[best_k] + bt * (R->dist[best_k + 1] - R->dist[best_k]);
        const man_t *m;
        const seg_t *g = &R->seg[best_k];
        static uint32_t shown_name, shown_ref;
        static int shown_gen = -1;
        for (k = 0; k < RC_N; k++)
            here_t[k] = R->time[k][best_k] + (float)bt * (R->time[k][best_k + 1] - R->time[k][best_k]);
        while (man_next > 0 && R->mans[man_next - 1].at > best_k) man_next--;
        while (man_next < R->nman - 1 && R->mans[man_next].at <= best_k) man_next++;
        m = &R->mans[man_next];
        route.man_index = man_next;
        route.next_m = (int)(R->dist[m->at] - here);
        route.next_type = m->type;
        route.next_exit = m->exit;
        strcpy(route.next_street, m->street);
        strcpy(route.next_ref, m->ref);
        strcpy(route.exit_ref, m->exit_ref);
        strcpy(route.sign, m->sign);
        strcpy(route.sign_ref, m->sign_ref);
        route.lane_count = m->lane_count;
        memcpy(route.lane_turn, m->lane_turn, sizeof route.lane_turn);
        route.lane_use = m->lane_use;
        route.then_type = man_next + 1 < R->nman && R->dist[R->mans[man_next + 1].at] - R->dist[m->at] < 150 ?
                          R->mans[man_next + 1].type : MAN_NONE;
        route.left_m = (int)(R->dist[R->count - 1] - here);
        route.left_s = eta_left();
        if (shown_gen != route_gen || shown_name != g->name || shown_ref != g->ref) {
            copy_text(route.current_street, sizeof route.current_street, str(g->name));
            copy_text(route.current_ref, sizeof route.current_ref, str(g->ref));
            shown_gen = route_gen; shown_name = g->name; shown_ref = g->ref;
        }
        route.maxspeed = g->maxspeed;
        route.motorway = g->cls == 1 || g->cls == 2 || (g->cls == 8 && (g->flags & 2));
        if (route.left_m < 25 && route.on_route) route.arrived = 1;
        else {
            /* parking next to the destination: no more new routes there */
            double dx = x - route.dest_x, dy = y - route.dest_y, d = sqrt(dx * dx + dy * dy) * sc;
            if (d < 60 && route.left_m < 400 && !route.on_route) route.arrived = 1;
            else if (d > 150) route.arrived = 0;         /* driven on: guide back */
        }
    }
    return route.next_type != old_type || route.next_m / 10 != old_m / 10;
}

static float snap_course = -1;
void map_snap_course(float course) { snap_course = course; }
int map_snap_road(double x, double y, double max_m, double *sx, double *sy)
{
    uint32_t n, e;
    double best = 1e30, bx = x, by = y, sc;
    if (!map_loaded()) return 0;
    n = nearest_node(x, y);
    if (n == 0xFFFFFFFF) return 0;
    sc = merc_scale(y);
    /* every graph edge is a straight piece: the nearest point on the pieces around the nearest node */
    for (e = node_first(n); e < node_first(n + 1); e++) {
        uint32_t m = E_TO(edge(e));
        double ax = node_x(n), ay = node_y(n), ex = node_x(m) - ax, ey = node_y(m) - ay;
        double l2 = ex * ex + ey * ey, t = l2 > 0 ? ((x - ax) * ex + (y - ay) * ey) / l2 : 0, qx, qy, d;
        if (snap_course >= 0 && l2 > 0) {               /* driving across this road, not along it (either way) */
            float a = fabsf(turn_angle(bearing(ax, ay, ax + ex, ay + ey), snap_course));
            if (a > 50 && a < 130) continue;
        }
        if (t < 0) t = 0; else if (t > 1) t = 1;
        qx = ax + t * ex; qy = ay + t * ey;
        d = (qx - x) * (qx - x) + (qy - y) * (qy - y);
        if (d < best) { best = d; bx = qx; by = qy; }
    }
    if (sqrt(best) * sc > max_m) return 0;
    *sx = bx; *sy = by;
    return 1;
}

static int ci_contains(const char *hay, const char *needle)
{
    /* case-insensitive for ASCII; umlauts must match as typed (the keyboard has them) */
    size_t k, n = strlen(needle);
    for (; *hay; hay++) {
        for (k = 0; k < n; k++) {
            unsigned char a = (unsigned char)hay[k], b = (unsigned char)needle[k];
            if (!a) return 0;
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
        }
        if (k == n) return 1;
    }
    return 0;
}

static int ci_prefix(const char *name, const char *text)
{
    /* 1 if the name or one of its words begins with the text ("Weser" in "Weserdamm") */
    size_t n = strlen(text), k;
    const char *w = name;
    while (w) {
        for (k = 0; k < n; k++) {
            unsigned char a = (unsigned char)w[k], b = (unsigned char)text[k];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (!a || a != b) break;
        }
        if (k == n) return 1;
        w = strchr(w, ' ');
        if (w) w++;
    }
    return 0;
}

/* hit list: one entry per key (name + extra), nearest kept; full = the farthest is replaced */
static void hit_add(map_hit_t *hits, int *count, int max_hits, int rank, const char *name, const char *extra,
                    double x, double y, double near_x, double near_y, double sc)
{
    int k;
    float d = (float)(sqrt((x - near_x) * (x - near_x) + (y - near_y) * (y - near_y)) * sc);
    for (k = 0; k < *count; k++)
        if (!strcmp(hits[k].name, name) && !strcmp(hits[k].extra, extra)) {
            if (d < hits[k].dist_m) { hits[k].x = x; hits[k].y = y; hits[k].dist_m = d; }
            return;
        }
    if (*count < max_hits) k = (*count)++;
    else {
        int worst = 0;
        for (k = 1; k < *count; k++)
            if (hits[k].rank > hits[worst].rank || (hits[k].rank == hits[worst].rank && hits[k].dist_m > hits[worst].dist_m))
                worst = k;
        if (rank > hits[worst].rank || (rank == hits[worst].rank && d >= hits[worst].dist_m)) return;
        k = worst;
    }
    copy_text(hits[k].name, sizeof hits[k].name, name);
    copy_text(hits[k].extra, sizeof hits[k].extra, extra);
    hits[k].x = x; hits[k].y = y; hits[k].dist_m = d; hits[k].rank = rank;
}

static int ci_equal(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        unsigned char x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return !*a && !*b;
}

/* ---- search index (format 4): {u32 string, u16 word offset, u16 0} sorted by the folded word */
static unsigned fold_c(const unsigned char *s, size_t k)
{
    unsigned c = s[k];
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (k > 0 && s[k - 1] == 0xC3 && c >= 0x80 && c <= 0x9E && c != 0x97) return c + 0x20;
    return c;
}
/* <0, 0 (the word starts with the prefix), >0 */
static int word_vs_prefix(uint32_t w, const char *prefix)
{
    const uint8_t *e = at(H.off_words + 8 * w, 8);
    const unsigned char *t = (const unsigned char *)str(rd32(e)) + rd16(e + 4), *q = (const unsigned char *)prefix;
    size_t k;
    for (k = 0; q[k]; k++) {
        unsigned a = fold_c(t, k), b = fold_c(q, k);
        if (a != b) return (int)a - (int)b;
    }
    return 0;
}
/* marks bit `bit` for every string with a word starting with the prefix; up to `limit` of them.
 * Returns how many were marked; the string ids go to list (if given). */
static uint32_t index_mark(const char *prefix, uint8_t *mask, int bit, uint32_t limit, uint32_t *list, uint32_t list_max, uint32_t *list_n)
{
    uint32_t lo = 0, hi = H.word_count, n = 0;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (word_vs_prefix(mid, prefix) < 0) lo = mid + 1; else hi = mid; }
    for (; lo < H.word_count && n < limit && word_vs_prefix(lo, prefix) == 0; lo++, n++) {
        uint32_t sid = at32(H.off_words + 8 * lo);
        if (sid >= H.name_count) continue;
        if (list && !(mask[sid] & (1 << bit)) && *list_n < list_max) list[(*list_n)++] = sid;
        mask[sid] |= (uint8_t)(1 << bit);
    }
    return n;
}

static void hit_add(map_hit_t *hits, int *count, int max_hits, int rank, const char *name, const char *extra,
                    double x, double y, double near_x, double near_y, double sc);
static int ci_equal(const char *a, const char *b);
static int ci_prefix(const char *name, const char *text);

static void sort_hits(map_hit_t *hits, int count)
{
    int k;
    for (k = 1; k < count; k++) {            /* rank, then nearest first */
        map_hit_t h = hits[k];
        int j = k - 1;
        while (j >= 0 && (hits[j].rank > h.rank || (hits[j].rank == h.rank && hits[j].dist_m > h.dist_m))) {
            hits[j + 1] = hits[j]; j--;
        }
        hits[j + 1] = h;
    }
}

/* a house number the map does not have: between its neighbours on the same side, else the nearest number */
static void house_fallback(uint32_t alt, const char *house, map_hit_t *hits, int *countp, int max_hits,
                           double near_x, double near_y, double sc)
{
    int want = atoi(house), count = *countp;
    uint32_t i;

            const uint8_t *r = at(H.off_addr + 20 * alt, 20);
            char name[64], extra[96], place[64];
            uint32_t st0 = rd32(r), pl0 = rd32(r + 8), lo = 0, hi = H.addr_count, below = 0xFFFFFFFF, above = 0xFFFFFFFF;
            int nb = -1, na = 1 << 30;
            copy_text(place, sizeof place, str(pl0));
            /* the neighbours on the same side of the street (same parity) below and above: the house lies between */
            while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (at32(H.off_addr + 20 * mid) < st0) lo = mid + 1; else hi = mid; }
            for (i = lo; i < H.addr_count && at32(H.off_addr + 20 * i) == st0; i++) {
                const uint8_t *q = at(H.off_addr + 20 * i, 20);
                int n;
                if (rd32(q + 8) != pl0 && strcmp(str(rd32(q + 8)), str(pl0))) continue;
                n = atoi(str(rd32(q + 4)));
                if (n <= 0 || (n & 1) != (want & 1)) continue;
                if (n < want && n > nb) { nb = n; below = i; }
                if (n > want && n < na) { na = n; above = i; }
            }
            if (want > 0 && below != 0xFFFFFFFF && above != 0xFFFFFFFF && na - nb <= 40) {
                const uint8_t *a = at(H.off_addr + 20 * below, 20), *b = at(H.off_addr + 20 * above, 20);
                double t = (double)(want - nb) / (na - nb);
                double x = (int32_t)rd32(a + 12) + t * ((int32_t)rd32(b + 12) - (int32_t)rd32(a + 12));
                double y = (int32_t)rd32(a + 16) + t * ((int32_t)rd32(b + 16) - (int32_t)rd32(a + 16));
                snprintf(name, sizeof name, "%s %s", str(st0), house);
                snprintf(extra, sizeof extra, "%s \xC2\xB7 Nr. %s gesch\xC3\xA4tzt (zwischen %d und %d)", place, house, nb, na);
                hit_add(hits, &count, max_hits, 1, name, extra, x, y, near_x, near_y, sc);
            } else {
                snprintf(name, sizeof name, "%s %s", str(st0), str(rd32(r + 4)));
                snprintf(extra, sizeof extra, "%s \xC2\xB7 Nr. %s fehlt in der Karte", place, house);
                hit_add(hits, &count, max_hits, 2, name, extra, (int32_t)rd32(r + 12), (int32_t)rd32(r + 16), near_x, near_y, sc);
            }
    *countp = count;
}

/* "17-19" holds 17, 18 and 19 */
static int in_range(const char *hn, int want)
{
    const char *dash = strchr(hn, '-');
    int a = atoi(hn), b = dash ? atoi(dash + 1) : 0;
    return dash && want > 0 && a > 0 && b >= a && b - a <= 20 && want >= a && want <= b;
}

static int search_with_index(char tok[][48], int nt, const char *house, const uint32_t *cand, uint32_t cand_n,
                             const uint8_t *mask, double near_x, double near_y, map_hit_t *hits, int max_hits)
{
    uint32_t all = (1u << nt) - 1, i, c;
    int count = 0;
    double sc = merc_scale(near_y);
    /* towns: every word in the name */
    for (i = 0; !house[0] && i < H.place_count; i++) {
        const uint8_t *r = at(H.off_places + 4 + 16 * i, 16);
        uint32_t nm = rd32(r), kind = rd32(r + 12);
        static const char *const kinds[6] = { "", "Stadt", "Stadt", "Ort", "Stadtteil", "Ortsteil" };
        if (nm < H.name_count && mask[nm] == all) {
            char t[64];
            copy_text(t, sizeof t, str(nm));
            hit_add(hits, &count, max_hits, -1 + !ci_equal(t, tok[0]) + (nt > 1), t, kinds[kind < 6 ? kind : 0],
                    (int32_t)rd32(r + 4), (int32_t)rd32(r + 8), near_x, near_y, sc);
        }
    }
    /* addresses of the candidate streets; a missing house number: the nearest one on that street */
    {
        uint32_t alt = 0xFFFFFFFF;
        int want = atoi(house), alt_diff = 1 << 30;
        for (c = 0; c < cand_n; c++) {
            uint32_t sid_k = cand[c], lo = 0, hi = H.addr_count;
            while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (at32(H.off_addr + 20 * mid) < sid_k) lo = mid + 1; else hi = mid; }
            for (i = lo; i < H.addr_count && at32(H.off_addr + 20 * i) == sid_k; i++) {
                const uint8_t *r = at(H.off_addr + 20 * i, 20);
                uint32_t st = rd32(r), hn = rd32(r + 4), pl = rd32(r + 8);
                int32_t ax = (int32_t)rd32(r + 12), ay = (int32_t)rd32(r + 16);
                char name[64], place[64];
                if (((mask[st] | (pl < H.name_count ? mask[pl] : 0)) & all) != all) continue;
                if (house[0] && !ci_equal(str(hn), house) && !in_range(str(hn), want)) {
                    int d = atoi(str(hn)) - want;
                    if (d < 0) d = -d;
                    if (d < alt_diff) { alt_diff = d; alt = i; }
                    continue;
                }
                copy_text(place, sizeof place, str(pl));
                if (house[0]) snprintf(name, sizeof name, "%s %s", str(st), str(hn));
                else copy_text(name, sizeof name, str(st));
                hit_add(hits, &count, max_hits, house[0] ? 1 : 1 + !ci_prefix(name, tok[0]), name, place, ax, ay, near_x, near_y, sc);
            }
        }
        if (house[0] && !count && alt != 0xFFFFFFFF) house_fallback(alt, house, hits, &count, max_hits, near_x, near_y, sc);
    }
    /* streets without addresses: the street points, with the nearest town (only the street words) */
    if (!house[0]) {
        for (c = 0; c < cand_n; c++) {
            uint32_t sid_k = cand[c], lo = 0, hi = H.street_count;
            if (mask[sid_k] != all) continue;
            while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (at32(H.off_streets + 16 * mid) < sid_k) lo = mid + 1; else hi = mid; }
            for (i = lo; i < H.street_count && at32(H.off_streets + 16 * i) == sid_k; i++) {
                const uint8_t *r = at(H.off_streets + 16 * i, 16);
                char name[64], town[64];
                int32_t sx = (int32_t)rd32(r + 4), sy = (int32_t)rd32(r + 8), j, dup = 0;
                copy_text(name, sizeof name, str(sid_k));
                for (j = 0; j < count && !dup; j++)      /* already there from its addresses */
                    dup = !strcmp(hits[j].name, name) &&
                          ((hits[j].x - sx) * (hits[j].x - sx) + (hits[j].y - sy) * (hits[j].y - sy)) * sc * sc < 3000.0 * 3000.0;
                if (dup) continue;
                copy_text(town, sizeof town, str(rd32(r + 12)));
                hit_add(hits, &count, max_hits, 3, name, town, (int32_t)rd32(r + 4), (int32_t)rd32(r + 8), near_x, near_y, sc);
            }
        }
    }
    sort_hits(hits, count);
    return count;
}

#define MAX_TOKENS 8
static int map_search_once(const char *text, double near_x, double near_y, map_hit_t *hits, int max_hits);

/* the way people type: "ae" for ä, "ss" for ß, "str." for straße. Returns 1 if anything was changed. */
static int spell_variant(const char *in, char *out, int size)
{
    static const char *const from[] = { "strasse", "str.", "str ", "Str.", "Str ", "ae", "oe", "ue", "Ae", "Oe", "Ue", "ss" };
    static const char *const to[]   = { "stra\xC3\x9F" "e", "stra\xC3\x9F" "e", "stra\xC3\x9F" "e ", "Stra\xC3\x9F" "e", "Stra\xC3\x9F" "e ",
                                        "\xC3\xA4", "\xC3\xB6", "\xC3\xBC", "\xC3\x84", "\xC3\x96", "\xC3\x9C", "\xC3\x9F" };
    int n = 0, changed = 0, k;
    while (*in && n < size - 4) {
        for (k = 0; k < (int)(sizeof from / sizeof from[0]); k++) {
            size_t l = strlen(from[k]);
            /* "ue" after a vowel or a q ("Queich", "Steuer") stays */
            if (!strncmp(in, from[k], l) && !(l == 2 && (k == 7 || k == 10) && n > 0 && strchr("aeiouqAEIOUQ", out[n - 1]))) {
                size_t m = strlen(to[k]);
                if (n + (int)m >= size - 1) break;
                memcpy(out + n, to[k], m); n += (int)m; in += l; changed = 1;
                break;
            }
        }
        if (k == (int)(sizeof from / sizeof from[0])) out[n++] = *in++;
        else if (n >= size - 4) break;
    }
    out[n] = 0;
    return changed;
}

/* a typo: every word longer than 5 letters is cut to its first two thirds (the index matches word beginnings) */
static int shorten_words(const char *in, char *out, int size)
{
    int n = 0, changed = 0;
    while (*in && n < size - 1) {
        const char *w = in;
        int l = 0, keep, j;
        while (w[l] && w[l] != ' ' && w[l] != ',') l++;
        keep = l;
        if (l > 5 && !(w[0] >= '0' && w[0] <= '9')) { keep = l * 2 / 3; if (keep < 4) keep = 4; changed = 1; }
        while (keep > 0 && ((unsigned char)w[keep] & 0xC0) == 0x80) keep--;        /* not inside a UTF-8 letter */
        for (j = 0; j < keep && n < size - 1; j++) out[n++] = w[j];
        in = w + l;
        while ((*in == ' ' || *in == ',') && n < size - 1) out[n++] = *in++;
    }
    out[n] = 0;
    return changed;
}

int map_search(const char *text, double near_x, double near_y, map_hit_t *hits, int max_hits)
{
    char v[160], w[160];
    int n = map_search_once(text, near_x, near_y, hits, max_hits), k;
    if (n > 0 || !text[0]) return n;
    if (spell_variant(text, v, sizeof v) && (n = map_search_once(v, near_x, near_y, hits, max_hits)) > 0) return n;
    if (!spell_variant(text, v, sizeof v)) copy_text(v, sizeof v, text);
    for (k = 0; k < 2 && shorten_words(v, w, sizeof w); k++) {             /* two thirds, then four ninths */
        if ((n = map_search_once(w, near_x, near_y, hits, max_hits)) > 0) {
            int j;
            for (j = 0; j < n; j++) hits[j].rank += 4;                        /* only similar: after exact ones */
            return n;
        }
        copy_text(v, sizeof v, w);
    }
    return 0;
}

static int map_search_once(const char *text, double near_x, double near_y, map_hit_t *hits, int max_hits)
{
    /* the text is split into words: a short number (with a letter) is the house number, every other
     * word must appear in the street name or in "postcode town"; the street must hold the first word.
     * Results: towns, addresses / streets with their town, streets without addresses (from the roads). */
    char tok[MAX_TOKENS][48], house[12] = "";
    int nt = 0, count = 0, k;
    uint32_t i, all;
    static uint8_t *mask;                /* string id -> bit t: contains word t */
    static uint8_t *ismatch;             /* string id -> 1: equals the house number */
    static uint32_t mask_n;
    double sc = merc_scale(near_y);
    const char *p = text;
    if (!map_loaded() || !text[0]) return 0;
    while (*p && nt < MAX_TOKENS) {
        size_t n = 0;
        while (*p == ' ' || *p == ',') p++;
        while (*p && *p != ' ' && *p != ',' && n < sizeof tok[0] - 1) tok[nt][n++] = *p++;
        tok[nt][n] = 0;
        if (!n) break;
        if (!house[0] && tok[nt][0] >= '0' && tok[nt][0] <= '9' && n <= 4 && nt > 0) { copy_text(house, sizeof house, tok[nt]); continue; }
        nt++;
    }
    if (!nt) return 0;
    all = (1u << nt) - 1;
    if (mask_n < H.name_count) {
        free(mask); free(ismatch);
        mask = malloc(H.name_count); ismatch = malloc(H.name_count);
        mask_n = mask && ismatch ? H.name_count : 0;
    }
    if (!mask_n) return 0;
    if (H.word_count) {                  /* format 4: the index, not every string */
        static uint32_t *cand;           /* strings with the first word: the street candidates */
        uint32_t cand_n = 0;
        if (!cand) cand = malloc(4096 * sizeof *cand);
        if (!cand) return 0;
        memset(mask, 0, H.name_count);
        for (k = 0; k < nt; k++) index_mark(tok[k], mask, k, 200000, k == 0 ? cand : NULL, 4096, &cand_n);
        return search_with_index(tok, nt, house, cand, cand_n, mask, near_x, near_y, hits, max_hits);
    }
    for (i = 0; i < H.name_count; i++) {
        const char *s = str(i);
        uint8_t m = 0;
        for (k = 0; k < nt; k++) if (ci_contains(s, tok[k])) m |= (uint8_t)(1 << k);
        mask[i] = m;
        ismatch[i] = house[0] && ci_equal(s, house);
    }
    /* towns: every word in the name */
    for (i = 0; !house[0] && i < H.place_count; i++) {
        const uint8_t *r = at(H.off_places + 4 + 16 * i, 16);
        uint32_t nm = rd32(r), kind = rd32(r + 12);
        static const char *const kinds[6] = { "", "Stadt", "Stadt", "Ort", "Stadtteil", "Ortsteil" };
        if (nm < H.name_count && mask[nm] == all)
            hit_add(hits, &count, max_hits, ci_equal(str(nm), text) ? -1 : 0, str(nm), kinds[kind < 6 ? kind : 0],
                    (int32_t)rd32(r + 4), (int32_t)rd32(r + 8), near_x, near_y, sc);
    }
    /* addresses; a house number missing from the map: the nearest number on that street instead */
    {
    uint32_t alt = 0xFFFFFFFF;
    int want = atoi(house), alt_diff = 1 << 30;
    /* the table is sorted by street: jump to each matching street's rows (binary search),
     * instead of reading all of it - on the unit the file comes from slow flash */
    {
    uint32_t sid_k;
    for (sid_k = 0; sid_k < H.name_count; sid_k++) {
    uint32_t lo = 0, hi = H.addr_count;
    if (!(mask[sid_k] & 1)) continue;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (at32(H.off_addr + 20 * mid) < sid_k) lo = mid + 1; else hi = mid; }
    for (i = lo; i < H.addr_count && at32(H.off_addr + 20 * i) == sid_k; i++) {
        const uint8_t *r = at(H.off_addr + 20 * i, 20);
        uint32_t st = rd32(r), hn = rd32(r + 4), pl = rd32(r + 8);
        char name[64];
        if (((mask[st] | (pl < H.name_count ? mask[pl] : 0)) & all) != all) continue;
        if (house[0] && !(hn < H.name_count && (ismatch[hn] || in_range(str(hn), want)))) {
            int d = hn < H.name_count ? atoi(str(hn)) - want : 1 << 20;
            if (d < 0) d = -d;
            if (d < alt_diff) { alt_diff = d; alt = i; }
            continue;
        }
        if (house[0]) { snprintf(name, sizeof name, "%s %s", str(st), str(hn)); }
        else copy_text(name, sizeof name, str(st));
        hit_add(hits, &count, max_hits, house[0] ? 1 : 1 + !ci_prefix(str(st), tok[0]), name, str(pl),
                (int32_t)rd32(r + 12), (int32_t)rd32(r + 16), near_x, near_y, sc);
    }
    }
    }
    if (house[0] && !count && alt != 0xFFFFFFFF) house_fallback(alt, house, hits, &count, max_hits, near_x, near_y, sc);
    }
    /* streets without addresses: the road network, whole text in the name */
    if (!house[0] && count == 0) {
        uint32_t e, n = 0;
        for (e = 0; e < H.edge_count; e++) {
            const uint8_t *q = edge(e);
            uint32_t inf = E_INFO(q), s;
            double x, y;
            int seen = 0;
            while (n + 1 < H.node_count && node_first(n + 1) <= e) n++;
            if (inf >= H.info_count || E_CLASS(q) == 7) continue;
            s = at32(H.off_infos + 28 * inf);
            if (s >= H.name_count || mask[s] != all || !str(s)[0]) continue;
            for (k = 0; k < count && !seen; k++) seen = !strcmp(hits[k].name, str(s)) && hits[k].extra[0];
            if (seen) continue;
            x = (node_x(n) + node_x(E_TO(q))) / 2.0; y = (node_y(n) + node_y(E_TO(q))) / 2.0;
            hit_add(hits, &count, max_hits, 3, str(s), "", x, y, near_x, near_y, sc);
        }
    }
    for (k = 1; k < count; k++) {            /* rank, then nearest first */
        map_hit_t h = hits[k];
        int j = k - 1;
        while (j >= 0 && (hits[j].rank > h.rank || (hits[j].rank == h.rank && hits[j].dist_m > h.dist_m))) {
            hits[j + 1] = hits[j]; j--;
        }
        hits[j + 1] = h;
    }
    return count;
}

int map_maxspeed_near(double x, double y)
{
    uint32_t n;
    if (!map_loaded()) return 0;
    n = nearest_node(x, y);
    if (n == 0xFFFFFFFF) return 0;
    return edge_maxspeed(edge(node_first(n)));
}
