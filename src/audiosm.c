/* audiosm - see audiosm.h. Every rule and offset from docs/architecture.md (static RE of
 * VwUserShell.exe / VwCommunicationExe.exe); section numbers in the comments refer to it. */
#include "audiosm.h"

#include <string.h>

/* §1.1 control block, §1.2 LSG 0x31, §1.3 LSG 0x2D (absolute offsets) */
#define S_STATE  0x6070  /* u16 */
#define S_FLAGS  0x6072  /* u16 */
#define S_TICK   0x6074  /* u32 */
#define S_WCH    0x6078
#define S_WSRC   0x6079
#define S_WCHV   0x607A
#define S_WSRCV  0x607B
#define S_T2MS   0x607C  /* u16 */
#define S_T2CMD  0x607E  /* u16: 1 arm, 2 stop */
#define S_QHEAD  0x6080  /* s16 */
#define S_QTAIL  0x6082  /* s16 */
#define S_QEMPTY 0x6084
#define S_QENT   0x6088  /* 4 x {u32 ev, tick, src, ch} */
#define A_CURSRC 0x00D4
#define A_CURSRCV 0x00D8
#define A_SRCLST 0x0990  /* 32 x 0x30, index = type */
#define A_SRHND  0x0F9C  /* u16 */
#define A_SRPEND 0x0F9F
#define A_L31RUN 0x112C
#define A_OPSTATE 0x1140
#define A_OPVALID 0x1141
#define A_CURCH  0x1144
#define A_CURCHV 0x1145
#define A_CHVAL  0x1146
#define A_CHMODE 0x1147  /* 1 Get, 2 SetGet */
#define A_CHPEND 0x1148
#define A_RADIOINIT 0x0  /* not used: radio link is checked by the caller via car.docked */

static uint8_t *m;
static uint8_t dirty[20];

static uint16_t rd16(int o) { return (uint16_t)(m[o] | m[o + 1] << 8); }
static void wr16(int o, unsigned v) { m[o] = (uint8_t)v; m[o + 1] = (uint8_t)(v >> 8); }
static uint32_t rd32(int o) { return (uint32_t)rd16(o) | (uint32_t)rd16(o + 2) << 16; }
static void wr32(int o, uint32_t v) { wr16(o, v & 0xFFFF); wr16(o + 2, v >> 16); }

static void mark(int id) { dirty[id >> 3] |= (uint8_t)(1 << (id & 7)); }
static int isRadio(int x) { return x == 1 || x == 2 || x == 3 || x == 6 || x == 0x0C || x == 0x0E || x == 0x13; }
static int isUnit(int x) { return x == 0x0F; }
static int fl(int b) { return rd16(S_FLAGS) & b; }
static void sf(int b, int on) { wr16(S_FLAGS, on ? rd16(S_FLAGS) | b : rd16(S_FLAGS) & ~b); }
static void set_state(int s) { wr16(S_STATE, s); wr32(S_TICK, asp_tick()); }

/* 0x3cc64: StartResult for a source type; handle from the source list, 0x000F as fallback */
static void start_result(int type)
{
    if (type < 32) {
        const uint8_t *e = m + A_SRCLST + type * 0x30;
        unsigned h = e[0] | e[1] << 8;
        if (!(h && e[2] == type)) h = type == 0x0F ? 0x000F : 0;
        if (h) { wr16(A_SRHND, h); m[A_SRPEND] = 1; }
    }
    mark(125);                                   /* always, like the original */
}

static void ch_request(int mode, int value)
{
    m[A_CHMODE] = (uint8_t)mode; m[A_CHVAL] = (uint8_t)value; m[A_CHPEND] = 1;
    mark(127);
}

/* §3.4 entry actions */
static void entry(int s)
{
    switch (s) {
    case 1:  if (m[S_WSRCV]) start_result(m[S_WSRC]); break;
    case 2: case 3: case 7: break;
    case 4:  wr16(S_T2MS, 500); wr16(S_T2CMD, 1); mark(144); break;
    case 5: case 6: case 10: if (m[S_WCHV]) ch_request(2, m[S_WCH]); break;
    case 8: case 9: mark(82); break;
    case 11: ch_request(2, 0xFF); break;
    case 12: if (fl(1)) mark(82); if (!m[A_CURCHV]) ch_request(1, 0); break;
    case 13: if (m[S_WSRCV] && m[S_WSRC] == 0x0F && m[S_WCHV]) ch_request(2, m[S_WCH]); mark(82); break;
    default: wr16(S_T2MS, 0); wr16(S_T2CMD, 2); mark(144); mark(83); if (fl(0x40)) mark(82);
    }
}

