/* bt - phone and Bluetooth model of the shell (platform-independent).
 *
 * The unit's Bluetooth stack (BTCore.exe + the module) does the radio work. On the unit the
 * platform layer (bt_ce.c) loads nfBT.dll, registers its callbacks and feeds the events in
 * here; the Mac preview fills the model with sample data. The UI only reads `bt` and calls
 * the bt_* actions below.
 *
 * Sources: vendor/4nsf-devkit/docs/system/bluetooth.md and our own check of nfBT.dll
 * (callback order, phonebook row layout) and BTCore.exe (AVRCP command values), see
 * docs/architecture.md. Marked 🟡 there: what is inferred and not yet seen on the unit. */
#ifndef BT_H
#define BT_H

#define BT_MAX_CONTACTS 1000           /* nfBT delivers at most 1000 rows per request */
#define BT_MAX_NUMBERS  4
#define BT_MAX_LOG      60
#define BT_MAX_PAIRED   8
#define BT_MAX_FOUND    16

/* HFP state (profile 1), values of the stack */
enum { HFP_NONE = 0, HFP_READY = 1, HFP_CONNECTING = 2, HFP_CONNECTED = 3,
       HFP_OUTGOING = 4, HFP_INCOMING = 5, HFP_ACTIVE = 6 };

enum { CALL_OUT = 0, CALL_IN = 1, CALL_MISSED = 2 };

typedef struct {
    char name[64];
    char sort[64];                     /* upper-case key for sorting and the letter index */
    int  count;
    char number[BT_MAX_NUMBERS][32];
    char type[BT_MAX_NUMBERS][8];      /* "Mobil", "Privat", "Arbeit", "" */
} bt_contact_t;

typedef struct {
    int  type;                         /* CALL_* */
    char name[64];                     /* "" = unknown: show the number */
    char number[32];
    char when[24];                     /* as the phone sends it, shortened for display */
} bt_call_t;

typedef struct {
    char name[48];
    char addr[18];                     /* "AA:BB:CC:DD:EE:FF" */
    int  connected;
    int  module;                       /* the ESP32 data module (espbt.h), never a phone */
} bt_device_t;

typedef struct {
    /* stack */
    int  available;                    /* nfBT.dll loaded and BTCore running */
    int  ready;                        /* INITIAL_COMPLETE seen */
    char module_addr[18];              /* the ESP32 data module, remembered when it was paired ("" unknown):
                                          it is told apart from phones by this address or by its name */
    int  power;

    /* connected phone */
    int  hfp;                          /* HFP_* */
    int  a2dp, avrcp;                  /* profile connected */
    int  volume;                  /* music volume the Bluetooth chip reported, 0..100; -1 = unknown */
    int  streaming;
    char name[48];
    unsigned char addr[6];
    int  signal, battery, roaming;     /* 0..5, -1 unknown */

    /* call */
    char call_number[32], call_name[64];
    unsigned call_start_ms;            /* platform tick when the call became active, 0 = not active */
    int  muted;
    int  audio_on_phone;               /* private mode: audio moved to the phone */

    /* phonebook */
    int  pb_state;                     /* 0 not loaded, 1 downloading, 2 loaded, 3 failed */
    int  pb_progress;                  /* download progress from the stack (as BTCore reports it) */
    int  pb_total, pb_rows;            /* stored contacts BTCore reports / rows read so far */
    int  pb_downloading;               /* 1 = fetching from the phone (slow), 0 = reading the stored list */
    unsigned pb_since_ms;              /* when the current load began */
    int  contact_count;
    bt_contact_t *contacts;            /* sorted by sort key */

    /* recent calls, newest first */
    int  log_state;                    /* 0 not loaded, 1 loading, 2 loaded */
    int  log_count;
    bt_call_t log[BT_MAX_LOG];

    /* devices */
    int  paired_count;
    bt_device_t paired[BT_MAX_PAIRED];
    int  searching;
    int  found_count;
    bt_device_t found[BT_MAX_FOUND];
    int  visible;

    /* pairing request from a phone: 1 = PIN, 2 = confirm code */
    int  pair_request;
    char pair_name[48];
    char pair_code[8];

    /* music over Bluetooth (AVRCP 1.3 metadata, if the phone sends it) */
    char track_title[96], track_artist[96], track_album[96];
    int  track_len_ms, track_pos_ms;   /* position at pos_at_ms: bt_position_ms() counts on from there */
    unsigned pos_at_ms;
    unsigned answer_ms;                /* last play status from the phone itself, 0 = none */
    unsigned key_ms;                   /* our last play / pause key, 0 = none */
    int  play_state;                   /* 0 stopped, 1 playing, 2 paused */

    /* our own reconnect manager (fix for phones that come up late, e.g. iPhones) */
    int  reconnect_enabled;
    int  reconnect_attempts;
    unsigned reconnect_next_ms;
    int  user_disconnected;            /* the driver disconnected on purpose: do not reconnect */
} bt_t;

extern bt_t bt;

void bt_init(void);
int  bt_connected(void);               /* hands-free link up */
int  bt_in_call(void);
int  bt_ringing(void);

