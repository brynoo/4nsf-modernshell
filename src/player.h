/* player - own music player: library from the SD card, queue, shuffle/repeat, cover art.
 * Platform-independent; the platform layer plays the sound (pp_* below: waveOut thread on the
 * unit, a silent clock in the Mac preview). */
#ifndef PLAYER_H
#define PLAYER_H

#include <stdint.h>

#define PL_MAX_TRACKS  3000
#define PL_MAX_ALBUMS  600
#define PL_MAX_ARTISTS 400
#define PL_COVER       200             /* now-playing cover, px */
#define PL_THUMB       44              /* list thumbnails, px */

typedef struct {
    char path[144];                    /* UTF-8 */
    char title[64], artist[48], album[48];
    short track;
    short album_id, artist_id;
} pl_track_t;

typedef struct {
    char name[48], artist[48];
    int first, count;                  /* tracks of the album: by_album[first .. first+count-1] */
    int cover_track;                   /* a track with embedded art, -1 none */
} pl_album_t;

typedef struct {
    char name[48];
    int albums, tracks;
} pl_artist_t;

typedef struct {
    /* library */
    int scanning;                      /* 1 while the card is read */
    int scanned_files;
    int track_count, album_count, artist_count;
    pl_track_t  *tracks;
    pl_album_t  *albums;               /* sorted by name */
    pl_artist_t *artists;              /* sorted by name */
    int *by_album;                     /* track indices: album, then track number */
    int *by_title;                     /* track indices: title */

    /* queue */
    int queue[PL_MAX_TRACKS];
    int queue_len, queue_pos;
    int shuffle, repeat;               /* repeat 0 off, 1 all, 2 one */

    /* now playing */
    int current;                       /* track index, -1 none */
    int playing;                       /* 1 playing, 0 paused/stopped */
    int position_ms, duration_ms;
    int has_cover;
    uint32_t cover[PL_COVER * PL_COVER];
    uint32_t tint;                     /* average colour of the cover, for the background */
    int error;                         /* last file could not be played */
} player_t;

extern player_t pl;

void player_init(void);
void player_scan_start(void);          /* (re)reads the library roots */
void player_tick(unsigned now_ms);     /* scanning in small steps, end of track, position */

/* playing */
void player_play_list(const int *tracks, int count, int start);  /* replaces the queue */
void player_play_album(int album, int start_in_album);
void player_play_all_shuffled(void);
void player_toggle(void);
void player_next(void);
void player_prev(void);                /* restarts the track if more than 3 s played */
void player_seek_fraction(float f);
void player_toggle_shuffle(void);
void player_cycle_repeat(void);
void player_resume_last(void);         /* continue the track that played when the unit went off */

/* thumbnails for lists: returns pixels (PL_THUMB^2) or NULL while not loaded; loads one per tick */
const uint32_t *player_thumb(int track);

/* cover of a track at any size (decodes now: call once and keep the pixels); 0 = ok */
int player_cover(int track, int size, uint32_t *out);

/* search: tracks, albums and artists whose name starts with or contains the text */
const char *player_track_line2(int track);   /* "Artist · Album" */

/* ---- platform: sound output ---- */
int  player_redraw_wanted(void);     /* 1 once after a cover thumbnail was loaded */
int  pp_open(const char *path);        /* starts playing the file, 0 = ok */
void pp_pause(int paused);
void pp_stop(void);
int  pp_seek(int ms);
int  pp_position_ms(void);
int  pp_duration_ms(void);
int  pp_ended(void);                   /* 1 once the file has finished */
void pp_bt_claim(int on);              /* the same for music from the phone */
void pp_hold_claim(int source);        /* keep the radio on us while paused: 0 SD, 4 phone, -1 no */
void pp_web_claim(int on);             /* the web radio runs */
void pp_car_claim(int source);         /* ask the car radio for its own source: 6 FM, 7 AM, 8 DAB; -1 no more */
void pp_claim_again(void);             /* repeat the running claim */
void pp_sound_claim(int on);           /* AppCom msg 29 so the radio switches to the unit */

/* ---- platform: library roots and the place for the index and resume files ---- */
extern const char *player_roots[];     /* NULL-terminated */
extern char player_data_dir[260];      /* our app folder, UTF-8 */

#endif
