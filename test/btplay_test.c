/* play state and song position (bt.c): old answers must not undo the driver's key, and the time goes on between answers */
#include "../src/bt.h"
#include <stdio.h>

static int fails, keys;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
void btp_music_allow(void) { }
void btp_track_soon(void) { }
void btp_avrcp(int key) { (void)key; keys++; }

int main(void)
{
    bt.avrcp = bt.a2dp = 1; bt.available = bt.ready = 0;
    bt_tick(100000);
    bt_on_track("Eins", "A", "B", 200000);
    CHECK(!bt_answers(100000) && !bt_silent(100000));
    bt_on_play_state(2, 5000);
    CHECK(bt.play_state == 2 && bt_position_ms(130000) == 5000 && bt_answers(100000));
    bt_tick(130000);
    CHECK(!bt_answers(130000) && bt_silent(130000));
    bt_music_key(BT_KEY_PLAY);
    CHECK(keys == 1 && bt.play_state == 1);
    bt_tick(132000); bt_on_play_state(2, 5000);            /* the answer from before the key */
    CHECK(bt.play_state == 1 && bt_position_ms(132000) == 7000);
    bt_tick(134000); bt_on_play_state(1, 9100); CHECK(bt_position_ms(134500) == 9600);
    bt_tick(140000); bt_on_play_state(1, 9100);            /* a phone that always says the same: our count goes on */
    CHECK(bt_position_ms(140000) == 15100);
    bt_on_play_state(2, 15000); CHECK(bt.play_state == 2 && bt_position_ms(150000) == 15000);      /* paused at the phone */
    bt_on_play_state(1, 15000); bt_tick(141000); bt_music_key(BT_KEY_PAUSE); CHECK(bt.play_state == 2 && bt_position_ms(160000) == 16000);
    bt_tick(160000); bt_on_play_other(1, 199000, 200000); CHECK(bt.play_state == 1 && bt_position_ms(170000) == 200000);
    bt_on_track("Zwei", "A", "B", 180000); CHECK(bt_position_ms(161000) == 1000 && bt.track_len_ms == 180000);
    /* music volume: 0 in the phone app after its start */
    { static const unsigned char ad[6] = { 1, 2, 3, 4, 5, 6 };
      bt_on_profile(2, ad, 1, 200000); CHECK(bt_volume_due(200000) == 0);             /* not connected */
      bt_on_profile(2, ad, 4, 201000); CHECK(bt_volume_due(201000) == 80);
      CHECK(bt_volume_due(201500) == 0);                                             /* wait for the report */
      bt_on_volume(80); CHECK(bt_volume_due(210000) == 0);
      bt_on_profile(2, ad, 5, 211000); CHECK(bt_volume_due(211000) == 0 && bt.volume == 80);   /* sound starts: nothing new */
      bt_on_volume(0); CHECK(bt_volume_due(212000) == 80 && bt_volume_due(213600) == 79);
      bt_on_volume(40); CHECK(bt_volume_due(220000) == 0);                            /* another value is left alone */
      bt_on_profile(2, ad, 1, 221000); bt_on_profile(2, ad, 4, 222000); CHECK(bt_volume_due(222000) == 80); }
    printf(fails ? "btplay: %d FAILED\n" : "btplay: all ok\n", fails);
    return fails != 0;
}
