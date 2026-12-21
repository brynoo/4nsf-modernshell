/* carradio - the car's own radio (FM, AM, DAB) on our screen: what it plays, its 12 stored stations, next, previous,
 * tuning. Everything goes through the vehicle block that VwCommunicationExe fills (BAP device 0x31; devkit
 * bap-functions.md §4, docs/architecture.md). Reading is plain; the remote control is rebuilt from that program's own
 * code (0x35ab4) and NOT yet proven in the car. Tested on a made-up block by test/carradio_test.c. */
#ifndef CARRADIO_H
#define CARRADIO_H

enum { CR_FM = 1, CR_AM = 2, CR_DAB = 3, CR_CD = 6, CR_UNIT = 0x0F };
enum { CR_SELECT = 0, CR_NEXT, CR_PREV, CR_STEP_UP = 5, CR_STEP_DOWN, CR_SCAN, CR_STOP = 0xFF };

#define CR_STATIONS 12

typedef struct {
    int linked;                          /* the radio answers */
    int source;                          /* CR_*, 0 = not known */
    char place[16];                      /* "98,5 MHz", "" = none */
    char line[3][72];                    /* station / title / artist as the radio sends them */
    char text[200];                      /* radio text */
    int count;                           /* stored stations with a name */
    struct { int pos; char name[72]; } station[CR_STATIONS];
    int has_list;                        /* the radio told its sources: has[] is right */
    unsigned char has[32];
} carradio_t;
extern carradio_t car_radio;

int  carradio_tick(unsigned now_ms);     /* twice a second; 1 = something visible changed */
int  carradio_tuner(void);               /* 1 = FM, AM or DAB is playing */
int  carradio_command(int command, int position, unsigned now_ms);   /* CR_SELECT: position of the station; 0 = not possible now */
#endif
