/* player - see player.h */
#include "player.h"
#include "media.h"
#include "platform_file.h"
#include "platform_file.h"
#include "gfx.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

player_t pl;

static pl_track_t  track_store[PL_MAX_TRACKS];
static pl_album_t  album_store[PL_MAX_ALBUMS];
static pl_artist_t artist_store[PL_MAX_ARTISTS];
static int by_album_store[PL_MAX_TRACKS], by_title_store[PL_MAX_TRACKS];

static const char *UNKNOWN_ALBUM = "Unbekanntes Album";
static const char *UNKNOWN_ARTIST = "Unbekannter Interpret";

static void copy(char *dst, size_t size, const char *src)
{
    if (!src) src = "";
    strncpy(dst, src, size - 1);
    dst[size - 1] = 0;
    /* do not leave half a UTF-8 character at the end */
    {
        size_t n = strlen(dst);
        while (n && ((unsigned char)dst[n - 1] & 0xC0) == 0x80) n--;
        if (n && ((unsigned char)dst[n - 1] & 0xC0) == 0xC0) {
            size_t need = ((unsigned char)dst[n - 1] & 0xE0) == 0xC0 ? 2 : ((unsigned char)dst[n - 1] & 0xF0) == 0xE0 ? 3 : 4;
            if (strlen(dst) - (n - 1) < need) dst[n - 1] = 0;
        }
    }
}

/* case-insensitive compare for sorting (ASCII only; umlauts sort after z, good enough) */
static int ci_cmp(const char *a, const char *b)
{
    if (!strncmp(a, "The ", 4)) a += 4;
    if (!strncmp(b, "The ", 4)) b += 4;
    for (;; a++, b++) {
        int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b);
        if (x != y || !x) return x - y;
    }
}

/* ---------------------------------------------------------------- index cache */

/* the index keeps the tags of every file, so a restart needs no file reads:
 * lines "path\ttitle\tartist\talbum\ttrack" */
static pl_track_t *old_tracks;
static int old_count;

static int path_cmp(const void *a, const void *b)
{
    return strcmp(((const pl_track_t *)a)->path, ((const pl_track_t *)b)->path);
}

static void data_path(char *out, size_t size, const char *file)
{
    snprintf(out, size, "%s%s", player_data_dir, file);
}

static void load_index(void)
{
    char path[300], line[400];
    FILE *f;
    data_path(path, sizeof path, "library.idx");
    f = plat_fopen(path);
    pl.track_count = 0;
    if (!f) return;
    while (pl.track_count < PL_MAX_TRACKS && fgets(line, sizeof line, f)) {
        char *field[5];
        int k = 0;
        char *p = line;
        pl_track_t *t = &track_store[pl.track_count];
        line[strcspn(line, "\r\n")] = 0;
        field[k++] = p;
        while (k < 5 && (p = strchr(p, '\t'))) { *p++ = 0; field[k++] = p; }
        if (k < 5) continue;
        memset(t, 0, sizeof *t);
        copy(t->path, sizeof t->path, field[0]);
        copy(t->title, sizeof t->title, field[1]);
        copy(t->artist, sizeof t->artist, field[2]);
        copy(t->album, sizeof t->album, field[3]);
        t->track = (short)atoi(field[4]);
        pl.track_count++;
    }
    fclose(f);
}

static void save_index(void)
{
    char path[300];
    FILE *f;
    int k;
    data_path(path, sizeof path, "library.idx");
    f = fopen(path, "wb");             /* our own folder: plain ASCII path */
    if (!f) return;
    for (k = 0; k < pl.track_count; k++) {
        const pl_track_t *t = &track_store[k];
        fprintf(f, "%s\t%s\t%s\t%s\t%d\n", t->path, t->title, t->artist, t->album, t->track);
    }
    fclose(f);
}

/* ---------------------------------------------------------------- grouping */

static int cmp_album_order(const void *a, const void *b)
{
    const pl_track_t *x = &track_store[*(const int *)a], *y = &track_store[*(const int *)b];
    int c = ci_cmp(x->album, y->album);
    if (c) return c;
    c = ci_cmp(x->artist, y->artist);
    if (c && strcmp(x->album, UNKNOWN_ALBUM)) c = 0;   /* one album, several artists: keep together */
    if (c) return c;
    if (x->track != y->track) return x->track - y->track;
    return ci_cmp(x->title, y->title);
}

static int cmp_title_order(const void *a, const void *b)
{
    return ci_cmp(track_store[*(const int *)a].title, track_store[*(const int *)b].title);
}