/* §3.3 transitions; every pair not listed goes to state 0 */
static void step(int ev)
{
    int s = rd16(S_STATE), n = 0;
    switch (s) {
    case 1: if (ev == 2) { sf(4, 0); sf(8, 1); n = 2; } else if (ev == 4) { sf(4, 1); sf(8, 0); n = 3; }
            else if (ev == 3 || ev == 5 || ev == 22) sf(0x40, 1);
            break;
    case 2: if (ev == 4) { sf(8, 1); n = fl(1) ? 0 : 5; } else if (ev == 5 || ev == 22) sf(0x40, 1); break;
    case 3: if (ev == 2) n = fl(1) ? 0 : 5; else if (ev == 5 || ev == 22) sf(0x40, 1); break;
    case 4: if (ev == 21) n = 5; break;
    case 6: if (ev == 11) n = 9; else if (ev == 17) n = 7; break;
    case 7: if (ev == 9) n = 8; break;
    case 9: if (ev == 11) n = 9;
            else if (ev == 13) n = 10;
            else if (ev == 14) { sf(1, 0); sf(2, 0); if (!fl(0x80)) { sf(0x80, 1); n = 9; } }
            else if (ev == 15) { sf(1, 1); sf(2, 0); n = 12; }
            break;
    case 10: case 11: if (ev == 11) n = 9; break;
    case 5: case 8: case 12: case 13: break;
    default:                                     /* 0 */
        sf(1 | 2 | 4 | 8 | 0x40 | 0x80, 0);
        switch (ev) {
        case 0: n = 1; break;
        case 1: sf(1, 1); n = 1; break;
        case 6: sf(2, 1); n = 5; break;
        case 7: sf(2, 1); n = 4; break;
        case 8: n = 6; break;
        case 11: n = 9; break;
        case 12: sf(1, 1); n = 12; break;
        case 20: n = 13; break;
        }
    }
    set_state(n);
    entry(n);
}

/* event queue, §1.1 */
static void queue_reset(void) { wr16(S_QHEAD, 0); wr16(S_QTAIL, 0); m[S_QEMPTY] = 1; }
static int queue_count(void)
{
    int c;
    if (m[S_QEMPTY]) return 0;
    c = (int16_t)rd16(S_QTAIL) - (int16_t)rd16(S_QHEAD);
    return c <= 0 ? c + 4 : c;
}
static int enqueue(int ev, int src, int ch)
{
    int t = (int16_t)rd16(S_QTAIL), o;
    if (queue_count() >= 4 || t < 0 || t > 3) return 0;
    o = S_QENT + t * 16;
    wr32(o, (uint32_t)ev); wr32(o + 4, asp_tick()); wr32(o + 8, (uint32_t)src); wr32(o + 12, (uint32_t)ch);
    wr16(S_QTAIL, (t + 1) & 3);
    m[S_QEMPTY] = 0;
    return 1;
}
static int dequeue(int *ev, int *src, int *ch)
{
    int h = (int16_t)rd16(S_QHEAD), o;
    if (!queue_count() || h < 0 || h > 3) return 0;
    o = S_QENT + h * 16;
    *ev = (int)rd32(o); *src = (int)rd32(o + 8); *ch = (int)rd32(o + 12);
    h = (h + 1) & 3;
    wr16(S_QHEAD, h);
    if (h == (int16_t)rd16(S_QTAIL)) m[S_QEMPTY] = 1;
    return 1;
}

static void set_wanted(int src, int ch, int ev)
{
    if (src != 0xFF || ch != 0xFF || ev == 8) {
        m[S_WSRC] = (uint8_t)src; m[S_WSRCV] = 1;
        m[S_WCH] = (uint8_t)ch; m[S_WCHV] = 1;
    }
}

/* 0x37758: resync after a full queue */
static void resync(void)
{
    if (!m[A_CURCHV]) return;
    m[S_WSRC] = 0xFF; m[S_WSRCV] = 1; m[S_WCH] = m[A_CURCH]; m[S_WCHV] = 1;
    step(0x13); step(0x14); step(0x13);
}

