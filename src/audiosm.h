/* audiosm - the sound manager of the stock shell, rebuilt (docs/architecture.md).
 *
 * Programs claim the car's speakers with AppCom message 29 [prio, type, released, audioSource,
 * extra] sent to "VwUserShell". The winner (lowest prio among the claimed entries) is mapped to
 * a radio source + channel, and the source-change state machine in the vehicle shared memory
 * (control block 0x6060) gets its first push. VwCommunicationExe runs everything after that.
 *
 * Platform-neutral: works on a byte pointer to the 0x61B0-byte block; the platform locks the
 * named mutexes and sets the events. */
#ifndef AUDIOSM_H
#define AUDIOSM_H

#include <stdint.h>

enum { SND_PHONE = 0, SND_VOICE = 1, SND_ADVICE = 2, SND_MEDIA = 3, SND_NONE = 4 };

void audiosm_init(uint8_t *shared_memory);        /* NULL = no car data: claims only tracked */
void audiosm_claim(int prio, int type, int released, int audio_source, int extra);
void audiosm_tick(void);                          /* about twice a second: retries a waiting request */
int  audiosm_datagram(const uint8_t *d, int n);   /* msg 29 in an AppCom datagram -> audiosm_claim; 1 if it was one */
int  audiosm_winner(void);                        /* type of the winner, SND_NONE if nobody */
int  audiosm_state(void);
/* for the log: machine state, radio source / channel (-1 = not valid), radio ready */
void audiosm_debug(int *state, int *src, int *ch, int *ready);                         /* state of the source-change machine, -1 unknown */

/* for carradio.c: the block itself (NULL = none; change it only under asp_lock_bap), and "id has changed" */
uint8_t *audiosm_block(void);
void audiosm_notify(int id);

/* low level, also used by the tests */
void audiosm_request(int src, int ch, int flag);  /* 0x37938 */
void audiosm_map(int type, int audio_source, int *src, int *ch);

/* ---- platform ---- */
void asp_lock_bap(void);                          /* "BapAllMutex" */
void asp_unlock_bap(void);
void asp_lock_notify(void);                       /* "NotificationsMutex" */
void asp_unlock_notify(void);
void asp_set_event(int channel);                  /* SetEvent(CAN_DATA_EVENT<channel>) */
uint32_t asp_tick(void);                          /* GetTickCount() */
void asp_wave_master(int on);                     /* waveOutSetVolume(0, on ? 0xFFFFFFFF : 0) */

#endif