static int cmp_artist(const void *a, const void *b)
{
    return ci_cmp(((const pl_artist_t *)a)->name, ((const pl_artist_t *)b)->name);
}

static void build_groups(void)
{
    int k;
    for (k = 0; k < pl.track_count; k++) by_album_store[k] = by_title_store[k] = k;
    qsort(by_album_store, pl.track_count, sizeof(int), cmp_album_order);
    qsort(by_title_store, pl.track_count, sizeof(int), cmp_title_order);

    pl.album_count = 0;
    for (k = 0; k < pl.track_count; k++) {
        pl_track_t *t = &track_store[by_album_store[k]];
        pl_album_t *a = pl.album_count ? &album_store[pl.album_count - 1] : NULL;
        if (!a || ci_cmp(a->name, t->album) || (!strcmp(t->album, UNKNOWN_ALBUM) && ci_cmp(a->artist, t->artist))) {
            if (pl.album_count >= PL_MAX_ALBUMS) break;
            a = &album_store[pl.album_count++];
            copy(a->name, sizeof a->name, t->album);
            copy(a->artist, sizeof a->artist, t->artist);
            a->first = k; a->count = 0; a->cover_track = -1;
        } else if (ci_cmp(a->artist, t->artist))
            copy(a->artist, sizeof a->artist, "Verschiedene Interpreten");
        a->count++;
        t->album_id = (short)(pl.album_count - 1);
        if (a->cover_track < 0) a->cover_track = by_album_store[k];
    }

    pl.artist_count = 0;
    for (k = 0; k < pl.track_count; k++) {
        pl_track_t *t = &track_store[k];
        int j;
        for (j = 0; j < pl.artist_count; j++)
            if (!ci_cmp(artist_store[j].name, t->artist)) break;
        if (j == pl.artist_count) {
            if (pl.artist_count >= PL_MAX_ARTISTS) continue;
            memset(&artist_store[j], 0, sizeof artist_store[j]);
            copy(artist_store[j].name, sizeof artist_store[j].name, t->artist);
            pl.artist_count++;
        }
        artist_store[j].tracks++;
    }
    qsort(artist_store, pl.artist_count, sizeof artist_store[0], cmp_artist);
    for (k = 0; k < pl.artist_count; k++) {
        int j, n = 0;
        for (j = 0; j < pl.album_count; j++) n += !ci_cmp(album_store[j].artist, artist_store[k].name);
        artist_store[k].albums = n;
    }
    for (k = 0; k < pl.track_count; k++) {
        int j;
        for (j = 0; j < pl.artist_count; j++)
            if (!ci_cmp(artist_store[j].name, track_store[k].artist)) { track_store[k].artist_id = (short)j; break; }
    }
}

/* ---------------------------------------------------------------- scanning */

#define MAX_DIRS 256
static char dir_stack[MAX_DIRS][144];
static int dir_count;
static int new_count;
static pl_track_t *new_tracks;          /* the scan writes here, then swaps */
static pl_track_t scan_store[PL_MAX_TRACKS];

static int is_audio(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcmp(dot, ".mp3") || !strcmp(dot, ".MP3") || !strcmp(dot, ".Mp3"));
}

static void title_from_name(const char *path, char *out, size_t size)
{
    const char *s = strrchr(path, '\\'), *t = strrchr(path, '/');
    const char *base = s > t ? s + 1 : t ? t + 1 : path;
    char *dot;
    copy(out, size, base);
    dot = strrchr(out, '.');
    if (dot) *dot = 0;
}

typedef struct { const char *dir; } scan_ctx_t;

static void on_entry(void *ctx, const char *name, int is_dir)
{
    char path[144];
    const char *dir = ((scan_ctx_t *)ctx)->dir;
    if (name[0] == '.') return;
    if ((int)(strlen(dir) + strlen(name) + 2) >= (int)sizeof path) return;
    snprintf(path, sizeof path, "%s\\%s", dir, name);
    if (is_dir) {
        if (dir_count < MAX_DIRS) strcpy(dir_stack[dir_count++], path);
    } else if (is_audio(name) && new_count < PL_MAX_TRACKS) {
        pl_track_t *t = &new_tracks[new_count++];
        memset(t, 0, sizeof *t);
        copy(t->path, sizeof t->path, path);
        t->track = -1;                  /* tags not read yet */
    }
}