/* §3.2 0x37810 */
static void post(int ev, int q, int src, int ch)
{
    int e, s, c;
    if (q) {
        if (!enqueue(ev, src, ch)) { queue_reset(); resync(); }
        return;
    }
    set_wanted(src, ch, ev);
    step(ev);
    while (dequeue(&e, &s, &c)) {
        set_wanted(s, c, e);
        step(e);
    }
}

/* §3.1 0x37938: the decision (call with BapAllMutex held) */
static void decide(int src, int ch, int flag)
{
    int state = rd16(S_STATE);
    int curSrcValid = m[A_CURSRCV] != 0;
    int curSrc = curSrcValid ? m[A_CURSRC] : 0xFF;
    int curCh = m[A_CURCHV] ? m[A_CURCH] : 0xFF;
    int same = src == curSrc && ch == curCh;
    int wantedSame = m[S_WSRCV] && m[S_WCHV] && src == m[S_WSRC] && ch == m[S_WCH];
    int q = state != 0;

    if (state == 9) {
        if (curSrcValid && curSrc == src) post(13, 0, src, ch);
        else if (isRadio(src) && isRadio(curSrc)) post(15, 0, src, ch);
        else post(14, 0, src, ch);
        return;
    }
    if (state == 12 && !isUnit(src)) { post(16, 0, 0xFF, 0xFF); return; }
    if (state == 8 && !isUnit(src)) { post(10, 0, 0xFF, 0xFF); return; }
    if (!flag && ((wantedSame && state != 0) || (same && state != 1 && state != 5))) {
        m[S_WSRC] = (uint8_t)src; m[S_WSRCV] = 1; m[S_WCH] = (uint8_t)ch; m[S_WCHV] = 1;
        return;
    }
    if (src == curSrc) post(curCh == 4 ? 7 : 6, q, src, ch);
    else if (src == 0xFF && ch == 0xFF) post(8, q, src, ch);
    else if ((curCh == 9 || curCh == 10) && (ch == 0xFF || ch == 8)) post(8, q, src, ch);
    else if (ch == curCh && curCh != 0xFF && !(curCh == 8 && src == 0x0F)) post(1, q, src, ch);
    else if (curSrcValid && isUnit(curSrc) && isUnit(src)) post(6, q, src, ch);
    else if (curSrcValid && isRadio(curSrc) && isRadio(src)) post(1, q, src, ch);
    else post(0, q, src, ch);
}

/* subscription table (§1.4): ids 125/127/144 -> channel 0, 82/83 -> channels 1 and 2 */
static void publish(void)
{
    static const struct { int id, channels; } sub[] = { {125, 1}, {127, 1}, {144, 1}, {82, 6}, {83, 6}, {119, 1}, {120, 1}, {116, 1}, {121, 1} };
    int k, c, hit = 0;
    asp_lock_notify();
    for (k = 0; k < (int)(sizeof sub / sizeof *sub); k++)
        if (dirty[sub[k].id >> 3] & (1 << (sub[k].id & 7)))
            for (c = 0; c < 8; c++)
                if (sub[k].channels & (1 << c)) {
                    m[c * 20 + (sub[k].id >> 3)] |= (uint8_t)(1 << (sub[k].id & 7));
                    hit |= 1 << c;
                }
    asp_unlock_notify();
    for (c = 0; c < 8; c++)
        if (hit & (1 << c)) asp_set_event(c);
}

uint8_t *audiosm_block(void) { return m; }

void audiosm_notify(int id)
{
    if (!m) return;
    memset(dirty, 0, sizeof dirty);
    mark(id);
    publish();
}

void audiosm_request(int src, int ch, int flag)
{
    if (!m) return;
    asp_lock_bap();
    memset(dirty, 0, sizeof dirty);
    decide(src & 0xFF, ch & 0xFF, flag);
    asp_unlock_bap();
    publish();
}

/* §4 S:0x942b4 */
void audiosm_map(int type, int as, int *src, int *ch)
{
    *src = 0; *ch = 0xFF;
    switch (type) {
    case SND_PHONE:  *src = 0x0F; *ch = 9; break;
    case SND_VOICE:  *src = 0x0F; *ch = 10; break;
    case SND_ADVICE: *src = 0xFF; *ch = 8; break;
    case SND_MEDIA:
        switch (as) {
        case 0: case 4: *src = 0x0F; *ch = 4; break;
        case 2: *src = 0x0E; break;
        case 5: *src = 6; break;
        case 6: *src = 1; break;
        case 7: *src = 2; break;
        case 8: *src = 3; break;
        case 13: *src = 0x13; break;
        default: *src = 0xFF;
        }
        break;
    case SND_NONE: *src = 0xFF; break;
    }
}

