#include "../src/audiosm.h"
#include "../src/carradio.h"
#include <stdio.h>
#include <string.h>
static unsigned char b[0x61B0];
static int locked, events, fail;
void plat_log(const char *f, ...) { (void)f; }
void asp_lock_bap(void) { locked++; } void asp_unlock_bap(void) { locked--; }
void asp_lock_notify(void) {} void asp_unlock_notify(void) {}
void asp_set_event(int c) { events |= 1 << c; }
uint32_t asp_tick(void) { return 0; } void asp_wave_master(int on) { (void)on; }
#define CHECK(c) do { if (!(c)) { printf("carradio: FAILED line %d: %s\n", __LINE__, #c); fail++; } } while (0)
static void w(int at, const char *s) { for (; *s; s++, at += 2) { b[at] = (unsigned char)*s; b[at + 1] = 0; } }
static int flag(int id) { int r = b[id >> 3] >> (id & 7) & 1; b[id >> 3] &= (unsigned char)~(1 << (id & 7)); return r; }
int main(void)
{
    unsigned t = 1000;
    CHECK(!carradio_tick(t) && !car_radio.linked && !carradio_command(CR_NEXT, 0, t));
    audiosm_init(b);
    b[0x112C] = 1; b[0x1141] = 1;                                    /* the radio answers */
    b[0xCC + 8] = 1; b[0xCC + 9] = 110; b[0xCC + 12] = 1;            /* FM, 87,5 + 11,0 */
    b[0xD8] = 1;
    w(0xCC + 0x6C, "Antenne Test "); w(0xCC + 0xAE, "Titel"); b[0xCC + 0x138] = 1;
    CHECK(carradio_tick(t) && car_radio.linked && carradio_tuner() && !strcmp(car_radio.place, "98,5 MHz"));
    CHECK(!strcmp(car_radio.line[0], "Antenne Test") && !strcmp(car_radio.line[1], "Titel") && !car_radio.line[2][0] && !car_radio.count);
    CHECK(!carradio_tick(t += 500) && !flag(119));
    CHECK((carradio_tick(t += 9000), flag(119)) && b[0x6060] == 1 && b[0xCC + 0x86C] == 1 && b[0xCC + 0x870] == 6 && events == 1);
    b[0xCC + 0x500 + 0x48] = 2; w(0xCC + 0x504 + 0x48, "Zwei"); b[0xCC + 0x861] = 1;      /* place 1 is empty */
    CHECK(carradio_tick(t += 500) && car_radio.count == 1 && car_radio.station[0].pos == 2 && !strcmp(car_radio.station[0].name, "Zwei"));
    CHECK(carradio_command(CR_SELECT, 2, t) && flag(120) && b[0xCC + 0x87C] == 0 && b[0xCC + 0x87E] == 2 && b[0xCC + 0x882] == 1 && b[0x60D0] == 1);
    CHECK(!carradio_command(CR_NEXT, 0, t + 300) && !flag(120));     /* no answer yet */
    b[0x60D0] = 0;
    CHECK(carradio_command(CR_NEXT, 0, t + 400) && b[0xCC + 0x87C] == 1 && b[0x60D0] == 2);
    CHECK(carradio_command(CR_PREV, 0, t + 4000) && b[0xCC + 0x87C] == 2);                 /* the answer never came */
    b[0xCC + 8] = 0x0F; carradio_tick(t += 500); CHECK(!carradio_tuner() && !carradio_command(CR_NEXT, 0, t + 9000) && !car_radio.count);
    b[0xCC + 8] = 2; b[0xCC + 9] = 0; carradio_tick(t += 500); CHECK(!strcmp(car_radio.place, "531 kHz"));
    CHECK(!locked);
    printf("carradio: %s\n", fail ? "FAILED" : "ok");
    return fail;
}