void player_scan_start(void)
{
    int k;
    if (pl.scanning) return;
    /* the old list answers tag look-ups for files that did not change */
    old_tracks = track_store;
    old_count = pl.track_count;
    qsort(track_store, pl.track_count, sizeof track_store[0], path_cmp);
    new_tracks = scan_store;
    new_count = 0;
    dir_count = 0;
    for (k = 0; player_roots[k] && dir_count < MAX_DIRS; k++)
        strcpy(dir_stack[dir_count++], player_roots[k]);
    pl.scanning = 1;
    pl.scanned_files = 0;
    plat_log("music scan start: %d folders (%s ...)", dir_count, dir_count ? dir_stack[0] : "-");
}

static int tags_done;

static void scan_step(void)
{
    int budget = 12;                    /* directory listings or tag reads per tick */
    while (budget-- > 0 && dir_count > 0) {
        scan_ctx_t c;
        char dir[144];
        strcpy(dir, dir_stack[--dir_count]);
        c.dir = dir;
        if (plat_list_dir(dir, on_entry, &c) != 0) plat_log("music scan: cannot read %s", dir);
    }
    if (dir_count > 0) return;

    /* tags: from the old index where possible, else read the file (slow on the unit) */
    budget = 8;
    while (tags_done < new_count && budget > 0) {
        pl_track_t *t = &new_tracks[tags_done];
        pl_track_t *old = old_count ? bsearch(t, old_tracks, old_count, sizeof *t, path_cmp) : NULL;
        if (old) {
            *t = *old;
        } else {
            media_tags_t tags;
            budget--;
            {
                int rc = media_read_tags(t->path, &tags);
                if (tags_done < 10)
                    plat_log("tags %s: rc %d title \"%s\" artist \"%s\" album \"%s\"", t->path, rc,
                             rc ? "" : tags.title, rc ? "" : tags.artist, rc ? "" : tags.album);
                if (rc) memset(&tags, 0, sizeof tags);
            }
            if (tags.title[0] || tags.artist[0] || tags.album[0]) {
                copy(t->title, sizeof t->title, tags.title);
                copy(t->artist, sizeof t->artist, tags.artist);
                copy(t->album, sizeof t->album, tags.album);
                t->track = (short)tags.track;
            }
            if (!t->title[0]) title_from_name(t->path, t->title, sizeof t->title);
            if (!t->artist[0]) copy(t->artist, sizeof t->artist, UNKNOWN_ARTIST);
            if (!t->album[0]) copy(t->album, sizeof t->album, UNKNOWN_ALBUM);
            if (t->track < 0) t->track = 0;
        }
        tags_done++;
        pl.scanned_files = tags_done;
    }
    if (tags_done < new_count) return;

    /* finished: take over the new list, keep the current track */
    {
        char current_path[144] = "";
        int k;
        if (pl.current >= 0) strcpy(current_path, track_store[pl.current].path);
        memcpy(track_store, new_tracks, new_count * sizeof *new_tracks);
        pl.track_count = new_count;
        build_groups();
        pl.current = -1;
        for (k = 0; k < pl.track_count && current_path[0]; k++)
            if (!strcmp(track_store[k].path, current_path)) pl.current = k;
        /* a queue with old indices is no longer valid */
        if (pl.current >= 0) { pl.queue[0] = pl.current; pl.queue_len = 1; pl.queue_pos = 0; }
        else pl.queue_len = 0;
        save_index();
    }
    pl.scanning = 0;
    tags_done = 0;
    plat_log("music scan done: %d tracks, %d albums, %d artists", pl.track_count, pl.album_count, pl.artist_count);
}

/* ---------------------------------------------------------------- cover and thumbnails */

#define THUMBS 20
static struct { int track; unsigned used; int state; uint32_t px[PL_THUMB * PL_THUMB]; } thumbs[THUMBS];
static unsigned thumb_clock;

static void load_cover(void)
{
    media_tags_t tags;
    pl.has_cover = 0;
    if (pl.current < 0) return;
    if (!media_read_tags(track_store[pl.current].path, &tags) && tags.cover_length > 0 &&
        !media_cover_from_file(track_store[pl.current].path, &tags, PL_COVER, pl.cover)) {
        pl.has_cover = 1;
        pl.tint = gfx_average(pl.cover, PL_COVER * PL_COVER);
    }
}

int player_cover(int track, int size, uint32_t *out)
{
    media_tags_t tags;
    if (track < 0 || track >= pl.track_count) return -1;
    if (media_read_tags(track_store[track].path, &tags) || tags.cover_length <= 0) return -1;
    return media_cover_from_file(track_store[track].path, &tags, size, out);
}

