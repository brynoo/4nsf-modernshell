/* build_nav - ModernShell's map builder for big areas (all of Germany), in C.
 *
 *   osmium export -f geojsonseq -a type,id ... | build_nav out.msm [work-dir]
 *
 * Reads any number of osmium GeoJSON-sequence exports on stdin (one Geofabrik region after the
 * other); features that two regions share (ways over a border) are kept once, by OSM type + id.
 * Writes the same file layout as build_nav.py (see there), format 4:
 *   - edge: u32 to, u16 metres, u8 class, u8 flags, u32 info24 | maxspeed << 24 (the way's speed
 *     in the edge's direction, so the route search never has to read the way-info table)
 *   - header @96: u32 off_short, u32 short_node_count, u32 short_edge_count
 *     shortcut graph: the network of classes 1-4 and their links, each chain between two
 *     branch points folded into one shortcut. Long routes run on it far from start and goal.
 *       u32 node[short_node_count]                full-graph node ids, ascending
 *       u32 first[short_node_count + 1]           into the shortcut edges
 *       short_edge_count x {u32 to (full id), u32 cost (deciseconds), u32 metres, u32 chain}
 *       u32 chain_len[...]: at chain: u32 count, then count x u32 full edge ids
 *   header is 128 bytes in format 4.
 * Memory: the draw data is written to a work file as it is read; the road graph is held in
 * arrays (about 60 bytes per road point). All of Germany needs about 3-4 GB.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R_EARTH 6378137.0
#define TILE    1000
#define MARGIN  30
#define HEADER  128

static void die(const char *m) { fprintf(stderr, "build_nav: %s\n", m); exit(1); }
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("out of memory"); return p; }
static void *xrealloc(void *p, size_t n) { p = realloc(p, n ? n : 1); if (!p) die("out of memory"); return p; }

/* ---------------------------------------------------------------- growable arrays */
#define VEC(T) struct { T *v; size_t n, cap; }
#define PUSH(a, x) do { if ((a).n == (a).cap) { (a).cap = (a).cap ? (a).cap * 2 : 1024; \
    (a).v = xrealloc((a).v, (a).cap * sizeof *(a).v); } (a).v[(a).n++] = (x); } while (0)

/* ---------------------------------------------------------------- strings (interned) */
static VEC(char *) names;
static uint32_t *shash; static size_t shash_cap;
static uint64_t fnv(const char *s, size_t n) { uint64_t h = 1469598103934665603ull; while (n--) { h ^= (uint8_t)*s++; h *= 1099511628211ull; } return h; }
static uint32_t sid_n(const char *s, size_t n)
{
    size_t k;
    if (!n) return 0;
    if (names.n * 2 >= shash_cap) {
        size_t nc = shash_cap ? shash_cap * 2 : 1 << 16, i;
        uint32_t *nh = xmalloc(nc * sizeof *nh);
        memset(nh, 0xFF, nc * sizeof *nh);
        for (i = 1; i < names.n; i++) {
            k = fnv(names.v[i], strlen(names.v[i])) & (nc - 1);
            while (nh[k] != 0xFFFFFFFF) k = (k + 1) & (nc - 1);
            nh[k] = (uint32_t)i;
        }
        free(shash); shash = nh; shash_cap = nc;
    }
    k = fnv(s, n) & (shash_cap - 1);
    while (shash[k] != 0xFFFFFFFF) {
        const char *t = names.v[shash[k]];
        if (!strncmp(t, s, n) && !t[n]) return shash[k];
        k = (k + 1) & (shash_cap - 1);
    }
    {
        char *c = xmalloc(n + 1);
        memcpy(c, s, n); c[n] = 0;
        shash[k] = (uint32_t)names.n;
        PUSH(names, c);
        return shash[k];
    }
}
static uint32_t sid(const char *s) { return sid_n(s, s ? strlen(s) : 0); }

/* ---------------------------------------------------------------- seen OSM objects (dedupe) */
static uint64_t *seen; static size_t seen_n, seen_cap;
static int seen_before(uint64_t key)                    /* key = type << 60 | id; 0 never used */
{
    size_t k;
    if (seen_n * 4 >= seen_cap * 3) {                   /* 3/4 full: grow (all of Germany: ~40M objects) */
        size_t nc = seen_cap ? seen_cap * 2 : 1 << 20, i;
        uint64_t *ns = calloc(nc, sizeof *ns);
        if (!ns) die("out of memory");
        for (i = 0; i < seen_cap; i++) if (seen[i]) {
            k = (seen[i] * 0x9E3779B97F4A7C15ull) >> 20 & (nc - 1);
            while (ns[k]) k = (k + 1) & (nc - 1);
            ns[k] = seen[i];
        }
        free(seen); seen = ns; seen_cap = nc;
    }
    k = (key * 0x9E3779B97F4A7C15ull) >> 20 & (seen_cap - 1);
    while (seen[k]) { if (seen[k] == key) return 1; k = (k + 1) & (seen_cap - 1); }
    seen[k] = key; seen_n++;
    return 0;
}

/* ---------------------------------------------------------------- tiny JSON reader
 * Only what osmium writes: one object per line; properties are strings or numbers. */
typedef struct { const char *k; size_t kl; const char *v; size_t vl; int str; } prop_t;
static prop_t props[256]; static int nprops;
static char unesc_buf[1 << 16]; static size_t unesc_n;
static double *coords; static size_t ncoords, coords_cap;          /* flat lon, lat */
static int *ring_len; static size_t nrings, rings_cap;              /* points per ring / line */
static int *poly_rings; static size_t npolys, polys_cap;            /* rings per polygon */
static char gtype[32];

static const char *ws(const char *p) { while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++; return p; }

/* a JSON string starting at the quote; returns past it, *out / *len the unescaped text */
static const char *jstr(const char *p, const char **out, size_t *len)
{
    const char *s = ++p;
    while (*p && *p != '"' && *p != '\\') p++;
    if (*p == '"') { *out = s; *len = (size_t)(p - s); return p + 1; }
    {   /* has escapes: copy */
        char *d = unesc_buf + unesc_n, *d0 = d;
        p = s;
        while (*p && *p != '"') {
            if (d - unesc_buf > (long)sizeof unesc_buf - 8) die("string buffer");
            if (*p == '\\') {
                p++;
                switch (*p) {
                case 'n': *d++ = ' '; break; case 't': *d++ = ' '; break; case 'r': break;
                case 'b': case 'f': break;
                case 'u': {
                    unsigned c = (unsigned)strtoul((char[5]){ p[1], p[2], p[3], p[4], 0 }, NULL, 16);
                    p += 4;
                    if (c >= 0xD800 && c < 0xDC00 && p[1] == '\\' && p[2] == 'u') {
                        unsigned lo = (unsigned)strtoul((char[5]){ p[3], p[4], p[5], p[6], 0 }, NULL, 16);
                        c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); p += 6;
                    }
                    if (c < 0x80) *d++ = (char)c;
                    else if (c < 0x800) { *d++ = (char)(0xC0 | c >> 6); *d++ = (char)(0x80 | (c & 63)); }
                    else if (c < 0x10000) { *d++ = (char)(0xE0 | c >> 12); *d++ = (char)(0x80 | (c >> 6 & 63)); *d++ = (char)(0x80 | (c & 63)); }
                    else { *d++ = (char)(0xF0 | c >> 18); *d++ = (char)(0x80 | (c >> 12 & 63)); *d++ = (char)(0x80 | (c >> 6 & 63)); *d++ = (char)(0x80 | (c & 63)); }
                    break;
                }
                default: *d++ = *p;
                }
                p++;
            } else *d++ = *p++;
        }
        *out = d0; *len = (size_t)(d - d0); unesc_n += *len + 1;
        return *p ? p + 1 : p;
    }
}