/* ---- actions (UI) ---- */
void bt_dial(const char *number);
void bt_answer(void);
void bt_reject(void);
void bt_hangup(void);
void bt_dtmf(char c);
void bt_toggle_mute(void);
void bt_toggle_private(void);
void bt_redial(void);
void bt_load_phonebook(int force);
void bt_load_calllog(int force);
void bt_connect_paired(int index);
void bt_disconnect(void);
void bt_forget(int index);            /* drops the connection too, then deletes the pairing */
void bt_search(int on);
void bt_pair_found(int index);
int  bt_is_module(const char *name, const char *addr);   /* the ESP32 data module, never a phone */
int  bt_found_is_module(int index);
void bt_pair_reply(int accept);
void bt_set_visible(int on);
enum { BT_KEY_PLAY = 1, BT_KEY_PAUSE = 2, BT_KEY_STOP = 3, BT_KEY_NEXT = 4, BT_KEY_PREV = 5 };
void bt_music_key(int key);

/* ---- periodic work, called about twice a second ---- */
void bt_tick(unsigned now_ms);
int  bt_phone_count(void);                 /* paired phones, without the ESP32 module */
int  bt_phone_at(int nth);                 /* index in bt.paired of the nth phone */

/* ---- events (platform layer) ---- */
void bt_on_ready(void);
void bt_on_volume(int v);                         /* the chip reports its music volume */
int  bt_volume_due(unsigned now);                /* the music volume to send to the phone app now, 0 = nothing to do */
#define BT_MUSIC_VOLUME 80                       /* like the stock media player (MaxConnectionVolumeBt) */
void bt_on_profile(int profile, const unsigned char addr[6], int state, unsigned now_ms);
void bt_on_connected(const char *name, const unsigned char addr[6]);
void bt_on_disconnected(void);
void bt_on_caller(const char *number, const char *name);
void bt_on_contacts_begin(void);
/* one phonebook row: 12 text fields (names, addresses; order 🟡) and pairs of texts
 * (number and its type, order 🟡: the parser picks the one that looks like a number) */
void bt_on_contact(const char *fields[12], int pairs, const char *a[], const char *b[]);
void bt_on_contacts_end(int ok);
void bt_on_calllog(int type, const char *s1, const char *s2, const char *s3);
void bt_on_calllog_end(void);
void bt_on_paired(int count, const char names[][48], const char addrs[][18]);
void bt_on_found(int index, const unsigned char addr[6]);
void bt_on_found_name(int index, const char *name);
void bt_on_search_end(void);
void bt_on_pair_request(int kind, const char *name, const char *code);
void bt_on_pair_result(int ok);
void bt_on_track(const char *title, const char *artist, const char *album, int len_ms);
void bt_on_play_state(int state, int pos_ms);      /* the phone answered */
void bt_on_play_other(int state, int pos_ms, int len_ms);   /* the same from Spotify over the ESP32 */
void bt_set_play(int state);                       /* 1 playing, 2 paused: the position goes on from here */
int  bt_position_ms(unsigned now);
int  bt_silent(unsigned now);                      /* it did once and stopped: its title is old, too */
int  bt_answers(unsigned now);                     /* the phone has sent its play status within the last 10 s */

/* lookup for caller id and the recent-calls list */
const char *bt_name_for(const char *number);
int  bt_contact_index_for_letter(char letter);  /* first contact whose sort key starts >= letter */

/* ---- implemented by the platform layer (bt_ce.c on the unit, a simulator in the preview) ---- */
void btp_track_soon(void);
void btp_music_allow(void);           /* the stock phone app must let the phone's music run */
void btp_dial(const char *number);
void btp_answer(void);
void btp_reject(void);
void btp_hangup(void);
void btp_redial(void);
void btp_dtmf(char c);
void btp_mute(int on);
void btp_audio_to_phone(int on);
void btp_phonebook_download(void);      /* phone -> BTCore store */
void btp_phonebook_read(void);          /* BTCore store -> bt_on_contact... */
void btp_calllog_download(void);
void btp_connect(int paired_index, int profile);
void btp_disconnect(const unsigned char addr[6]);
void btp_forget(int paired_index);
void btp_search(int on);
void btp_pair(int found_index);
void btp_pair_reply(int kind, int accept);
void btp_visible(int on);
void btp_stack_reconnect_off(void);
const char *btp_dun_test(void);       /* debug: DUN connect attempts to the ESP32 (bt_ce.c) */
const char *btp_pan_dhcp_test(void);  /* debug: PAN profile and DHCP lease test */
const char *btp_pan_test(void);       /* debug: PAN profile and TCP end-to-end test */
int btp_stack_settled(void);          /* 1 = the Bluetooth module is done starting: connects work */
int btp_pan_state(void);              /* 1 = connecting, 2 = checking DHCP, 3 = DHCP OK, 4 = TCP OK, -1 = failed */
void btp_dun_dial(void);
const char *btp_com12_test(void);
const char *pinfind_next(void);       /* debug: blink the free-UART candidate pins for the multimeter */
void pinfind_stop(void);
void pinfind_tick(void);               /* every 500 ms or so */
int pinfind_pin(void);                 /* pin blinking now, -1 = none */
void pinfind_auto_tick(int secs);      /* automatic 14/15 run when pinfind.txt exists */   /* the shell reconnects the phone itself (bt.c) */
void btp_avrcp(int cmd);
void btp_voice(int on);
void btp_mic_apply(int always);      /* microphone gain and noise filter from settings (always: also "as stock") */              /* the phone's voice assistant (Siri) on / off */
void btp_refresh_paired(void);
void btp_sound_claim(int call_active);  /* AppCom msg 29 so the radio switches to the unit */

#endif
