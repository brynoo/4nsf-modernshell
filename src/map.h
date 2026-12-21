/* map - ModernShell's own map: the .msm file of map/build_nav.py, drawn with anti-aliasing,
 * plus routing (A*) and turn-by-turn guidance on its road graph. Platform independent. */
#ifndef MAP_H
#define MAP_H
#include <stdint.h>
#include "gfx.h"

/* ---- file */
int  map_load(const char *path);         /* 0 = ok; the whole file is kept in memory */
int  map_loaded(void);
int map_covers(double x, double y);      /* Mercator point inside the map file's area */
void map_center(double *x, double *y);   /* middle of the map's area (Mercator) */
void map_geo_to_merc(double lat, double lon, double *x, double *y);
void map_merc_to_geo(double x, double y, double *lat, double *lon);

/* ---- view: what part of the map is drawn where */
typedef struct {
    double cx, cy;                       /* map point (Web Mercator metres) at the focus */
    float  mpp;                          /* Mercator metres per pixel */
    float  heading;                      /* degrees, 0 = north up; the map turns so this points up */
    float  tilt;                         /* 0 flat .. 1 full 3D (looking ahead over the car) */
    int    x, y, w, h;                   /* screen rectangle */
    float  fx, fy;                       /* focus inside it, pixels from its top-left */
} map_view_t;

void map_draw(const map_view_t *v);
void map_set_light(int on);              /* day colours for the map (1) or night (0) */      /* ground, areas, water, roads; route if any */
int  map_to_screen(const map_view_t *v, double mx, double my, float *sx, float *sy);  /* 0 = not in the drawn depth */
float map_scale_at(const map_view_t *v, float sy);   /* 3D: size factor at that screen row (1 = at the focus) */
void map_from_screen(const map_view_t *v, float sx, float sy, double *mx, double *my);
void map_set_moving(int on);            /* 1 = pictures between two fixes: not kept for redraws */
int  map_incomplete(void);               /* the last drawing left out tiles that are not loaded yet: draw again */
unsigned map_last_draw_ms(void);
const char *map_draw_stats(void);       /* time per layer group of the last drawing (diagnostics) */

/* ---- routing and guidance */
enum { MAN_NONE, MAN_STRAIGHT, MAN_SLIGHT_LEFT, MAN_LEFT, MAN_SHARP_LEFT, MAN_SLIGHT_RIGHT, MAN_RIGHT,
       MAN_SHARP_RIGHT, MAN_UTURN, MAN_ROUNDABOUT, MAN_KEEP_LEFT, MAN_KEEP_RIGHT, MAN_ARRIVE,
       MAN_EXIT_LEFT, MAN_EXIT_RIGHT };
/* lane arrows (OSM turn:lanes), one byte per lane */
enum { LANE_LEFT = 1, LANE_SLIGHT_LEFT = 2, LANE_THROUGH = 4, LANE_SLIGHT_RIGHT = 8, LANE_RIGHT = 16,
       LANE_SHARP_LEFT = 32, LANE_SHARP_RIGHT = 64, LANE_UTURN = 128 };

typedef struct {
    int    active;                       /* a route is set */
    int    calculating;
    int    failed;                       /* no route found */
    double dest_x, dest_y;
    char   dest_name[64];
    /* guidance, updated by route_update() */
    int    on_route;
    int    next_type;                    /* MAN_* */
    int    next_exit;                    /* roundabout exit number */
    int    man_index;                    /* which manoeuvre of the route is next */
    int    next_m;                       /* metres to the next manoeuvre */
    char   next_street[64];              /* street after the manoeuvre */
    char   next_ref[24];                 /* its road number ("A 27", "B 75") */
    char   exit_ref[12];                 /* motorway exit number */
    char   sign[96];                     /* signposted destinations */
    char   sign_ref[32];                 /* road numbers on the sign */
    int    lane_count;                   /* 0 = no lane data */
    uint8_t lane_turn[12];               /* LANE_* per lane, left to right */
    uint16_t lane_use;                   /* bit n: lane n leads the right way */
    int    then_type;                    /* the one after, if close (CarPlay "dann") */
    int    left_m, left_s;               /* to the destination */
    char   current_street[64];
    char   current_ref[24];
    int    maxspeed;                     /* current road: km/h, 0 unknown, 255 no limit */
    int    motorway;                     /* on a motorway / trunk now */
    int    arrived;
    int    off_route;                    /* left it for good: the caller should compute a new one */
    int    reroutes;                     /* counted by the caller */
    double snap_x, snap_y;               /* the position moved onto the route line (valid while on_route) */
} route_t;