static const char *skip_value(const char *p)
{
    int depth = 0;
    p = ws(p);
    do {
        if (*p == '"') { const char *o; size_t l; p = jstr(p, &o, &l); continue; }
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
        else if (!*p) return p;
        p++;
        if (depth == 0) { while (*p && *p != ',' && *p != '}' && *p != ']') p++; }
    } while (depth > 0);
    return p;
}

static void push_coord(double lon, double lat)
{
    if (ncoords + 2 > coords_cap) { coords_cap = coords_cap ? coords_cap * 2 : 1 << 16; coords = xrealloc(coords, coords_cap * sizeof *coords); }
    coords[ncoords++] = lon; coords[ncoords++] = lat;
}
static void push_ring(int n) { if (nrings == rings_cap) { rings_cap = rings_cap ? rings_cap * 2 : 1024; ring_len = xrealloc(ring_len, rings_cap * sizeof *ring_len); } ring_len[nrings++] = n; }
static void push_poly(int n) { if (npolys == polys_cap) { polys_cap = polys_cap ? polys_cap * 2 : 1024; poly_rings = xrealloc(poly_rings, polys_cap * sizeof *poly_rings); } poly_rings[npolys++] = n; }

/* coordinates: depth 1 point, 2 line, 3 polygon, 4 multipolygon */
static const char *parse_coords(const char *p, int depth)
{
    p = ws(p);
    if (depth == 1) {
        char *e;
        double lon, lat;
        p = ws(p + 1); lon = strtod(p, &e); p = ws(e);
        if (*p == ',') p++;
        lat = strtod(ws(p), &e); p = ws(e);
        while (*p && *p != ']') p++;                       /* ignore a third value */
        push_coord(lon, lat);
        return *p ? p + 1 : p;
    }
    {
        size_t before_pts = ncoords, before_rings = nrings;
        p = ws(p + 1);
        while (*p && *p != ']') {
            p = parse_coords(p, depth - 1);
            p = ws(p);
            if (*p == ',') p = ws(p + 1);
        }
        if (depth == 2) push_ring((int)((ncoords - before_pts) / 2));
        if (depth == 3) push_poly((int)(nrings - before_rings));
        return *p ? p + 1 : p;
    }
}

static int parse_feature(const char *line)
{
    const char *p = ws(line);
    int depth_of_coords = 0;
    nprops = 0; unesc_n = 0; ncoords = nrings = npolys = 0; gtype[0] = 0;
    if (*p == 0x1e) p++;
    p = ws(p);
    if (*p != '{') return 0;
    p++;
    while (*p) {
        const char *k; size_t kl;
        p = ws(p);
        if (*p == '}') break;
        if (*p == ',') { p++; continue; }
        if (*p != '"') return 0;
        p = jstr(p, &k, &kl);
        p = ws(p); if (*p == ':') p++; p = ws(p);
        if (kl == 8 && !memcmp(k, "geometry", 8) && *p == '{') {
            p++;
            while (*p) {
                const char *gk; size_t gkl;
                p = ws(p);
                if (*p == '}') { p++; break; }
                if (*p == ',') { p++; continue; }
                p = jstr(p, &gk, &gkl);
                p = ws(p); if (*p == ':') p++; p = ws(p);
                if (gkl == 4 && !memcmp(gk, "type", 4)) {
                    const char *v; size_t vl;
                    p = jstr(p, &v, &vl);
                    if (vl >= sizeof gtype) vl = sizeof gtype - 1;
                    memcpy(gtype, v, vl); gtype[vl] = 0;
                } else if (gkl == 11 && !memcmp(gk, "coordinates", 11)) {
                    /* osmium writes "type" before "coordinates" */
                    depth_of_coords = !strcmp(gtype, "Point") ? 1 : !strcmp(gtype, "LineString") ? 2 :
                                      !strcmp(gtype, "Polygon") ? 3 : !strcmp(gtype, "MultiPolygon") ? 4 : 0;
                    if (!depth_of_coords) p = skip_value(p);
                    else {
                        p = parse_coords(p, depth_of_coords);
                        if (depth_of_coords == 1) push_ring(1);
                        if (depth_of_coords == 3) { /* one polygon */ }
                    }
                } else p = skip_value(p);
            }
        } else if (kl == 10 && !memcmp(k, "properties", 10) && *p == '{') {
            p++;
            while (*p) {
                prop_t pr;
                p = ws(p);
                if (*p == '}') { p++; break; }
                if (*p == ',') { p++; continue; }
                p = jstr(p, &pr.k, &pr.kl);
                p = ws(p); if (*p == ':') p++; p = ws(p);
                if (*p == '"') { p = jstr(p, &pr.v, &pr.vl); pr.str = 1; }
                else { const char *s = p; while (*p && *p != ',' && *p != '}') p++; pr.v = s; pr.vl = (size_t)(p - s); pr.str = 0; }
                if (nprops < 256) props[nprops++] = pr;
            }
        } else p = skip_value(p);
    }
    return depth_of_coords;
}

/* property value as a 0-terminated copy in a rotating buffer; "" if missing */
static const char *P(const char *key)
{
    static char buf[16][1024]; static int r;
    size_t kl = strlen(key);
    int k;
    for (k = 0; k < nprops; k++)
        if (props[k].kl == kl && !memcmp(props[k].k, key, kl)) {
            char *b = buf[r]; size_t n = props[k].vl < 1023 ? props[k].vl : 1023;
            r = (r + 1) & 15;
            memcpy(b, props[k].v, n); b[n] = 0;
            return b;
        }
    return "";
}
static int is(const char *key, const char *v) { return !strcmp(P(key), v); }

/* ---------------------------------------------------------------- projection, classes */
static void merc(double lon, double lat, int32_t *x, int32_t *y)
{
    if (lat > 85) lat = 85;
    if (lat < -85) lat = -85;
    *x = (int32_t)lround(R_EARTH * lon * M_PI / 180);
    *y = (int32_t)lround(R_EARTH * log(tan(M_PI / 4 + lat * M_PI / 360)));
}

static int road_class(const char *hw)
{
    static const struct { const char *k; int c; } t[] = {
        { "motorway", 1 }, { "trunk", 2 }, { "primary", 3 }, { "secondary", 4 }, { "tertiary", 5 },
        { "unclassified", 6 }, { "residential", 6 }, { "living_street", 6 }, { "road", 6 }, { "service", 7 },
        { "motorway_link", 8 }, { "trunk_link", 8 }, { "primary_link", 8 }, { "secondary_link", 8 }, { "tertiary_link", 8 } };
    size_t k;
    for (k = 0; k < sizeof t / sizeof t[0]; k++) if (!strcmp(hw, t[k].k)) return t[k].c;
    return 0;
}

static int maxspeed(const char *v0)
{
    char v[64]; size_t k;
    static const struct { const char *k; int s; } t[] = {
        { "none", 255 }, { "de:motorway", 255 }, { "de:urban", 50 }, { "de:rural", 100 }, { "walk", 7 },
        { "de:living_street", 7 }, { "de:zone30", 30 }, { "de:zone:30", 30 }, { "de:zone20", 20 },
        { "de:zone:20", 20 }, { "de:bicycle_road", 30 } };
    if (!*v0) return 0;
    for (k = 0; v0[k] && k < 63; k++) v[k] = (char)((v0[k] >= 'A' && v0[k] <= 'Z') ? v0[k] + 32 : v0[k]);
    v[k] = 0;
    for (k = 0; k < sizeof t / sizeof t[0]; k++) if (!strcmp(v, t[k].k)) return t[k].s;
    if (v[0] >= '0' && v[0] <= '9') {
        int s = atoi(v);
        if (strstr(v, "mph")) s = s * 1609 / 1000;
        return s < 1 ? 1 : s > 254 ? 254 : s;
    }
    return 0;
}

