/* shellsvc - the invisible duties of the stock SEAT shell (VwUserShell.exe), taken over by
 * ModernShell when it runs AS the shell (started by the watchdog with -ShellMode).
 *
 * Source of every rule: 4nsf-devkit docs/system/user-shell.md (§4 priority manager, §5.1 power
 * rules, §6 messages, §10 how to reimplement). Platform-neutral: the platform layer feeds car
 * data and AppCom messages in and sends the datagrams this module builds.
 *
 * Not in here yet: the sound manager -> radio (msg 29 table and the source-change state
 * machine in shared memory), see docs/architecture.md. */
#ifndef SHELLSVC_H
#define SHELLSVC_H

#include "ui.h"

/* priority flags of the stock shell; the lowest set index owns the screen (user-shell.md §4) */
enum { P_ISI, P_IC, P_PIN, P_SRH, P_OPS, P_CAR, P_OC, P_IS, P_HMI, P_FE, P_WM, P_RHM, P_TA, P_AO, P_COUNT };

#define STANDBY_COUNTDOWN_MS 30000
#define KEY_COUNTDOWN_MS     8000

enum { SB_IGNITION, SB_BATTERY, SB_POWER_LOST, SB_KEY };            /* why the countdown runs */
enum { OV_NONE, OV_STANDBY, OV_PARK, OV_DOORS, OV_CLOCK, OV_FUEL }; /* what lies over the screen */

typedef struct {
    int active;                      /* 1 = we are the shell (no VwUserShell running) */
    int flags[P_COUNT];
    int winner;                      /* last sent msg 31 value */
    /* power (user-shell.md §5.1) */
    int goodbye_shown;               /* countdown already shown for this stop (var 16067) */
    int standby_running;             /* countdown on screen (var 16065) */
    unsigned standby_end_ms;
    int suspend_pending;             /* suspend requested: platform suspends after 800 ms */
    unsigned suspend_at_ms;
    int resume_step;                 /* after resume: 1 = msg 37(0) sent, waiting 1 s for 37(4) */
    unsigned resume_at_ms;
    /* last values sent to other programs */
    int last_docked, last_ignition, last_temp_tenths, last_doors;
    unsigned last_tick_ms;
    /* battery (user-shell.md §5.1: warnings at 10 / 5 / 2 %, only on battery; at 2 % the
     * 30 s countdown, then suspend). Set by the platform: percent -1 = not known */
    int battery_percent, on_battery;
    int battery_warned;              /* lowest threshold already warned about (100 = none) */
    int standby_why;                 /* SB_* of the running countdown */
    int had_power;                   /* has been on external power since the last power-lost countdown */
    /* power key (user-shell.md §5.1) */
    int clock_on;                    /* "HMI off": only clock and temperature */
    int key_down;
    unsigned key_ms, resumed_ms;
    /* low fuel: asked once per start of the car */
    int fuel_asked;
    unsigned fuel_end_ms;
} shell_t;

extern shell_t shell;

void shell_init(int active);
void shell_tick(unsigned now_ms);    /* about twice a second, with ui.car / ui.phone_state current */
void shell_standby_cancel(void);     /* user tapped "Anlassen" on the countdown */
void shell_standby_now(void);        /* user tapped "Standby" */
int  shell_standby_seconds_left(void);
int  shell_door_overlay(void);       /* 1 = draw the door picture (doors open, P_CAR set) */
int  shell_overlay(void);            /* OV_* */
void shell_power_key(int down, unsigned now_ms);
void shell_clock_off(void);          /* a tap ends the clock */
void shell_fuel_done(void);          /* the fuel note was answered */

/* AppCom datagram with [msg, [ints...]] or [msg, [ints..., string]]; returns its length */
int  shell_encode(unsigned char *out, int size, int own_port, int msg, const int *v, int n, const char *text);

/* ---- platform ---- */
enum { G_SETTINGS, G_TEMPERATURE, G_BLUETOOTH, G_VOLUME, G_BROADCAST, G_NAV_BT_MP, G_PHONE_APP, G_MEDIA_PLAYER };
void shp_send(int group, const unsigned char *datagram, int length);
void shp_power_off(void);            /* the same call with POWER_STATE_OFF (PowerOff.exe of the unit) */
void shp_suspend(void);              /* SetSystemPowerState(NULL, POWER_STATE_SUSPEND, POWER_FORCE) */

#endif