/* ---------------------------------------------------------------- claims (msg 29) */

#define MAX_PRIO 16
static struct { int used, type, released, as; } claims[MAX_PRIO];
static int extra_flag = -1;
static int winner = SND_NONE, pending, want_src = -1, want_ch = -1;

void audiosm_init(uint8_t *shared_memory)
{
    m = shared_memory;
    memset(claims, 0, sizeof claims);
    winner = SND_NONE;
    pending = 0; want_src = want_ch = -1;
}

int audiosm_winner(void) { return winner; }
int audiosm_state(void) { return m ? rd16(S_STATE) : -1; }

/* recommended preconditions (§6, like cmd #16029): LSG 0x31 running, LSG 0x2D state known */
static int radio_ready(void)
{
    return m && m[A_L31RUN] == 1 && m[A_OPVALID] && m[A_OPSTATE] <= 2;
}

static void try_send(void)
{
    /* like the original: every msg 29 asks again, rule 4 of decide() drops repeats */
    if (!pending || !radio_ready()) return;      /* audiosm_tick tries again */
    pending = 0;
    audiosm_request(want_src, want_ch, 0);
}

void audiosm_claim(int prio, int type, int released, int as, int extra)
{
    int k, w = -1, second = -1, src, ch, src2, ch2;
    if (prio < 0 || prio >= MAX_PRIO) return;
    claims[prio].used = 1; claims[prio].type = type; claims[prio].released = released; claims[prio].as = as;
    extra_flag = extra;
    /* S:0x945e4: first claimed entry with the lowest prio, and the next claimed one */
    for (k = 0; k < MAX_PRIO; k++) {
        if (!claims[k].used || claims[k].released) continue;
        if (claims[k].type == SND_ADVICE && extra_flag == 1) continue;
        if (w < 0) w = k;
        else { second = k; break; }
    }
    winner = w < 0 ? SND_NONE : claims[w].type;
    asp_wave_master(winner != SND_PHONE);        /* S:0x94db0: wave master 0 during a call */
    audiosm_map(winner, w < 0 ? 0 : claims[w].as, &src, &ch);
    if (src == 0xFF && !(winner == SND_NONE)) {
        /* S:0x94458: source of the next claimant. Original bug (§4): nav advice alone sends
         * (0xFF, 8) and ends in a timeout -> we use the radio's current source instead. */
        if (second >= 0) audiosm_map(claims[second].type, claims[second].as, &src2, &ch2), src = src2;
        if (src == 0xFF && m && m[A_CURSRCV]) src = m[A_CURSRC];
        if (src == 0xFF) return;                 /* nothing sensible to ask for */
    }
    want_src = src; want_ch = ch; pending = 1;
    try_send();
}

void audiosm_debug(int *state, int *src, int *ch, int *ready)
{
    *state = m ? rd16(S_STATE) : -1;
    *src = m && m[A_CURSRCV] ? m[A_CURSRC] : -1;
    *ch = m && m[A_CURCHV] ? m[A_CURCH] : -1;
    *ready = radio_ready();
}

void audiosm_tick(void)
{
    try_send();
}

/* AppCom datagram: header {0, port}, List(2) { Int 29, List(>=4) { Int prio, type, released, source[, extra] } } */
static int get32(const uint8_t *p) { return (int)((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24); }

int audiosm_datagram(const uint8_t *d, int n)
{
    int v[5] = { 0, 0, 0, 0, -1 }, k, count;
    if (n < 8 + 8 + 8 + 8 + 32 || get32(d) != 0) return 0;
    d += 8; n -= 8;
    if (get32(d) != 4 || get32(d + 4) != 2 || get32(d + 8) != 8 || get32(d + 12) != 29 || get32(d + 16) != 4) return 0;
    count = get32(d + 20);
    if (count < 4 || count > 5 || n < 24 + 8 * count) return 0;
    for (k = 0; k < count; k++) {
        if (get32(d + 24 + 8 * k) != 8) return 0;
        v[k] = get32(d + 28 + 8 * k);
    }
    audiosm_claim(v[0], v[1], v[2], v[3], v[4]);
    return 1;
}