/* ---------------------------------------------------------------- collected data */
typedef struct { uint32_t name, ref, lf, lb, dest, dref; uint8_t mf, mb; } info_t;
static VEC(info_t) infos;
static uint32_t *ihash; static size_t ihash_cap;
static uint32_t info_id(const info_t *in)
{
    size_t k;
    uint64_t h;
    if (infos.n * 2 >= ihash_cap) {
        size_t nc = ihash_cap ? ihash_cap * 2 : 1 << 16, i;
        uint32_t *nh = xmalloc(nc * sizeof *nh);
        memset(nh, 0xFF, nc * sizeof *nh);
        for (i = 0; i < infos.n; i++) {
            k = fnv((const char *)&infos.v[i], sizeof(info_t)) & (nc - 1);
            while (nh[k] != 0xFFFFFFFF) k = (k + 1) & (nc - 1);
            nh[k] = (uint32_t)i;
        }
        free(ihash); ihash = nh; ihash_cap = nc;
    }
    h = fnv((const char *)in, sizeof *in);
    k = h & (ihash_cap - 1);
    while (ihash[k] != 0xFFFFFFFF) {
        if (!memcmp(&infos.v[ihash[k]], in, sizeof *in)) return ihash[k];
        k = (k + 1) & (ihash_cap - 1);
    }
    ihash[k] = (uint32_t)infos.n;
    PUSH(infos, *in);
    return ihash[k];
}

typedef struct { uint32_t street, house, place; int32_t x, y; } addr_t;
typedef struct { uint32_t name; int32_t x, y; uint32_t kind; } place_t;
typedef struct { int32_t x, y; uint32_t ref, name; } junc_t;
static VEC(addr_t) addrs;
static VEC(place_t) places;
static VEC(junc_t) juncs;

/* road ways: points in one big array */
typedef struct { uint32_t first_pt, npts, info; uint8_t cls, oneway, rb, pad; } way_t;
static VEC(way_t) ways;
typedef struct { int32_t x, y; } pt_t;
static VEC(pt_t) wpts;

/* draw features go to a work file: u8 class, u8 kind, u16 0, i32 bbox[4], u32 parts, parts x u32 n, then n x pt */
static FILE *feat_f;
static size_t feat_count;
static int32_t gmin_x = INT32_MAX, gmin_y = INT32_MAX, gmax_x = INT32_MIN, gmax_y = INT32_MIN;

static void centre(double *lon, double *lat)
{
    size_t n = nrings ? (size_t)ring_len[0] : ncoords / 2, k;
    double sx = 0, sy = 0;
    if (!n) { *lon = *lat = 0; return; }
    for (k = 0; k < n; k++) { sx += coords[2 * k]; sy += coords[2 * k + 1]; }
    *lon = sx / n; *lat = sy / n;
}

static void feature(int depth)
{
    const char *t = P("@type"), *id = P("@id"), *hw = P("highway");
    /* osmium writes a closed way twice, as a line and as an area: the geometry kind is part of the key */
    uint64_t key = (uint64_t)(t[0] == 'n' ? 1 : t[0] == 'w' ? 2 : 3) << 60 | (uint64_t)(depth >= 3) << 59 |
                   (uint64_t)strtoull(id, NULL, 10);
    int cls = 0, kind = 0;
    if (seen_before(key)) return;                       /* in two regions: the first copy counts */
    if (*P("addr:housenumber") && (*P("addr:street") || *P("addr:place"))) {
        addr_t a; double lon, lat; char pl[512];
        const char *town = *P("addr:city") ? P("addr:city") : P("addr:place"), *pc = P("addr:postcode");
        centre(&lon, &lat);
        snprintf(pl, sizeof pl, "%s%s%s", pc, *pc && *town ? " " : "", town);
        a.street = sid(*P("addr:street") ? P("addr:street") : P("addr:place"));
        a.house = sid(P("addr:housenumber")); a.place = sid(pl);
        merc(lon, lat, &a.x, &a.y);
        PUSH(addrs, a);
    }
    {
        const char *pk = P("place");
        int kd = !strcmp(pk, "city") ? 1 : !strcmp(pk, "town") ? 2 : !strcmp(pk, "village") ? 3 :
                 !strcmp(pk, "suburb") ? 4 : !strcmp(pk, "hamlet") ? 5 : 0;
        if (kd && *P("name")) {
            place_t pl; double lon, lat;
            centre(&lon, &lat);
            pl.name = sid(P("name")); pl.kind = (uint32_t)kd;
            merc(lon, lat, &pl.x, &pl.y);
            PUSH(places, pl);
        }
    }
    if (depth == 1) {
        if (!strcmp(hw, "motorway_junction") && (*P("ref") || *P("name"))) {
            junc_t j;
            merc(coords[0], coords[1], &j.x, &j.y);
            j.ref = sid(P("ref")); j.name = sid(P("name"));
            PUSH(juncs, j);
        }
        return;
    }
    if (depth == 2 && road_class(hw)) { cls = road_class(hw); kind = 0; }
    else if (depth >= 3) {
        if (is("natural", "water") || *P("water") || is("waterway", "riverbank")) cls = 20, kind = 1;
        else if (is("leisure", "park") || is("landuse", "forest") || is("landuse", "grass") || is("landuse", "meadow") ||
                 is("landuse", "recreation_ground") || is("landuse", "cemetery") || is("natural", "wood")) cls = 22, kind = 1;
    } else if (depth == 2 && (is("waterway", "river") || is("waterway", "canal"))) cls = 21, kind = 0;
    if (!cls) return;
    {   /* draw feature */
        uint8_t h[4] = { (uint8_t)cls, (uint8_t)kind, 0, 0 };
        int32_t bb[4] = { INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN };
        uint32_t parts = (uint32_t)nrings, k, at = 0;
        pt_t *pts = xmalloc((ncoords / 2 + 1) * sizeof *pts);
        for (k = 0; k < ncoords / 2; k++) {
            merc(coords[2 * k], coords[2 * k + 1], &pts[k].x, &pts[k].y);
            if (pts[k].x < bb[0]) bb[0] = pts[k].x;
            if (pts[k].y < bb[1]) bb[1] = pts[k].y;
            if (pts[k].x > bb[2]) bb[2] = pts[k].x;
            if (pts[k].y > bb[3]) bb[3] = pts[k].y;
        }
        if (ncoords / 2 < 2) { free(pts); return; }
        if (bb[0] < gmin_x) gmin_x = bb[0];
        if (bb[1] < gmin_y) gmin_y = bb[1];
        if (bb[2] > gmax_x) gmax_x = bb[2];
        if (bb[3] > gmax_y) gmax_y = bb[3];
        fwrite(h, 1, 4, feat_f); fwrite(bb, 4, 4, feat_f); fwrite(&parts, 4, 1, feat_f);
        for (k = 0; k < parts; k++) { uint32_t n = (uint32_t)ring_len[k]; fwrite(&n, 4, 1, feat_f); }
        fwrite(pts, sizeof *pts, ncoords / 2, feat_f);
        feat_count++;
        if (cls <= 8) {
            way_t w; info_t in; const char *ow = P("oneway"); char ref[256]; size_t r;
            int ms = maxspeed(P("maxspeed"));
            memset(&in, 0, sizeof in);
            w.rb = is("junction", "roundabout");
            w.oneway = (!strcmp(ow, "yes") || !strcmp(ow, "1") || !strcmp(ow, "true") || w.rb ||
                        !strcmp(hw, "motorway") || !strcmp(hw, "motorway_link")) ? 1 : !strcmp(ow, "-1") ? 2 : 0;
            snprintf(ref, sizeof ref, "%s", P("ref"));
            {   /* "A 7;A 9" -> "A 7 / A 9" */
                char out[512]; size_t o = 0;
                for (r = 0; ref[r] && o < sizeof out - 4; r++) {
                    if (ref[r] == ';') { out[o++] = ' '; out[o++] = '/'; out[o++] = ' '; } else out[o++] = ref[r];
                }
                out[o] = 0;
                in.ref = sid(out);
            }
            in.name = sid(P("name"));
            in.lf = sid(*P("turn:lanes:forward") ? P("turn:lanes:forward") : w.oneway == 1 ? P("turn:lanes") : "");
            in.lb = sid(*P("turn:lanes:backward") ? P("turn:lanes:backward") : w.oneway == 2 ? P("turn:lanes") : "");
            in.dest = sid(*P("destination") ? P("destination") : P("destination:forward"));
            in.dref = sid(*P("destination:ref") ? P("destination:ref") : P("destination:ref:forward"));
            in.mf = (uint8_t)(maxspeed(P("maxspeed:forward")) ? maxspeed(P("maxspeed:forward")) : ms);
            in.mb = (uint8_t)(maxspeed(P("maxspeed:backward")) ? maxspeed(P("maxspeed:backward")) : ms);
            w.info = info_id(&in);
            w.cls = (uint8_t)cls; w.pad = 0;
            w.first_pt = (uint32_t)wpts.n; w.npts = (uint32_t)(nrings ? ring_len[0] : 0);
            for (k = 0; k < w.npts; k++) PUSH(wpts, pts[k]);
            PUSH(ways, w);
        }
        (void)at;
        free(pts);
    }
}

