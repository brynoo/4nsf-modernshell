/* shellsvc_test - power rules, priorities and message formats of shellsvc.c on the Mac */
#include <stdio.h>
#include <string.h>
#include "shellsvc.h"

ui_state_t ui;
static int suspended;
static const char *gname[] = { "Settings", "Temperature", "Bluetooth", "Volume", "*", "Nav+BT+MP" };
int phone_in_call(void) { int s = ui.phone_state; return s == 3 || s == 4 || s == 5 || s == 7 || s == 8 || s == 9; }
static int off;
void shp_power_off(void) { off++; }
void shp_suspend(void) { suspended++; printf("  -> SUSPEND\n"); }
void shp_send(int g, const unsigned char *d, int n)
{
    int k;
    printf("  send %-11s ", gname[g]);
    for (k = 8; k < n; k++) printf("%02x", d[k]);     /* payload without the 8-byte header */
    printf("\n");
}

int main(void)
{
    unsigned t = 1000;
    int k;
    memset(&ui, 0, sizeof ui);
    shell_init(1);
    printf("start, docked, ignition on, 21.5 C\n");
    ui.car.docked = 1; ui.car.ignition_valid = 1; ui.car.ignition = 1; ui.car.outside_valid = 1; ui.car.outside_tenths = 215;
    shell_tick(t);
    printf("door open\n");
    ui.car.doors_valid = 1; ui.car.doors = 1; shell_tick(t += 500);
    printf("  door overlay = %d\n", shell_door_overlay());
    ui.car.doors = 0; shell_tick(t += 500);
    printf("incoming call\n");
    ui.phone_state = 7; shell_tick(t += 500);
    ui.phone_state = 2; shell_tick(t += 500);
    printf("ignition off\n");
    ui.car.ignition = 0; shell_tick(t += 500);
    printf("  countdown %d s\n", shell_standby_seconds_left());
    printf("user cancels\n");
    shell_standby_cancel(); shell_tick(t += 500);
    for (k = 0; k < 70; k++) shell_tick(t += 500);
    printf("  after 35 s: suspended=%d (must be 0: shown once per stop)\n", suspended);
    printf("ignition on, off again\n");
    ui.car.ignition = 1; shell_tick(t += 500);
    ui.car.ignition = 0; shell_tick(t += 500);
    for (k = 0; k < 62; k++) shell_tick(t += 500);
    printf("  suspended=%d (must be 1)\n", suspended);
    printf("resume (tick jumps 2 h)\n");
    shell_tick(t += 7200000);
    shell_tick(t += 1100);

    printf("battery: 12 %% on battery, then 9, 4, 2 %%\n");
    ui.car.ignition = 1; shell_tick(t += 500);
    shell.on_battery = 1; shell.battery_percent = 12; shell_tick(t += 500);
    printf("  warned %d (must be 100)\n", shell.battery_warned);
    shell.battery_percent = 9; shell_tick(t += 500);
    shell.battery_percent = 4; shell_tick(t += 500);
    printf("  warned %d, countdown %d (must be 5, -1)\n", shell.battery_warned, shell_standby_seconds_left());
    shell.battery_percent = 2; shell_tick(t += 500);
    printf("  battery countdown %d s, battery=%d\n", shell_standby_seconds_left(), shell.standby_why == SB_BATTERY);
    printf("charger plugged in\n");
    shell.on_battery = 0; shell_tick(t += 500);
    printf("  countdown %d (must be -1), warned %d (must be 100)\n", shell_standby_seconds_left(), shell.battery_warned);
    if (shell_standby_seconds_left() != -1) return 1;
    printf("unplugged at 2 %%, no answer\n");
    shell.on_battery = 1; shell_tick(t += 500);
    for (k = 0; k < 62; k++) shell_tick(t += 500);
    printf("  suspended=%d (must be 2)\n", suspended);
    if (suspended != 2) return 1;
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); return 1; } } while (0)
    shell_tick(t += 7200000); shell_tick(t += 1100); shell.on_battery = 0; shell.battery_percent = 80;
    for (k = 0; k < 8; k++) shell_tick(t += 500);
    CHECK(shell_overlay() == OV_NONE);
    shell.on_battery = 1; shell_tick(t += 500); CHECK(shell.standby_running && shell.standby_why == SB_POWER_LOST);
    shell.on_battery = 0; shell_tick(t += 500); CHECK(!shell.standby_running);
    shell.on_battery = 1; shell_tick(t += 500); shell_standby_cancel(); shell_tick(t += 500); CHECK(!shell.standby_running);
    shell.on_battery = 0; shell_tick(t += 500);
    shell_power_key(1, t += 50); shell_power_key(0, t += 50); shell_tick(t += 400); CHECK(shell_overlay() == OV_CLOCK);
    ui.pop.park = 1; shell_tick(t += 500); CHECK(shell_overlay() == OV_PARK); ui.pop.park = 0;
    ui.phone_state = 7; shell_tick(t += 500); ui.phone_state = 2; shell_tick(t += 500); CHECK(shell_overlay() == OV_NONE);
    ui.car.fuel_valid = ui.car.low_fuel = 1; shell_tick(t += 500); shell_tick(t += 500); CHECK(shell_overlay() == OV_FUEL);
    for (k = 0; k < 41; k++) shell_tick(t += 500); CHECK(shell_overlay() == OV_NONE);
    ui.car.low_fuel = 0; shell_tick(t += 500); ui.car.low_fuel = 1; shell_tick(t += 500); CHECK(shell_overlay() == OV_NONE);
    ui.car.docked = 0; shell_tick(t += 500);
    shell_power_key(1, t += 50); shell_power_key(0, t += 50); CHECK(shell.standby_why == SB_KEY);
    for (k = 0; k < 20; k++) shell_tick(t += 500); CHECK(suspended == 3);
    shell_power_key(1, t += 7200000); CHECK(!shell.standby_running);         /* the key that wakes the unit up */
    for (k = 0; k < 14; k++) shell_tick(t += 500); CHECK(!off && !shell.standby_running);
    shell_power_key(0, t); shell_power_key(1, t += 100); for (k = 0; k < 12; k++) shell_tick(t += 500); CHECK(off == 1);
    return 0;
}