const uint32_t *player_thumb(int track)
{
    int k, free_slot = -1, oldest = 0;
    if (track < 0 || track >= pl.track_count) return NULL;
    for (k = 0; k < THUMBS; k++) {
        if (thumbs[k].state && thumbs[k].track == track) {
            thumbs[k].used = ++thumb_clock;
            return thumbs[k].state == 2 ? thumbs[k].px : NULL;
        }
        if (!thumbs[k].state && free_slot < 0) free_slot = k;
        if (thumbs[k].used < thumbs[oldest].used) oldest = k;
    }
    k = free_slot >= 0 ? free_slot : oldest;
    thumbs[k].track = track;
    thumbs[k].state = 1;               /* pending: loaded in player_tick */
    thumbs[k].used = ++thumb_clock;
    return NULL;
}

static int thumb_loaded;
static int stream_open;                  /* the current track is opened in the audio output */

int player_redraw_wanted(void)
{
    int r = thumb_loaded;
    thumb_loaded = 0;
    return r;
}

static void thumb_step(void)
{
    int k, best = -1;
    for (k = 0; k < THUMBS; k++)
        if (thumbs[k].state == 1 && (best < 0 || thumbs[k].used > thumbs[best].used)) best = k;
    if (best >= 0) {
        media_tags_t tags;
        const char *path = track_store[thumbs[best].track].path;
        if (!media_read_tags(path, &tags) && tags.cover_length > 0 &&
            !media_cover_from_file(path, &tags, PL_THUMB, thumbs[best].px)) {
            thumbs[best].state = 2;
            thumb_loaded = 1;           /* the list has to be drawn again */
        }
        else
            thumbs[best].state = 3;     /* no picture: the list draws a placeholder */
    }
}

/* ---------------------------------------------------------------- resume */

static unsigned last_save_ms;

static void save_resume(void)
{
    char path[300];
    FILE *f;
    if (pl.current < 0) return;
    data_path(path, sizeof path, "resume.txt");
    f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "%s\n%d\n%d %d\n", track_store[pl.current].path, pl.position_ms, pl.shuffle, pl.repeat);
    fclose(f);
}

void player_resume_last(void)
{
    char path[300], line[200];
    FILE *f;
    int pos = 0, k;
    data_path(path, sizeof path, "resume.txt");
    if (!(f = plat_fopen(path))) return;
    if (fgets(line, sizeof line, f)) {
        char num[32];
        line[strcspn(line, "\r\n")] = 0;
        if (fgets(num, sizeof num, f)) pos = atoi(num);
        if (fgets(num, sizeof num, f)) sscanf(num, "%d %d", &pl.shuffle, &pl.repeat);
        for (k = 0; k < pl.track_count; k++)
            if (!strcmp(track_store[k].path, line)) {
                player_play_album(track_store[k].album_id, -1);
                for (; pl.queue_pos < pl.queue_len && pl.queue[pl.queue_pos] != k; pl.queue_pos++) ;
                if (pl.queue_pos >= pl.queue_len) pl.queue_pos = 0;
                break;
            }
    }
    fclose(f);
    if (pl.queue_len) {
        int q = pl.queue_pos;
        pl.current = pl.queue[q];
        load_cover();
        if (!pp_open(track_store[pl.current].path)) {
            stream_open = 1;
            pp_seek(pos);
            pp_pause(1);                 /* do not blast music right after the start: wait for Play */
            pl.playing = 0;
            pl.position_ms = pos;
            pl.duration_ms = pp_duration_ms();
        }
    }
}

/* ---------------------------------------------------------------- playing */

static void start_current(void)
{
    pl.error = 0;
    if (pl.queue_pos < 0 || pl.queue_pos >= pl.queue_len) { pl.current = -1; return; }
    pl.current = pl.queue[pl.queue_pos];
    load_cover();
    plat_log("play %d/%d: %s", pl.queue_pos + 1, pl.queue_len, track_store[pl.current].path);
    if (pp_open(track_store[pl.current].path)) {
        plat_log("play: file could not be opened or decoded");
        pl.error = 1;
        pl.playing = 0;
        stream_open = 0;
        return;
    }
    stream_open = 1;
    pl.playing = 1;
    pl.position_ms = 0;
    pl.duration_ms = pp_duration_ms();
    pp_sound_claim(1);
    save_resume();
}