/* ---------------------------------------------------------------- clipping (as build_nav.py) */
typedef VEC(pt_t) ptv_t;
typedef VEC(int) intv_t;
typedef VEC(uint8_t) bytev_t;

static void clip_line(const pt_t *p, int n, double x0, double y0, double x1, double y1, ptv_t *out, intv_t *lens)
{
    int k, cur = 0;
    pt_t last = { 0, 0 };
    for (k = 0; k + 1 < n; k++) {
        double ax = p[k].x, ay = p[k].y, dx = p[k + 1].x - ax, dy = p[k + 1].y - ay, t0 = 0, t1 = 1;
        double pp[4] = { -dx, dx, -dy, dy }, qq[4] = { ax - x0, x1 - ax, ay - y0, y1 - ay };
        int ok = 1, i;
        pt_t pa, pb;
        for (i = 0; i < 4; i++) {
            if (pp[i] == 0) { if (qq[i] < 0) ok = 0; }
            else { double t = qq[i] / pp[i]; if (pp[i] < 0) { if (t > t0) t0 = t; } else { if (t < t1) t1 = t; } }
        }
        if (!ok || t0 > t1) { if (cur > 1) PUSH(*lens, cur); else out->n -= (size_t)cur; cur = 0; continue; }
        pa.x = (int32_t)lround(ax + t0 * dx); pa.y = (int32_t)lround(ay + t0 * dy);
        pb.x = (int32_t)lround(ax + t1 * dx); pb.y = (int32_t)lround(ay + t1 * dy);
        if (!cur || last.x != pa.x || last.y != pa.y) {
            if (cur > 1) PUSH(*lens, cur); else out->n -= (size_t)cur;
            cur = 0;
            PUSH(*out, pa); cur = 1;
        }
        PUSH(*out, pb); cur++; last = pb;
        if (t1 < 1.0) { if (cur > 1) PUSH(*lens, cur); else out->n -= (size_t)cur; cur = 0; }
    }
    if (cur > 1) PUSH(*lens, cur); else out->n -= (size_t)cur;
}

static int clip_ring(const pt_t *p0, int n0, double x0, double y0, double x1, double y1, ptv_t *out)
{
    static ptv_t a, b;
    int side, k;
    a.n = 0;
    for (k = 0; k < n0; k++) PUSH(a, p0[k]);
    if (a.n > 1 && a.v[0].x == a.v[a.n - 1].x && a.v[0].y == a.v[a.n - 1].y) a.n--;
    for (side = 0; side < 4 && a.n; side++) {
        size_t i;
        b.n = 0;
        for (i = 0; i < a.n; i++) {
            pt_t pa = a.v[(i + a.n - 1) % a.n], pb = a.v[i];
            double va = side == 0 ? pa.x - x0 : side == 1 ? x1 - pa.x : side == 2 ? pa.y - y0 : y1 - pa.y;
            double vb = side == 0 ? pb.x - x0 : side == 1 ? x1 - pb.x : side == 2 ? pb.y - y0 : y1 - pb.y;
            int ina = va >= 0, inb = vb >= 0;
            if (inb) {
                if (!ina) {
                    double t = va / (va - vb);
                    pt_t q; q.x = (int32_t)lround(pa.x + t * (pb.x - pa.x)); q.y = (int32_t)lround(pa.y + t * (pb.y - pa.y));
                    if (side < 2) q.x = (int32_t)lround(side == 0 ? x0 : x1); else q.y = (int32_t)lround(side == 2 ? y0 : y1);
                    PUSH(b, q);
                }
                PUSH(b, pb);
            } else if (ina) {
                double t = va / (va - vb);
                pt_t q; q.x = (int32_t)lround(pa.x + t * (pb.x - pa.x)); q.y = (int32_t)lround(pa.y + t * (pb.y - pa.y));
                if (side < 2) q.x = (int32_t)lround(side == 0 ? x0 : x1); else q.y = (int32_t)lround(side == 2 ? y0 : y1);
                PUSH(b, q);
            }
        }
        { ptv_t t = a; a = b; b = t; }
    }
    if (a.n < 3) return 0;
    for (k = 0; k < (int)a.n; k++) PUSH(*out, a.v[k]);
    return (int)a.n;
}

/* ---------------------------------------------------------------- output helpers */
static FILE *out_f;
static uint32_t out_pos;
static void put(const void *p, size_t n) { if (fwrite(p, 1, n, out_f) != n) die("write failed"); out_pos += (uint32_t)n; if (out_pos > 0xF0000000u) die("map too big"); }
static void put32(uint32_t v) { put(&v, 4); }
static void align4(void) { static const uint8_t z[4]; if (out_pos & 3) put(z, 4 - (out_pos & 3)); }

/* ---------------------------------------------------------------- graph */
static uint64_t *nkey; static uint32_t *nval; static size_t nh_cap;   /* point -> node */
static VEC(pt_t) nodes;
static uint32_t node_of(pt_t p)
{
    uint64_t key = (uint64_t)(uint32_t)p.x << 32 | (uint32_t)p.y;
    size_t k = (key * 0x9E3779B97F4A7C15ull) >> 17 & (nh_cap - 1);
    while (nval[k] != 0xFFFFFFFF) {
        if (nkey[k] == key) return nval[k];
        k = (k + 1) & (nh_cap - 1);
    }
    nkey[k] = key; nval[k] = (uint32_t)nodes.n;
    PUSH(nodes, p);
    return nval[k];
}

typedef struct { uint32_t from, to, info; uint16_t m; uint8_t cls, flags, speed, pad[3]; } edge_t;

static int32_t min_x, min_y;
static uint32_t tx, ty;
static uint64_t *sort_key;
static int cmp_key(const void *a, const void *b)
{
    uint64_t x = sort_key[*(const uint32_t *)a], y = sort_key[*(const uint32_t *)b];
    return x < y ? -1 : x > y;
}
static int cmp_edge(const void *a, const void *b)
{
    const edge_t *x = a, *y = b;
    return x->from < y->from ? -1 : x->from > y->from;
}
static int cmp_addr(const void *a, const void *b)
{
    const addr_t *x = a, *y = b;
    if (x->street != y->street) return x->street < y->street ? -1 : 1;
    if (x->house != y->house) return x->house < y->house ? -1 : 1;
    if (x->place != y->place) return x->place < y->place ? -1 : 1;
    if (x->x != y->x) return x->x < y->x ? -1 : 1;
    return (x->y > y->y) - (x->y < y->y);
}
static int cmp_u32x3(const void *a, const void *b)
{
    const uint32_t *x = a, *y = b;
    int k;
    for (k = 0; k < 3; k++) if (x[k] != y[k]) return x[k] < y[k] ? -1 : 1;
    return 0;
}

