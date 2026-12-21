#include "../src/audiosm.h"
#include "../src/carpop.h"
#include "../src/ui.h"
#include <stdio.h>
#include <string.h>
ui_state_t ui;
static unsigned char b[0x61B0];
static int locked, events, fail;
void plat_log(const char *f, ...) { (void)f; }
void asp_lock_bap(void) { locked++; } void asp_unlock_bap(void) { locked--; }
void asp_lock_notify(void) {} void asp_unlock_notify(void) {}
void asp_set_event(int c) { events |= 1 << c; }
uint32_t asp_tick(void) { return 0; } void asp_wave_master(int on) { (void)on; }
#define CHECK(c) do { if (!(c)) { printf("carpop: FAILED line %d: %s\n", __LINE__, #c); fail++; } } while (0)
static int flag(int id) { int r = b[id >> 3] >> (id & 7) & 1; b[id >> 3] &= (unsigned char)~(1 << (id & 7)); return r; }
int main(void)
{
    CHECK(!carpop_tick(0) && !ui.pop.park);
    audiosm_init(b);
    ui.car.docked = 1;
    CHECK(!carpop_tick(0));
    b[0xB0] = 1; b[0xB2] = 1; CHECK(!carpop_tick(0));                  /* asked, but not ready */
    b[0xC0] = 1; b[0xC1] = 1; b[0xC5] = 0; b[0xC6] = 4; b[0xC7] = 1;   /* 4 sensors */
    b[0xA0] = 80; b[0xA1] = 25; b[0xA2] = 60; b[0xA3] = 0xFF; b[0xA4] = 1;
    CHECK(carpop_tick(0) && ui.pop.park && !ui.pop.park_front && ui.pop.rear[1] == 25 && ui.pop.front[0] == 0xFF);
    b[0xC5] = 4; b[0xA8] = 40; b[0xAC] = 1;
    CHECK(carpop_tick(0) && ui.pop.park_front && ui.pop.front[0] == 40);
    CHECK(!carpop_tick(0));
    flag(116); carpop_park_close();
    CHECK(flag(116) && b[0xB5] == 0 && b[0xB4] == 0xFF && b[0xB6] == 1 && !carpop_tick(0) && !ui.pop.park);
    b[0xB0] = 0; carpop_tick(0); b[0xB0] = 1; CHECK(carpop_tick(0) && ui.pop.park);      /* next time again */
    ui.car.docked = 0; CHECK(carpop_tick(0) && !ui.pop.park); ui.car.docked = 1;
    b[0xB0] = 0; carpop_tick(0);
    b[0xCC + 0x896] = 1; b[0xCC + 0x898] = 'N'; b[0xCC + 0x89A] = '1'; CHECK(!carpop_tick(0));
    b[0xCC + 0x8AE] = 1; CHECK(carpop_tick(0) && ui.pop.ta && !strcmp(ui.pop.ta_text, "N1"));
    flag(121); carpop_ta_stop(); CHECK(flag(121) && !carpop_tick(0) && !ui.pop.ta);
    b[0xCC + 0x896] = 0; carpop_tick(0); b[0xCC + 0x896] = 1; CHECK(carpop_tick(0) && ui.pop.ta);
    CHECK(!locked);
    printf("carpop: %s\n", fail ? "FAILED" : "ok");
    return fail;
}