extern route_t route;

/* on a worker thread: computes a route aside (course: direction of travel in degrees, < 0 = standing),
 * then on the window thread route_adopt() follows it. route_abort(1) makes a running one give up. */
int  route_compute(double from_x, double from_y, float course, double dest_x, double dest_y, const char *name);
int  route_adopt(void);
void route_abort(int on);
int  route_to(double from_x, double from_y, double dest_x, double dest_y, const char *name);  /* 0 = ok */
void route_clear(void);
/* position (Mercator), speed km/h, course (degrees, < 0 unknown): moves along the route, sets
 * route.off_route when the car has left it; returns 1 if the guidance changed. heading_out: direction
 * of the road for a heading-up map (only set while on the route). */
int  route_update(double x, double y, int kmh, float course, float *heading_out);
/* metres along the route from the car to the point of it nearest (x, y); -1 if behind the car or
 * further than near_m from the route */
int  route_ahead(double x, double y, int near_m);
/* the road ahead without a route: follows the road the car is on. Call with every position; then metres along it to the
 * point of it nearest (x, y), -1 = not on our road ahead. */
void map_ahead_update(double x, double y, float course, int kmh);
int  map_ahead(double x, double y, int near_m);
/* closed roads, jams and roadworks for the next route_compute(): a point on the road, one further along in the direction
 * of travel (= the same when not known), how long the piece is, and the seconds it costs. Call while none is computed. */
typedef struct { double x, y, x2, y2; int length_m, closed, seconds; } route_avoid_t;
#define ROUTE_AVOID_MAX 16
void route_avoid_set(const route_avoid_t *a, int n);
/* options for the next route_compute(): no motorway, the thrifty way, another way than the current route */
#define ROUTE_NO_MOTORWAY 1
#define ROUTE_ECO         2
#define ROUTE_ALT         4
void route_opts_set(int opts);
/* the route computed but not adopted yet: seconds, metres (0 = there is one); or drop it */
int  route_pending(int *secs, int *metres);
void route_pending_drop(void);
int  route_pending_near(double x, double y, int near_m);   /* metres to the pending route, -1 = farther */
/* back to the route before the last route_adopt() (until the next search starts). 0 = ok */
int  route_revert(void);
/* points of the route from `from_m` metres ahead of the car on, one every step_m; returns how many */
int  route_sample(int from_m, int step_m, double *xy, int max);
/* learning how fast this driver gets on, per kind of road: call after every route_update with the
 * time; the factors (1000 = as assumed) are kept in the settings */
void route_learn(unsigned now_ms);
void route_factors_set(const int f[3]);
void route_factors_get(int f[3]);
/* rush hour: extra time per kind of road (same order as the factors), 1000 = none */
void route_rush_set(const int f[3]);
int  route_points(const double **xy);    /* the route's polyline (for drawing) */
int  map_maxspeed_near(double x, double y);  /* speed limit of the road nearest to a point, without a route */
/* move a position onto the nearest road, if one is within max_m metres; 1 = moved */
void map_snap_course(float course);      /* direction of travel for the next map_snap_road(), -1 = any: crossing roads are left out */
int  map_snap_road(double x, double y, double max_m, double *sx, double *sy);
/* search in the map itself (no internet): towns, "street [number] [postcode] [town]" in any order
 * after the street; extra = "postcode town" or the kind of place. Best first. */
typedef struct { char name[64], extra[64]; double x, y; float dist_m; int rank; } map_hit_t;
int  map_search(const char *text, double near_x, double near_y, map_hit_t *hits, int max_hits);

/* platform hook: milliseconds */
unsigned map_now_ms(void);
int map_route_progress(int *left_s);    /* of the running search: 0..1000 and the seconds left (-1 = cannot say) */
unsigned map_route_settled(void);       /* nodes the last route search visited (diagnostics) */
void map_cache_stats(unsigned *hits, unsigned *misses);   /* packed map: page cache hits and misses */
void map_thread_done(void);              /* a worker thread stops reading the map (its cache is reused) */

#endif