/* ---------------------------------------------------------------- search index
 * Words of the names one can search for (streets, towns, "postcode town"), sorted by their folded
 * text: ASCII and the Latin-1 capitals in UTF-8 (Ä Ö Ü ...) lower-cased. The unit finds every name
 * with a word starting with what was typed by a binary search. Same folding as map.c. */
static unsigned fold_at(const unsigned char *s, size_t k)
{
    unsigned c = s[k];
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (k > 0 && s[k - 1] == 0xC3 && c >= 0x80 && c <= 0x9E && c != 0x97) return c + 0x20;
    return c;
}
static int fold_cmp(const char *a, const char *b)
{
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    size_t k;
    for (k = 0;; k++) {
        unsigned p = fold_at(x, k), q = fold_at(y, k);
        if (p != q || !p) return (int)p - (int)q;
    }
}
typedef struct { uint32_t sid; uint16_t off, pad; } word_t;
static int cmp_word(const void *a, const void *b)
{
    const word_t *x = a, *y = b;
    int c = fold_cmp(names.v[x->sid] + x->off, names.v[y->sid] + y->off);
    if (c) return c;
    return x->sid < y->sid ? -1 : x->sid > y->sid;
}
static int word_start(const char *s, size_t k) { return k == 0 || s[k - 1] == ' ' || s[k - 1] == '-' || s[k - 1] == '/' || s[k - 1] == '(' || s[k - 1] == '.'; }

typedef struct { uint32_t sid; uint32_t cell; int32_t x, y; } srow_t;
static int cmp_srow(const void *a, const void *b)
{
    const srow_t *x = a, *y = b;
    if (x->sid != y->sid) return x->sid < y->sid ? -1 : 1;
    return x->cell < y->cell ? -1 : x->cell > y->cell;
}
static VEC(srow_t) srows;

/* default speeds (km/h) per class when the way has none: the same as the shell's cost model */
static int class_speed(int cls) { static const int s[9] = { 50, 120, 100, 80, 70, 60, 40, 15, 60 }; return cls >= 1 && cls <= 8 ? s[cls] : 50; }

