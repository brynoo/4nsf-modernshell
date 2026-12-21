/* radiosrc - what our music does when the driver changes the source on the car radio.
 *
 * The radio is the master (devkit media-audio.md §4): when it switches to the docked unit (source 0x0F) the stock
 * MediaPlayer answers with a sound claim (AppCom 29), and only then does the shell ask for audio channel 4. Nobody
 * answered after the media player was no longer started: the radio sat on us without a channel ("no media").
 * Plain C, tested by test/radiosrc_test.c. */
#ifndef RADIOSRC_H
#define RADIOSRC_H

enum { RS_START = 1,      /* the radio chose us and nothing plays: start the last source */
       RS_PAUSE = 2,      /* the radio went to something else: pause */
       RS_AGAIN = 4 };    /* the radio is on us but gave no music channel: claim once more */

typedef struct {
    int src, ch;          /* what the radio reports, -1 = unknown */
    int ready;            /* radio link up */
    int playing;          /* SD card or phone music runs */
    int busy;             /* call, voice dialog or an announcement has the channel */
} radiosrc_in_t;

int radiosrc_tick(const radiosrc_in_t *in, unsigned now_ms);   /* RS_* bits */
int radiosrc_hold(void);  /* keep the claim, also while paused: the radio is on us */
int radiosrc_away(void);  /* the driver listens to something else: no claim until music is started again */
void radiosrc_reset(void);
#endif
