/* voice - spoken prompts from pre-recorded files (voice/<id>.mp3, made by voice/make_voice.py),
 * and the fixed speed cameras (blitzer.bin, made by map/pack_cameras.py).
 *
 * Prompts are queued and played one after another by the platform (vp_*): on the unit on a
 * waveOut stream of their own, with the radio's announcement channel claimed like the stock
 * navigation does (AppCom 29, type 2 = navigation advice), and the own music lowered meanwhile. */
#ifndef VOICE_H
#define VOICE_H

void voice_init(const char *dir);          /* folder with the .mp3 files, ending in a separator */
int  voice_available(void);                /* the folder has prompts */
int  voice_have(const char *id);           /* that prompt exists */
/* queue a prompt; urgent = drop what is still waiting (a newer instruction makes it stale).
 * id "start" with variants start_1..start_9: voice_say_any picks one of them at random. */
void voice_say(const char *id, int urgent);
void voice_say_any(const char *base, int urgent);
void voice_tick(void);                     /* starts the next prompt when the last one is done */
int  voice_busy(void);

/* platform: play one file (0 = started), still playing? */
int  vp_play(const char *path);
int  vp_busy(void);

/* ---- fixed speed cameras */
typedef struct { double lat, lon; int maxspeed; int direction; } camera_t;
int  cam_load(const char *path);           /* 0 = loaded */
int  cam_count(void);
int  cam_near(double lat, double lon, double radius_m, camera_t *out, int max);

#endif