int main(int argc, char **argv)
{
    char path[1024], *line = NULL;
    size_t cap = 0;
    long len;
    const char *work = argc > 2 ? argv[2] : ".";
    size_t lines = 0;
    if (argc < 2) die("usage: build_nav out.msm [work-dir] < export.geojsonseq");
    snprintf(path, sizeof path, "%s/build_nav-features.tmp", work);
    feat_f = fopen(path, "w+b");
    if (!feat_f) die("cannot create the work file");
    PUSH(names, strdup(""));
    sid_n("", 0);

    /* ---- 1: read */
    while ((len = getline(&line, &cap, stdin)) > 0) {
        int d = parse_feature(line);
        if (d) feature(d);
        if (++lines % 2000000 == 0) fprintf(stderr, "  %zu features read, %zu road points, %zu strings\n", lines, wpts.n, names.n);
    }
    fprintf(stderr, "read: %zu lines, %zu draw features, %zu ways, %zu road points, %zu addresses, %zu places, %zu strings, %zu infos\n",
            lines, feat_count, ways.n, wpts.n, addrs.n, places.n, names.n, infos.n);
    if (!feat_count) die("nothing read");
    free(seen); seen = NULL;

    min_x = (int32_t)(floor((double)gmin_x / TILE) * TILE);
    min_y = (int32_t)(floor((double)gmin_y / TILE) * TILE);
    tx = (uint32_t)((gmax_x - min_x) / TILE + 1);
    ty = (uint32_t)((gmax_y - min_y) / TILE + 1);

    out_f = fopen(argv[1], "wb");
    if (!out_f) die("cannot create the output");
    {   uint8_t z[HEADER] = { 0 }; put(z, HEADER); }

    /* ---- 2: draw data, a band of tile rows at a time (memory stays small) */
    {
        uint32_t *idx = xmalloc((size_t)tx * ty * 8);
        const uint32_t band = 64;
        uint32_t j0;
        uint32_t data_start = HEADER + tx * ty * 8;
        {   /* the index is written at the end of this step: reserve it */
            static uint8_t z[1 << 16];
            uint64_t left = (uint64_t)tx * ty * 8;
            while (left) { size_t n = left > sizeof z ? sizeof z : (size_t)left; put(z, n); left -= n; }
        }
        for (j0 = 0; j0 < ty; j0 += band) {
            uint32_t j1 = j0 + band < ty ? j0 + band : ty, i, j;
            bytev_t *buf = calloc((size_t)tx * (j1 - j0), sizeof *buf);
            ptv_t pts = { 0 }, cut = { 0 };
            intv_t lens = { 0 };
            VEC(uint32_t) partn = { 0 };
            if (!buf) die("out of memory");
            rewind(feat_f);
            for (;;) {
                uint8_t h[4]; int32_t bb[4]; uint32_t parts = 0, k, total = 0;
                if (fread(h, 1, 4, feat_f) != 4) break;
                if (fread(bb, 4, 4, feat_f) != 4 || fread(&parts, 4, 1, feat_f) != 1) die("work file");
                partn.n = 0;
                for (k = 0; k < parts; k++) { uint32_t n; if (fread(&n, 4, 1, feat_f) != 1) die("work file"); PUSH(partn, n); total += n; }
                {
                    int by0 = (int)((bb[1] - min_y) / TILE), by1 = (int)((bb[3] - min_y) / TILE);
                    int bx0 = (int)((bb[0] - min_x) / TILE), bx1 = (int)((bb[2] - min_x) / TILE);
                    if (by1 < (int)j0 || by0 >= (int)j1) { fseek(feat_f, (long)total * 8, SEEK_CUR); continue; }
                    pts.n = 0;
                    if (pts.cap < total) { pts.cap = total; pts.v = xrealloc(pts.v, total * sizeof *pts.v); }
                    if (fread(pts.v, 8, total, feat_f) != total) die("work file");
                    pts.n = total;
                    if (by0 < (int)j0) by0 = (int)j0;
                    if (by1 >= (int)j1) by1 = (int)j1 - 1;
                    for (j = (uint32_t)by0; j <= (uint32_t)by1; j++)
                        for (i = (uint32_t)bx0; i <= (uint32_t)bx1; i++) {
                            double ox = min_x + (double)i * TILE, oy = min_y + (double)j * TILE;
                            double x0 = ox - MARGIN, y0 = oy - MARGIN, x1 = ox + TILE + MARGIN, y1 = oy + TILE + MARGIN;
                            uint32_t pstart = 0, q;
                            cut.n = 0; lens.n = 0;
                            for (q = 0; q < parts; q++) {
                                if (h[1] == 1) { int n = clip_ring(pts.v + pstart, (int)partn.v[q], x0, y0, x1, y1, &cut); if (n) PUSH(lens, n); }
                                else clip_line(pts.v + pstart, (int)partn.v[q], x0, y0, x1, y1, &cut, &lens);
                                pstart += partn.v[q];
                            }
                            if (!lens.n) continue;
                            {
                                bytev_t *b = &buf[(size_t)(j - j0) * tx + i];
                                size_t c0, o = 0;
                                for (c0 = 0; c0 < lens.n; c0 += 65535) {
                                    size_t cn = lens.n - c0 < 65535 ? lens.n - c0 : 65535, r, need = 4;
                                    size_t o2 = o;
                                    for (r = 0; r < cn; r++) need += 2 + 4 * (size_t)lens.v[c0 + r];
                                    if (b->n + need > b->cap) { b->cap = (b->n + need) * 2; b->v = xrealloc(b->v, b->cap); }
                                    b->v[b->n++] = h[0]; b->v[b->n++] = h[1];
                                    b->v[b->n++] = (uint8_t)(cn & 255); b->v[b->n++] = (uint8_t)(cn >> 8);
                                    for (r = 0; r < cn; r++) {
                                        int n = lens.v[c0 + r], e;
                                        b->v[b->n++] = (uint8_t)(n & 255); b->v[b->n++] = (uint8_t)(n >> 8);
                                        for (e = 0; e < n; e++) {
                                            int16_t dx = (int16_t)(cut.v[o2 + e].x - (int32_t)ox), dy = (int16_t)(cut.v[o2 + e].y - (int32_t)oy);
                                            memcpy(b->v + b->n, &dx, 2); memcpy(b->v + b->n + 2, &dy, 2); b->n += 4;
                                        }
                                        o2 += (size_t)n;
                                    }
                                    o = o2;
                                }
                            }
                        }
                }
            }
            for (j = j0; j < j1; j++)
                for (i = 0; i < tx; i++) {
                    bytev_t *b = &buf[(size_t)(j - j0) * tx + i];
                    idx[2 * ((size_t)j * tx + i)] = b->n ? out_pos : 0;
                    idx[2 * ((size_t)j * tx + i) + 1] = (uint32_t)b->n;
                    if (b->n) put(b->v, b->n);
                    free(b->v);
                }
            free(buf); free(pts.v); free(cut.v); free(lens.v); free(partn.v);
            fprintf(stderr, "  draw rows %u-%u of %u, file %u MB\n", j0, j1, ty, out_pos >> 20);
        }
        fseek(out_f, HEADER, SEEK_SET);
        if (fwrite(idx, 8, (size_t)tx * ty, out_f) != (size_t)tx * ty) die("write failed");
        fseek(out_f, 0, SEEK_END);
        free(idx);
        (void)data_start;
    }
    fclose(feat_f);
    snprintf(path, sizeof path, "%s/build_nav-features.tmp", work);
    remove(path);
    align4();

    /* ---- 3: road graph */
    {
        VEC(edge_t) edges = { 0 };
        size_t w;
        uint32_t *order, *new_id, k;
        nh_cap = 1;
        while (nh_cap < wpts.n * 3 / 2) nh_cap <<= 1;        /* at most 2/3 full; most points are distinct */
        nkey = xmalloc(nh_cap * sizeof *nkey);
        nval = xmalloc(nh_cap * sizeof *nval);
        memset(nval, 0xFF, nh_cap * sizeof *nval);
        for (w = 0; w < ways.n; w++) {
            way_t *wy = &ways.v[w];
            uint32_t prev = 0xFFFFFFFF, p;
            if (wy->npts && wy->cls != 7 && infos.v[wy->info].name) {    /* one point per street and 2 km cell */
                srow_t sr; pt_t mid = wpts.v[wy->first_pt + wy->npts / 2];
                sr.sid = infos.v[wy->info].name; sr.x = mid.x; sr.y = mid.y;
                sr.cell = (uint32_t)((mid.x - min_x) / 2000) << 16 | (uint32_t)((mid.y - min_y) / 2000);
                PUSH(srows, sr);
            }
            for (p = 0; p < wy->npts; p++) {
                uint32_t id = node_of(wpts.v[wy->first_pt + p]);
                if (prev != 0xFFFFFFFF && prev != id) {
                    pt_t a = nodes.v[prev], b = nodes.v[id];
                    double lat = (2 * atan(exp((a.y + b.y) / 2.0 / R_EARTH)) - M_PI / 2);
                    double m = hypot((double)b.x - a.x, (double)b.y - a.y) * cos(lat);
                    edge_t e;
                    info_t *in = &infos.v[wy->info];
                    memset(&e, 0, sizeof e);
                    e.m = (uint16_t)(m < 1 ? 1 : m > 65535 ? 65535 : lround(m));
                    e.cls = wy->cls;
                    e.flags = (uint8_t)((wy->rb ? 1 : 0) | ((wy->cls == 1 || wy->cls == 2 || wy->cls == 8) ? 2 : 0));
                    e.info = wy->info;
                    if (wy->oneway != 2) { e.from = prev; e.to = id; e.speed = in->mf; PUSH(edges, e); }
                    if (wy->oneway != 1) { e.from = id; e.to = prev; e.flags |= 4; e.speed = in->mb; PUSH(edges, e); }
                }
                prev = id;
            }
        }
        free(nkey); free(nval); free(wpts.v); wpts.v = NULL;
        fprintf(stderr, "graph: %zu nodes, %zu edges\n", nodes.n, edges.n);
        if (infos.n >= (1u << 24)) die("too many way infos for 24 bits");

        /* nodes in tile order, then by 100 m rows inside the tile (as build_nav.py) */
        sort_key = xmalloc(nodes.n * sizeof *sort_key);
        order = xmalloc(nodes.n * sizeof *order);
        for (k = 0; k < nodes.n; k++) {
            uint64_t tyk = (uint64_t)((nodes.v[k].y - min_y) / TILE), txk = (uint64_t)((nodes.v[k].x - min_x) / TILE);
            uint64_t row = (uint64_t)((int64_t)nodes.v[k].y - min_y) / 100 % 10;
            sort_key[k] = tyk << 44 | txk << 24 | row << 20 | (uint64_t)((nodes.v[k].x - min_x) % TILE);
            order[k] = k;
        }
        qsort(order, nodes.n, sizeof *order, cmp_key);
        free(sort_key);
        new_id = xmalloc(nodes.n * sizeof *new_id);
        for (k = 0; k < nodes.n; k++) new_id[order[k]] = k;
        for (w = 0; w < edges.n; w++) { edges.v[w].from = new_id[edges.v[w].from]; edges.v[w].to = new_id[edges.v[w].to]; }
        {
            pt_t *sorted = xmalloc(nodes.n * sizeof *sorted);
            for (k = 0; k < nodes.n; k++) sorted[k] = nodes.v[order[k]];
            free(nodes.v); nodes.v = sorted;
        }
        free(order);
        qsort(edges.v, edges.n, sizeof *edges.v, cmp_edge);

        {   /* write nodes, edges, grid */
            uint32_t off_nodes = out_pos, off_edges, off_grid, e = 0;
            uint32_t *cell_start;
            for (k = 0; k < nodes.n; k++) {
                put32((uint32_t)nodes.v[k].x); put32((uint32_t)nodes.v[k].y); put32(e);
                while (e < edges.n && edges.v[e].from == k) e++;
            }
            put32(0); put32(0); put32((uint32_t)edges.n);
            off_edges = out_pos;
            for (w = 0; w < edges.n; w++) {
                edge_t *x = &edges.v[w];
                uint8_t b[12];
                memcpy(b, &x->to, 4); memcpy(b + 4, &x->m, 2); b[6] = x->cls; b[7] = x->flags;
                {   uint32_t v = x->info | (uint32_t)x->speed << 24; memcpy(b + 8, &v, 4); }
                put(b, 12);
            }
            off_grid = out_pos;
            cell_start = xmalloc(((size_t)tx * ty + 1) * sizeof *cell_start);
            memset(cell_start, 0, ((size_t)tx * ty + 1) * sizeof *cell_start);
            for (k = 0; k < nodes.n; k++) {
                size_t c = (size_t)((nodes.v[k].y - min_y) / TILE) * tx + (size_t)((nodes.v[k].x - min_x) / TILE);
                cell_start[c + 1]++;
            }
            for (w = 0; w < (size_t)tx * ty; w++) cell_start[w + 1] += cell_start[w];
            {   /* nodes are sorted by cell already, so the ids per cell are contiguous */
                static uint8_t buf[1 << 16]; size_t bn = 0;
                for (w = 0; w <= (size_t)tx * ty; w++) {
                    memcpy(buf + bn, &cell_start[w], 4); bn += 4;
                    if (bn == sizeof buf) { put(buf, bn); bn = 0; }
                }
                for (k = 0; k < nodes.n; k++) {
                    memcpy(buf + bn, &k, 4); bn += 4;
                    if (bn == sizeof buf) { put(buf, bn); bn = 0; }
                }
                put(buf, bn);
            }
            free(cell_start);

            /* ---- 4: shortcut graph over classes 1-4 and links */
            {
                uint32_t *first = xmalloc((nodes.n + 1) * sizeof *first);
                uint8_t *deg_in = calloc(nodes.n, 1), *deg_out = calloc(nodes.n, 1), *branch = calloc(nodes.n, 1);
                VEC(uint32_t) snode = { 0 };
                VEC(uint32_t) chain = { 0 };
                typedef struct { uint32_t from, to, cost, m, chain; } sc_t;
                VEC(sc_t) sc = { 0 };
                uint32_t off_short;
                size_t s;
                if (!deg_in || !deg_out || !branch) die("out of memory");
#define BIG(x) ((x)->cls <= 4 || (x)->cls == 8)
                e = 0;
                for (k = 0; k < nodes.n; k++) { first[k] = e; while (e < edges.n && edges.v[e].from == k) e++; }
                first[nodes.n] = (uint32_t)edges.n;
                for (w = 0; w < edges.n; w++) if (BIG(&edges.v[w])) {
                    if (deg_out[edges.v[w].from] < 255) deg_out[edges.v[w].from]++;
                    if (deg_in[edges.v[w].to] < 255) deg_in[edges.v[w].to]++;
                }
                /* a branch point: where the big network splits or ends, or meets a smaller road */
                for (k = 0; k < nodes.n; k++) {
                    int big = deg_in[k] || deg_out[k], small = 0;
                    uint32_t q;
                    if (!big) continue;
                    for (q = first[k]; q < first[k + 1]; q++) if (!BIG(&edges.v[q])) small = 1;
                    if (small || deg_out[k] != deg_in[k] || deg_out[k] > 2 || deg_out[k] == 0) branch[k] = 1;
                    else if (deg_out[k] == 1) {                         /* oneway through-point: only if it ends */
                        branch[k] = 0;
                    } else {                                            /* two-way through-point: neighbours must be two */
                        uint32_t a = 0xFFFFFFFF, b = 0xFFFFFFFF;
                        for (q = first[k]; q < first[k + 1]; q++) if (BIG(&edges.v[q])) { if (a == 0xFFFFFFFF) a = edges.v[q].to; else b = edges.v[q].to; }
                        if (a == b) branch[k] = 1;
                    }
                }
                for (k = 0; k < nodes.n; k++) if (branch[k]) PUSH(snode, k);
                /* from each branch point follow each big edge until the next branch point */
                for (s = 0; s < snode.n; s++) {
                    uint32_t q, u = snode.v[s];
                    for (q = first[u]; q < first[u + 1]; q++) {
                        edge_t *x = &edges.v[q];
                        uint32_t at = u, cur = q, guard = 0, cost = 0, m = 0, start;
                        if (!BIG(x)) continue;
                        start = (uint32_t)chain.n;
                        PUSH(chain, 0);
                        for (;;) {
                            edge_t *c = &edges.v[cur];
                            int sp = c->speed && c->speed != 255 ? c->speed : class_speed(c->cls);
                            if (c->speed == 255) sp = 130;
                            if (sp > class_speed(c->cls) && c->cls != 1) sp = class_speed(c->cls) > sp ? class_speed(c->cls) : sp;
                            PUSH(chain, cur);
                            cost += (uint32_t)(c->m * 36.0 / sp + 0.5);          /* deciseconds */
                            m += c->m;
                            at = c->to;
                            if (branch[at] || ++guard > 100000) break;
                            {   /* the one big edge onward that does not go straight back */
                                uint32_t r, next = 0xFFFFFFFF;
                                for (r = first[at]; r < first[at + 1]; r++)
                                    if (BIG(&edges.v[r]) && edges.v[r].to != c->from) { next = r; break; }
                                if (next == 0xFFFFFFFF) break;
                                cur = next;
                            }
                        }
                        chain.v[start] = (uint32_t)(chain.n - start - 1);
                        {
                            sc_t t; t.from = u; t.to = at; t.cost = cost; t.m = m; t.chain = start;
                            if (at != u) PUSH(sc, t); else chain.n = start;
                        }
                    }
                }
                /* the chain end must be a shortcut node too (a loop or a guard stop may end elsewhere) */
                for (s = 0; s < sc.n; s++) if (!branch[sc.v[s].to]) { branch[sc.v[s].to] = 1; }
                snode.n = 0;
                for (k = 0; k < nodes.n; k++) if (branch[k]) PUSH(snode, k);
                off_short = out_pos;
                for (s = 0; s < snode.n; s++) put32(snode.v[s]);
                {   /* edges are already grouped by "from" in snode order (built in that order) */
                    size_t q = 0;
                    for (s = 0; s < snode.n; s++) {
                        put32((uint32_t)q);
                        while (q < sc.n && sc.v[q].from == snode.v[s]) q++;
                        /* shortcuts of nodes that only became shortcut nodes have none: q unchanged */
                    }
                    put32((uint32_t)sc.n);
                    {
                        uint32_t chain_base = out_pos + (uint32_t)sc.n * 16;
                        for (q = 0; q < sc.n; q++) {
                            put32(sc.v[q].to); put32(sc.v[q].cost); put32(sc.v[q].m);
                            put32(chain_base - off_short + 4 * sc.v[q].chain);   /* from off_short */
                        }
                    }
                    put(chain.v, chain.n * 4);
                }
                fprintf(stderr, "shortcuts: %zu nodes, %zu shortcuts, %zu chain entries\n", snode.n, sc.n, chain.n);
                /* header fields for later */
                {
                    uint32_t hs[3] = { off_short, (uint32_t)snode.n, (uint32_t)sc.n };
                    long here = ftell(out_f);
                    fseek(out_f, 96, SEEK_SET);
                    fwrite(hs, 4, 3, out_f);
                    fseek(out_f, here, SEEK_SET);
                }
                free(first); free(deg_in); free(deg_out); free(branch); free(snode.v); free(chain.v); free(sc.v);
#undef BIG
            }

            /* ---- 5: strings, infos, junctions, addresses, places */
            {
                uint32_t off_names, off_infos, off_junc, off_addr, off_places, base, o, junc_n = 0;
                size_t q;
                VEC(uint32_t) jrows = { 0 };
                /* junction points -> node ids (exact point lookup through a sorted copy) */
                {
                    uint64_t *keys = xmalloc(nodes.n * sizeof *keys);
                    for (k = 0; k < nodes.n; k++) keys[k] = (uint64_t)(uint32_t)nodes.v[k].x << 32 | (uint32_t)nodes.v[k].y;
                    for (q = 0; q < juncs.n; q++) {
                        uint64_t key = (uint64_t)(uint32_t)juncs.v[q].x << 32 | (uint32_t)juncs.v[q].y;
                        /* nodes are not sorted by key: linear scan is too slow, so use a hash again */
                        (void)key;
                    }
                    {
                        size_t hc = 1;
                        uint64_t *hk; uint32_t *hv;
                        while (hc < nodes.n * 2) hc <<= 1;
                        hk = xmalloc(hc * sizeof *hk); hv = xmalloc(hc * sizeof *hv);
                        memset(hv, 0xFF, hc * sizeof *hv);
                        for (k = 0; k < nodes.n; k++) {
                            size_t h = (keys[k] * 0x9E3779B97F4A7C15ull) >> 17 & (hc - 1);
                            while (hv[h] != 0xFFFFFFFF) h = (h + 1) & (hc - 1);
                            hk[h] = keys[k]; hv[h] = k;
                        }
                        for (q = 0; q < juncs.n; q++) {
                            uint64_t key = (uint64_t)(uint32_t)juncs.v[q].x << 32 | (uint32_t)juncs.v[q].y;
                            size_t h = (key * 0x9E3779B97F4A7C15ull) >> 17 & (hc - 1);
                            while (hv[h] != 0xFFFFFFFF && hk[h] != key) h = (h + 1) & (hc - 1);
                            if (hv[h] != 0xFFFFFFFF) { PUSH(jrows, hv[h]); PUSH(jrows, juncs.v[q].ref); PUSH(jrows, juncs.v[q].name); junc_n++; }
                        }
                        free(hk); free(hv);
                    }
                    free(keys);
                    qsort(jrows.v, junc_n, 12, cmp_u32x3);
                }
                off_names = out_pos;
                base = 4 * (uint32_t)names.n; o = base;
                for (q = 0; q < names.n; q++) { put32(o); o += (uint32_t)strlen(names.v[q]) + 1; }
                for (q = 0; q < names.n; q++) put(names.v[q], strlen(names.v[q]) + 1);
                align4();
                off_infos = out_pos;
                for (q = 0; q < infos.n; q++) {
                    info_t *in = &infos.v[q];
                    uint8_t t[4] = { in->mf, in->mb, 0, 0 };
                    put32(in->name); put32(in->ref); put32(in->lf); put32(in->lb); put32(in->dest); put32(in->dref); put(t, 4);
                }
                off_junc = out_pos;
                put(jrows.v, (size_t)junc_n * 12);
                qsort(addrs.v, addrs.n, sizeof *addrs.v, cmp_addr);
                off_addr = out_pos;
                put(addrs.v, addrs.n * sizeof *addrs.v);
                off_places = out_pos;
                put32((uint32_t)places.n);
                put(places.v, places.n * sizeof *places.v);
                {   /* search index: words of street names, town names and "postcode town" */
                    uint8_t *want = calloc(names.n, 1);
                    VEC(word_t) words = { 0 };
                    uint32_t off_words, off_streets, nstreets = 0;
                    size_t a;
                    if (!want) die("out of memory");
                    for (a = 0; a < infos.n; a++) want[infos.v[a].name] = 1;
                    for (a = 0; a < addrs.n; a++) { want[addrs.v[a].street] = 1; want[addrs.v[a].place] = 1; }
                    for (a = 0; a < places.n; a++) want[places.v[a].name] = 1;
                    want[0] = 0;
                    for (a = 1; a < names.n; a++) if (want[a]) {
                        const char *t = names.v[a];
                        size_t k2, L = strlen(t);
                        for (k2 = 0; k2 < L && k2 < 60000; k2++)
                            if (word_start(t, k2) && t[k2] != ' ') { word_t wd; wd.sid = (uint32_t)a; wd.off = (uint16_t)k2; wd.pad = 0; PUSH(words, wd); }
                    }
                    free(want);
                    qsort(words.v, words.n, sizeof *words.v, cmp_word);
                    align4();
                    off_words = out_pos;
                    put(words.v, words.n * sizeof *words.v);
                    /* streets: a point per street name and 2 km cell, with the nearest town */
                    qsort(srows.v, srows.n, sizeof *srows.v, cmp_srow);
                    off_streets = out_pos;
                    {
                        /* places in a 10 km grid for the nearest-town lookup */
                        size_t gx = (size_t)((gmax_x - min_x) / 10000 + 1), gy = (size_t)((gmax_y - min_y) / 10000 + 1), c;
                        uint32_t *gstart = calloc(gx * gy + 1, sizeof *gstart), *gidx = xmalloc((places.n + 1) * sizeof *gidx), *fill;
                        if (!gstart) die("out of memory");
                        for (a = 0; a < places.n; a++) {
                            int64_t cx = (places.v[a].x - min_x) / 10000, cy = (places.v[a].y - min_y) / 10000;
                            if (cx < 0 || cy < 0 || cx >= (int64_t)gx || cy >= (int64_t)gy) continue;
                            gstart[cy * gx + cx + 1]++;
                        }
                        for (c = 0; c < gx * gy; c++) gstart[c + 1] += gstart[c];
                        fill = xmalloc((gx * gy + 1) * sizeof *fill);
                        memcpy(fill, gstart, (gx * gy + 1) * sizeof *fill);
                        for (a = 0; a < places.n; a++) {
                            int64_t cx = (places.v[a].x - min_x) / 10000, cy = (places.v[a].y - min_y) / 10000;
                            if (cx < 0 || cy < 0 || cx >= (int64_t)gx || cy >= (int64_t)gy) continue;
                            gidx[fill[cy * gx + cx]++] = (uint32_t)a;
                        }
                        free(fill);
                        for (a = 0; a < srows.n; a++) {
                            int64_t cx, cy, i2, j2;
                            double bd = 1e30;
                            uint32_t best = 0;
                            if (a && srows.v[a].sid == srows.v[a - 1].sid && srows.v[a].cell == srows.v[a - 1].cell) continue;
                            cx = (srows.v[a].x - min_x) / 10000; cy = (srows.v[a].y - min_y) / 10000;
                            for (j2 = cy - 1; j2 <= cy + 1; j2++)
                                for (i2 = cx - 1; i2 <= cx + 1; i2++) {
                                    uint32_t q2;
                                    if (i2 < 0 || j2 < 0 || i2 >= (int64_t)gx || j2 >= (int64_t)gy) continue;
                                    for (q2 = gstart[j2 * gx + i2]; q2 < gstart[j2 * gx + i2 + 1]; q2++) {
                                        place_t *pl = &places.v[gidx[q2]];
                                        double dx = pl->x - srows.v[a].x, dy = pl->y - srows.v[a].y, dd = dx * dx + dy * dy;
                                        if (pl->kind == 5) dd *= 4;                  /* a hamlet only when much nearer */
                                        if (dd < bd) { bd = dd; best = pl->name; }
                                    }
                                }
                            put32(srows.v[a].sid); put32((uint32_t)srows.v[a].x); put32((uint32_t)srows.v[a].y); put32(best);
                            nstreets++;
                        }
                        free(gstart); free(gidx);
                    }
                    {
                        uint32_t hw[4] = { off_words, (uint32_t)words.n, off_streets, nstreets };
                        fseek(out_f, 108, SEEK_SET);
                        fwrite(hw, 4, 4, out_f);
                        fseek(out_f, 0, SEEK_END);
                    }
                    fprintf(stderr, "search: %zu words, %u street points\n", words.n, nstreets);
                    free(words.v); free(srows.v);
                }
                {
                    uint32_t h[24];
                    memcpy(h, "MSM1", 4);
                    h[1] = 4;
                    h[2] = (uint32_t)min_x; h[3] = (uint32_t)min_y; h[4] = (uint32_t)gmax_x; h[5] = (uint32_t)gmax_y;
                    h[6] = TILE; h[7] = tx; h[8] = ty; h[9] = HEADER;
                    h[10] = off_nodes; h[11] = (uint32_t)nodes.n; h[12] = off_edges; h[13] = (uint32_t)edges.n;
                    h[14] = off_grid; h[15] = off_names; h[16] = (uint32_t)names.n;
                    h[17] = off_infos; h[18] = (uint32_t)infos.n; h[19] = off_junc; h[20] = junc_n;
                    h[21] = off_addr; h[22] = (uint32_t)addrs.n; h[23] = off_places;
                    fseek(out_f, 0, SEEK_SET);
                    fwrite(h, 4, 24, out_f);
                }
                fprintf(stderr, "%s: %u bytes, %ux%u tiles, %zu features, %zu nodes, %zu edges, %zu strings, %zu infos, "
                        "%u exits, %zu addresses, %zu places\n", argv[1], out_pos, tx, ty, feat_count, nodes.n, edges.n,
                        names.n, infos.n, junc_n, addrs.n, places.n);
            }
        }
    }
    fclose(out_f);
    return 0;
}
