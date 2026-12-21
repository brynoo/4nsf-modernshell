/* audiosm_test - source-change decisions against a fake shared memory block (docs/architecture.md §3.6) */
#include <stdio.h>
#include <string.h>
#include "audiosm.h"

static unsigned char mem[0x61B0];
static int events, master = -1, fails;
static unsigned tick = 1000;
void asp_lock_bap(void) {} void asp_unlock_bap(void) {}
void asp_lock_notify(void) {} void asp_unlock_notify(void) {}
void asp_set_event(int c) { events |= 1 << c; }
uint32_t asp_tick(void) { return tick; }
void asp_wave_master(int on) { master = on; }

#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s\n", what); fails++; } else printf("ok   %s\n", what); } while (0)
static int bit(int ch, int id) { return (mem[ch * 20 + (id >> 3)] >> (id & 7)) & 1; }
static void clear_bits(void) { memset(mem, 0, 160); events = 0; }
static int state(void) { return mem[0x6070] | mem[0x6071] << 8; }

int main(void)
{
    memset(mem, 0, sizeof mem);
    mem[0x6084] = 1;                       /* queue empty, as VwCom's init leaves it */
    mem[0x112C] = 1; mem[0x1141] = 1; mem[0x1140] = 0;   /* radio ready */
    mem[0x00D4] = 1; mem[0x00D8] = 1;      /* radio plays FM */
    mem[0x1144] = 0xFF; mem[0x1145] = 1;   /* no channel */
    audiosm_init(mem);

    /* ModernShell plays from SD: prio 6, media, claimed, source 0 */
    audiosm_claim(6, SND_MEDIA, 0, 0, -1);
    CHECK(state() == 1, "media from SD: state 1 (StartResult)");
    CHECK((mem[0x0F9C] | mem[0x0F9D] << 8) == 0x000F && mem[0x0F9F] == 1, "built-in handle 0x000F, pending");
    CHECK(bit(0, 125) && (events & 1), "id 125 to channel 0, CAN_DATA_EVENT0");
    CHECK(mem[0x6079] == 0x0F && mem[0x6078] == 4, "wanted (0x0F, 4)");
    CHECK(master == 1, "wave master on");

    /* the same claim again while busy: rule 4, no new event */
    clear_bits();
    audiosm_claim(6, SND_MEDIA, 0, 0, -1);
    CHECK(events == 0 && state() == 1, "repeat while busy: nothing posted");

    /* VwCom finishes: radio now on 0x0F channel 4, state 0 */
    mem[0x00D4] = 0x0F; mem[0x1144] = 4; mem[0x6070] = 0;
    clear_bits();

    /* incoming call: phone app prio 1 type 0 */
    audiosm_claim(1, SND_PHONE, 0, -1, -1);
    CHECK(state() == 4 && mem[0x607C] == 0xF4 && mem[0x607D] == 1 && bit(0, 144), "call during media: state 4, 500 ms timer");
    CHECK(master == 0, "wave master 0 during the call");
    CHECK(mem[0x6078] == 9, "wanted channel 9");

    /* call over: VwCom done, channel 9 */
    mem[0x1144] = 9; mem[0x6070] = 0; clear_bits();
    audiosm_claim(1, SND_PHONE, 1, -1, -1);
    CHECK(mem[0x6078] == 4 && master == 1, "call released: back to media channel 4");

    /* everybody gone */
    mem[0x1144] = 4; mem[0x6070] = 0; clear_bits();
    audiosm_claim(6, SND_MEDIA, 1, 0, -1);
    CHECK(audiosm_winner() == SND_NONE && state() == 6 && mem[0x1146] == 0xFF && mem[0x1147] == 2 && bit(0, 127),
          "nobody: state 6, SetGet channel 0xFF");

    /* nav advice alone: must not send 0xFF as source (original bug) */
    mem[0x00D4] = 1; mem[0x1144] = 0xFF; mem[0x6070] = 0; clear_bits();
    audiosm_claim(3, SND_ADVICE, 0, -1, -1);
    CHECK(mem[0x6079] == 1 && mem[0x6078] == 8 && state() == 5, "advice alone: radio source kept, channel 8 (state 5)");

    /* radio not ready: held, sent by the tick later */
    mem[0x6070] = 0; mem[0x112C] = 0; clear_bits();
    audiosm_claim(3, SND_ADVICE, 1, -1, -1);
    audiosm_claim(6, SND_MEDIA, 0, 0, -1);
    CHECK(events == 0, "radio not ready: nothing sent");
    mem[0x112C] = 1; audiosm_tick();
    CHECK(events & 1, "radio ready: sent by the tick");

    /* msg 29 as ModernShell's own player sends it (audio_ce.c appcom_send29: prio 6, type 3, claimed, SD, -1) */
    {
        static const int w[] = { 0, 27115, 4, 2, 8, 29, 4, 5, 8, 6, 8, 3, 8, 1, 8, 0, 8, -1 };
        unsigned char d[sizeof w];
        int k;
        for (k = 0; k < 18; k++) { unsigned v = (unsigned)w[k]; d[4*k] = v; d[4*k+1] = v >> 8; d[4*k+2] = v >> 16; d[4*k+3] = v >> 24; }
        CHECK(audiosm_datagram(d, sizeof d) == 1 && audiosm_winner() == SND_NONE, "msg 29 datagram decoded (released media)");
        d[4*13] = 0;
        CHECK(audiosm_datagram(d, sizeof d) == 1 && audiosm_winner() == SND_MEDIA, "msg 29 datagram decoded (claimed media)");
        d[20] = 31;
        CHECK(audiosm_datagram(d, sizeof d) == 0, "other message ignored");
    }

    printf(fails ? "%d FAILED\n" : "audiosm: all ok\n", fails);
    return fails != 0;
}
