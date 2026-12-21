/* shellsvc - see shellsvc.h. Rules from 4nsf-devkit docs/system/user-shell.md. */
#include "shellsvc.h"

#include <string.h>

#define OWN_PORT 27017               /* in shell mode we take the stock shell's AppCom port */

shell_t shell;

static void put32(unsigned char *p, int v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

/* header {0, own port}, List(2) { Int msg, payload }. Payload: n == -1 -> bare Int v[0];
 * else List(n [+1]) { Int..., Binary text }. Text = UTF-8 without terminator (appcom.md §3) */
int shell_encode(unsigned char *out, int size, int own_port, int msg, const int *v, int n, const char *text)
{
    int len = 0, k, tl = text ? (int)strlen(text) : 0;
    if (n == -1) {
        if (size < 32) return 0;
        put32(out, 0); put32(out + 4, own_port);
        put32(out + 8, 4); put32(out + 12, 2);
        put32(out + 16, 8); put32(out + 20, msg);
        put32(out + 24, 8); put32(out + 28, v[0]);
        return 32;
    }
    int need = 8 + 8 + 8 + 8 + 8 * n + (text ? 8 + ((tl + 3) & ~3) : 0);
    if (need > size) return 0;
    put32(out + len, 0); put32(out + len + 4, own_port); len += 8;
    put32(out + len, 4); put32(out + len + 4, 2); len += 8;            /* List(2) */
    put32(out + len, 8); put32(out + len + 4, msg); len += 8;          /* Int msg */
    put32(out + len, 4); put32(out + len + 4, n + (text ? 1 : 0)); len += 8;
    for (k = 0; k < n; k++) { put32(out + len, 8); put32(out + len + 4, v[k]); len += 8; }
    if (text) {
        put32(out + len, 6); put32(out + len + 4, tl); len += 8;
        memset(out + len, 0, (tl + 3) & ~3);
        memcpy(out + len, text, tl);
        len += (tl + 3) & ~3;
    }
    return len;
}

static void send_ints(int group, int msg, const int *v, int n, const char *text)
{
    unsigned char d[256];
    int len = shell_encode(d, sizeof d, OWN_PORT, msg, v, n, text);
    if (len) shp_send(group, d, len);
}

static void send_int(int group, int msg, int value) { send_ints(group, msg, &value, -1, NULL); }

static void send38(int phase) { int v[3] = { 0, phase, 0 }; send_ints(G_SETTINGS, 38, v, 3, NULL); }

void shell_init(int active)
{
    memset(&shell, 0, sizeof shell);
    shell.active = active;
    shell.flags[P_AO] = 1;           /* always set: the default owner */
    shell.winner = -1;
    shell.last_docked = shell.last_ignition = shell.last_doors = -1;
    shell.last_temp_tenths = -10000;
    shell.battery_percent = -1;
    shell.battery_warned = 100;
}

static void priorities(void)
{
    int k, w = P_AO;
    for (k = 0; k < P_COUNT; k++)
        if (shell.flags[k]) { w = k; break; }
    if (w != shell.winner) {
        shell.winner = w;
        send_int(G_SETTINGS, 31, w);     /* "shell overlay state" for every other app */
    }
}

static int in_call(void) { return phone_in_call(); }

static void start_suspend(unsigned now)
{
    shell.standby_running = 0;
    send38(2);
    { int zero = 0; send_ints(G_SETTINGS, 36, &zero, 1, "VwUserShell"); }
    shell.suspend_pending = 1;
    shell.suspend_at_ms = now + 800;
}

static void countdown(int why, unsigned now, unsigned ms)
{
    shell.standby_running = 1;
    shell.standby_why = why;
    shell.standby_end_ms = now + ms;
}

void shell_standby_cancel(void)
{
    if (!shell.standby_running) return;
    shell.standby_running = 0;       /* goodbye_shown stays 1: not again until the next start */
    send38(1);
}

void shell_standby_now(void)
{
    if (shell.standby_running) start_suspend(shell.last_tick_ms);
}

int shell_standby_seconds_left(void)
{
    int ms = (int)(shell.standby_end_ms - shell.last_tick_ms);
    return shell.standby_running ? (ms > 0 ? (ms + 999) / 1000 : 0) : -1;
}

/* The power key. In the car: only the clock on and off. Outside: standby after a short countdown. Held for 5 s: off. */
void shell_power_key(int down, unsigned now)
{
    if (!shell.active) return;
    if (!down) { shell.key_down = 0; return; }
    if (shell.key_down) return;                              /* repeats of a held key */
    shell.key_down = 1;
    shell.key_ms = now;
    /* the press that woke the unit up must not send it to sleep again */
    if (now - shell.last_tick_ms > 3000 || (shell.resumed_ms && now - shell.resumed_ms < 3000)) return;
    if (shell.standby_running) { if (shell.standby_why == SB_KEY) shell_standby_cancel(); return; }
    if (shell.suspend_pending || in_call()) return;
    if (ui.car.docked) { if (!ui.pop.park && !shell.flags[P_CAR]) shell.clock_on = !shell.clock_on; }
    else countdown(SB_KEY, now, KEY_COUNTDOWN_MS);
}

void shell_clock_off(void) { shell.clock_on = 0; }
void shell_fuel_done(void) { shell.flags[P_FE] = 0; }

int shell_overlay(void)
{
    if (!shell.active) return OV_NONE;
    if (shell.standby_running) return OV_STANDBY;
    switch (shell.winner) {
    case P_OPS: return OV_PARK;
    case P_CAR: return OV_DOORS;
    case P_HMI: return OV_CLOCK;
    case P_FE:  return OV_FUEL;
    }
    return OV_NONE;
}

int shell_door_overlay(void) { return shell.active && shell.flags[P_CAR] && shell.winner == P_CAR; }

void shell_tick(unsigned now)
{
    const car_t *c = &ui.car;
    int ps = ui.phone_state;
    if (!shell.active) return;
    if (!shell.last_tick_ms) send_ints(G_SETTINGS, 21, NULL, 0, "VwUserShell");   /* "app is up" (step 68) */

    /* resume: the tick jumped (the unit was suspended) */
    if (shell.last_tick_ms && now - shell.last_tick_ms > 5000 && !shell.resume_step) {
        int zero = 0;
        send_ints(G_SETTINGS, 37, &zero, 1, "VwUserShell");
        shell.resume_step = 1;
        shell.resumed_ms = now;
        shell.key_down = 0;
        shell.clock_on = 0;
        shell.resume_at_ms = now + 1000;
        shell.suspend_pending = 0;      /* goodbye_shown stays: re-armed only by ignition on (var 16067) */
    }
    shell.last_tick_ms = now;
    if (shell.resume_step && (int)(now - shell.resume_at_ms) >= 0) {
        int four = 4;
        send_ints(G_SETTINGS, 37, &four, 1, "VwUserShell");
        shell.resume_step = 0;
    }

    /* phone: msg 4 state 7 = incoming, 4/5/8/9 = call (user-shell.md §4) */
    shell.flags[P_IC] = ps == 3 || ps == 7;
    shell.flags[P_OC] = ps == 4 || ps == 5 || ps == 8 || ps == 9;

    /* doors: picture while a door, bonnet or boot is open and the ignition is on */
    shell.flags[P_CAR] = c->doors_valid && c->doors && c->ignition_valid && c->ignition;

    shell.flags[P_OPS] = ui.pop.park;
    shell.flags[P_TA] = ui.pop.ta;
    if (shell.clock_on && (shell.flags[P_IC] || shell.flags[P_OC])) shell.clock_on = 0;
    shell.flags[P_HMI] = shell.clock_on;

    /* low fuel: one note per start of the car, gone by itself after 20 s */
    if (c->ignition_valid && !c->ignition) shell.fuel_asked = shell.flags[P_FE] = 0;
    else if (c->ignition_valid && c->fuel_valid && c->low_fuel && !shell.fuel_asked) {
        shell.fuel_asked = shell.flags[P_FE] = 1;
        shell.fuel_end_ms = now + 20000;
    }
    if (shell.flags[P_FE] && shell.winner != P_FE && shell.winner < P_FE) shell.fuel_end_ms = now + 20000;   /* not seen yet */
    if (shell.flags[P_FE] && (int)(now - shell.fuel_end_ms) >= 0) shell.flags[P_FE] = 0;

    /* power key held: off */
    if (shell.key_down && now - shell.key_ms >= 5000 && !(shell.resumed_ms && shell.key_ms - shell.resumed_ms < 3000)) {
        shell.key_down = 0;
        send38(2);
        shp_power_off();
    }

    /* messages other programs expect from the shell (§6) */
    if (c->docked != shell.last_docked) {
        shell.last_docked = c->docked;
        send_int(G_NAV_BT_MP, 20, 0);                   /* "radio connected / lost, re-check" */
    }
    if (c->ignition_valid && c->ignition != shell.last_ignition) {
        shell.last_ignition = c->ignition;
        send_int(G_BROADCAST, 19, 0);                   /* 0 = "ignition changed, read it" */
        if (c->ignition) {                              /* re-armed for the next stop */
            shell.goodbye_shown = 0;
            if (shell.standby_running) shell_standby_cancel();
        }
    }
    if (c->outside_valid && c->outside_tenths != shell.last_temp_tenths) {
        char t[16];
        int v = 1, a = c->outside_tenths < 0 ? -c->outside_tenths : c->outside_tenths;   /* 1 = value current 🟡 */
        shell.last_temp_tenths = c->outside_tenths;
        t[0] = 0;
        {   /* "12.5 °C" in the unit's own format 🟡 */
            int n = 0;
            if (c->outside_tenths < 0) t[n++] = '-';
            if (a / 100) t[n++] = (char)('0' + a / 100 % 10);
            t[n++] = (char)('0' + a / 10 % 10); t[n++] = '.'; t[n++] = (char)('0' + a % 10);
            t[n++] = ' '; t[n++] = (char)0xC2; t[n++] = (char)0xB0; t[n++] = 'C'; t[n] = 0;
        }
        send_ints(G_TEMPERATURE, 34, &v, 1, t);
    }

    /* good-bye countdown (§5.1 row 1): radio connected, ignition off, not shown yet, no call */
    if (!shell.standby_running && !shell.goodbye_shown && !shell.suspend_pending &&
        c->docked && c->ignition_valid && !c->ignition && !in_call()) {
        shell.goodbye_shown = 1;
        countdown(SB_IGNITION, now, STANDBY_COUNTDOWN_MS);
        send38(0);
    }
    /* battery: only while running on it; a charger re-arms the warnings */
    if (!shell.on_battery || shell.battery_percent < 0) {
        shell.battery_warned = 100;
        if (shell.standby_running && (shell.standby_why == SB_BATTERY || shell.standby_why == SB_POWER_LOST) && !shell.on_battery)
            shell_standby_cancel();
    } else {
        int p = shell.battery_percent;
        int level = p <= 2 ? 2 : p <= 5 ? 5 : p <= 10 ? 10 : 100;
        if (level < shell.battery_warned) {
            shell.battery_warned = level;     /* the UI shows a note for 10 and 5 (ui_tick) */
            if (level == 2 && !shell.standby_running && !shell.suspend_pending && !in_call()) {
                countdown(SB_BATTERY, now, STANDBY_COUNTDOWN_MS);
            }
        }
    }
    /* external power gone (taken out of the holder, cable out): countdown, once per loss (§5.1 row 2) */
    if (shell.battery_percent >= 0) {
        if (!shell.on_battery) shell.had_power = 1;
        else if (shell.had_power && !shell.suspend_pending && !in_call()) {
            shell.had_power = 0;
            if (!shell.standby_running) countdown(SB_POWER_LOST, now, STANDBY_COUNTDOWN_MS);
        }
    }
    if (shell.standby_running && (int)(now - shell.standby_end_ms) >= 0)
        start_suspend(now);
    if (shell.suspend_pending && (int)(now - shell.suspend_at_ms) >= 0) {
        shell.suspend_pending = 0;
        shp_suspend();
    }
    priorities();
}