static void shuffle_queue(int keep_first)
{
    int k;
    for (k = pl.queue_len - 1; k > (keep_first ? 1 : 0); k--) {
        int lo = keep_first ? 1 : 0;
        int j = lo + rand() % (k - lo + 1), t = pl.queue[k];
        pl.queue[k] = pl.queue[j]; pl.queue[j] = t;
    }
}

void player_play_list(const int *tracks, int count, int start)
{
    int k;
    if (!tracks || count <= 0) return;
    if (count > PL_MAX_TRACKS) count = PL_MAX_TRACKS;
    for (k = 0; k < count; k++) pl.queue[k] = tracks[k];
    pl.queue_len = count;
    pl.queue_pos = start >= 0 && start < count ? start : 0;
    if (pl.shuffle) {
        int t = pl.queue[0]; pl.queue[0] = pl.queue[pl.queue_pos]; pl.queue[pl.queue_pos] = t;
        pl.queue_pos = 0;
        shuffle_queue(1);
    }
    if (start >= 0) start_current();
}

void player_play_album(int album, int start_in_album)
{
    if (album < 0 || album >= pl.album_count) return;
    player_play_list(by_album_store + album_store[album].first, album_store[album].count, start_in_album);
}

void player_play_all_shuffled(void)
{
    pl.shuffle = 1;
    player_play_list(by_title_store, pl.track_count, rand() % (pl.track_count ? pl.track_count : 1));
}

void player_toggle(void)
{
    if (pl.current < 0) {
        if (pl.track_count) player_play_list(by_album_store, pl.track_count, 0);
        return;
    }
    if (!pl.playing && !stream_open) {      /* list played to the end: Play starts it again */
        pl.queue_pos = 0;
        start_current();
        return;
    }
    pl.playing = !pl.playing;
    pp_pause(!pl.playing);
    pp_sound_claim(pl.playing);
    save_resume();
}

void player_next(void)
{
    if (!pl.queue_len) return;
    if (pl.queue_pos + 1 < pl.queue_len) pl.queue_pos++;
    else if (pl.repeat == 1) { pl.queue_pos = 0; if (pl.shuffle) shuffle_queue(0); }
    else { pp_stop(); stream_open = 0; pl.playing = 0; pp_sound_claim(0); return; }
    start_current();
}

void player_prev(void)
{
    if (!pl.queue_len) return;
    if (pp_position_ms() > 3000 || pl.queue_pos == 0) { pp_seek(0); pl.position_ms = 0; return; }
    pl.queue_pos--;
    start_current();
}

void player_seek_fraction(float f)
{
    if (pl.current < 0 || pl.duration_ms <= 0) return;
    if (f < 0) f = 0;
    if (f > 0.99f) f = 0.99f;
    pp_seek((int)(f * pl.duration_ms));
    pl.position_ms = (int)(f * pl.duration_ms);
}

void player_toggle_shuffle(void)
{
    pl.shuffle = !pl.shuffle;
    if (pl.shuffle && pl.queue_len > 1) {
        int t = pl.queue[0]; pl.queue[0] = pl.queue[pl.queue_pos]; pl.queue[pl.queue_pos] = t;
        pl.queue_pos = 0;
        shuffle_queue(1);
    }
}

void player_cycle_repeat(void) { pl.repeat = (pl.repeat + 1) % 3; }

const char *player_track_line2(int track)
{
    static char line[110];
    if (track < 0 || track >= pl.track_count) return "";
    snprintf(line, sizeof line, "%s \xC2\xB7 %s", track_store[track].artist, track_store[track].album);
    return line;
}

/* ---------------------------------------------------------------- tick */

void player_tick(unsigned now)
{
    if (pl.scanning) scan_step();
    thumb_step();
    if (pl.current >= 0) {
        pl.position_ms = pp_position_ms();
        if (pp_duration_ms() > 0) pl.duration_ms = pp_duration_ms();
        if (pl.playing && pp_ended()) {
            if (pl.repeat == 2) start_current();
            else player_next();
        }
        if (pl.playing && now - last_save_ms > 60000) { save_resume(); last_save_ms = now; }
    }
}

void player_init(void)
{
    memset(&pl, 0, sizeof pl);
    pl.tracks = track_store;
    pl.albums = album_store;
    pl.artists = artist_store;
    pl.by_album = by_album_store;
    pl.by_title = by_title_store;
    pl.current = -1;
    load_index();
    build_groups();
}
