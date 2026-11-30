/* Integration test for the Kirby (MultiSio) cable mode.
 *
 * A minimal GBA model runs a C port of Nintendo's MultiSio library and of
 * the link code of Kirby & the Amazing Mirror, both taken from the katam
 * decompilation (src/multi_sio.c, src/multi_08030C94.c, src/main.c), on top
 * of FrogGBA's real link code (link.c, link_rel.c, serial.c,
 * serial_msio.c, ...). Two processes = two PSPs, through psp_mock.c.
 *
 * What the "game" does, like Kirby when two players start a game:
 *   0. DETECT   : the multiplayer screen finds the other GBA word by word,
 *                 one transfer per frame (multi_boot_util.c: MultiBoot
 *                 probe 0x62xx, cartridge answer 0x8F51, counter checked 31
 *                 times, "ready" 0x70AE, start 0xE4E4), then ResetMultiSio.
 *   1. CONNECT  : MultiSio on, wait until the other GBA is heard.
 *   2. WORLD    : the master sends 16-byte chunks of its world data with a
 *                 stop-and-wait counter (sub_080324BC / sub_080326C0), with
 *                 the game's timeouts (16 frames without an answer).
 *   3. HANDSHAKE: the 0x20/0x22/0x40/0x41/0x42 handshake (sub_0803169C and
 *                 friends) with its error checks (sub_0803149C: a connected
 *                 player missing for more than 10 frames is fatal) and the
 *                 overall 60 frame timeout (sub_08032888). The slave's 0x42
 *                 is a single frame pulse.
 *   4. SYNC     : lockstep start (sub_080329C8 + sub_08030D4C): 10 frames
 *                 after starting, each side must already hold the other
 *                 player's keys for (its frame - 5), or the link fails.
 *   5. GAME     : the lockstep itself (sub_08030E44 / sub_08030FE0): every
 *                 packet carries the frame number and 8 frames of keys; the
 *                 game stalls when the other player is late and fails after
 *                 16 stalled frames in a row (error 7), on missing keys (6),
 *                 or when the state check bits differ (8, desync).
 *
 * Each side checks that every key it consumes for the other player is the
 * one that player really pressed on that frame (keys are a known function
 * of player and frame), and prints a hash of the game state at a fixed
 * lockstep frame: both sides must print the same one.
 *
 * Usage: LINK_ROLE=host|guest ./kirby_sim <seconds_of_gameplay>
 * Env:   SIM_FPS (emulated frames per second, default 60)
 */
#include "common.h"
#include <time.h>

u16 io_registers[0x400];
u32 cpu_ticks;
char gamepak_filename[256] = "test.gba";
void mock_pump(void);
u64 mock_now_us(void);
extern unsigned long mock_sent, mock_dropped, mock_recv;

static const char *role = "?";
static u32 frame;
enum { PH_BOOT, PH_DETECT, PH_RESET, PH_CONNECT, PH_WORLD, PH_WAIT, PH_HS, PH_SYNC, PH_GAME, PH_DONE };
static int phase = PH_BOOT;

static void sim_fail_info(void);
#define FAIL(...) do { printf("[%s] FAIL frame %u: ", role, frame); printf(__VA_ARGS__); printf("\n"); sim_fail_info(); link_log_stop("sim FAIL"); exit(1); } while (0)
static int sim_debug;
#define DBG(...) do { if (sim_debug) { printf("[%s] f%u t%llu ", role, frame, (unsigned long long)(mock_now_us() / 1000) % 100000); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ---------------------------------------------------------------- GBA model
#define CYCLES_PER_LINE   1232
#define CYCLES_PER_FRAME  (CYCLES_PER_LINE * 228)

static int ie_serial, ie_timer3;
static int tm3_on, tm3_irq;
static s32 tm3_count;
static u16 tm3_reload;

#define R_SIOCNT (io_registers[REG_SIOCNT])
static void w_siocnt(u16 v) { if (serial_mode != SERIAL_MODE_DISABLED) write_siocnt(v); else io_registers[REG_SIOCNT] = v; }
static void w_rcnt(u16 v)   { if (serial_mode != SERIAL_MODE_DISABLED) write_rcnt(v);   else io_registers[REG_RCNT] = v; }

// Timer 3, as FrogGBA's timer_control_high() does it (including the link
// mode speed-up, see main.c).
static void tm3_write_h(u16 v) {
  int en = (v & 0x80) != 0;
  tm3_irq = (v & 0x40) != 0;
  if (en && !tm3_on) {
    s32 period = 0x10000 - tm3_reload;
    if (serial_mode == SERIAL_MODE_SERIAL_MSIO && tm3_irq)
      period /= serialmsio_timer3_speedup();
    tm3_count = period;
  }
  tm3_on = en;
}

// ------------------------------------------------- MultiSio (katam port)
#define MULTI_SIO_BLOCK_SIZE   20
#define MULTI_SIO_SYNC_DATA    0xfefe
#define MULTI_SIO_TIMER_COUNT  (0x10000 - 16777216 / 60 / 16)
#define PKT_HWORDS             14       // sizeof(struct MultiSioPacket) / 2
#define SIO_MULTI_PARENT       8

#define MULTI_SIO_RECV_ID(x)      (0x0001 << (x))
#define MULTI_SIO_CONNECTED_ID(x) (0x0100 << (x))
#define MULTI_SIO_PARENT          0x0080
#define MULTI_SIO_HARD_ERROR      0x1000
#define MULTI_SIO_ID_OVER_ERROR   0x2000

static struct {
  u8 type, state, connectedFlags, recvSuccessFlags;
  u8 syncRecvFlag[4];
  u8 loadSuccessFlag, startFlag;
  u8 hardError, recvFlagsAvailableCounter;
  u8 sendFrameCounter;
  s32 sendBufCounter;
  s32 recvBufCounter[4];
  u16 *nextSendBufp, *currentSendBufp;
  u16 *currentRecvBufp[4], *lastRecvBufp[4], *recvCheckBufp[4];
  u16 sendBuf[2][PKT_HWORDS];
  u16 recvBuf[4][3][PKT_HWORDS];
} msa;

static int sio_id(void) { return (R_SIOCNT >> 4) & 3; }

static void MultiSioInit(u32 connectedFlags) {
  int i;
  ie_serial = 0; ie_timer3 = 0;
  w_rcnt(0);                                 // ST_R_SIO_MASTER_MODE
  w_siocnt(0x2000);                          // *(vu32 *)SIOCNT = SIO_MULTI_MODE
  io_registers[REG_SIOMLT_SEND] = 0;
  w_siocnt(R_SIOCNT | 0x4000 | 3);           // IRQ enable, 115200 bps
  memset(&msa, 0, sizeof(msa));
  msa.connectedFlags = connectedFlags;
  msa.sendBufCounter = -1;
  msa.nextSendBufp = msa.sendBuf[0];
  msa.currentSendBufp = msa.sendBuf[1];
  for (i = 0; i < 4; i++) {
    msa.currentRecvBufp[i] = msa.recvBuf[i][0];
    msa.lastRecvBufp[i] = msa.recvBuf[i][1];
    msa.recvCheckBufp[i] = msa.recvBuf[i][2];
  }
  ie_serial = 1;
}

static void MultiSioStart(void) { if (msa.type) msa.startFlag = 1; }

static void MultiSioSendDataSet(const void *sendp) {
  s32 checkSum = 0; int i;
  u16 *p = msa.nextSendBufp;
  p[0] = (u8)msa.sendFrameCounter |
         (((msa.connectedFlags ^ msa.recvSuccessFlags) & 0xF) << 8) |
         (msa.loadSuccessFlag << 14);
  p[1] = 0;
  memcpy(&p[2], sendp, MULTI_SIO_BLOCK_SIZE);
  for (i = 0; i < PKT_HWORDS - 2; i++) checkSum += p[i];
  p[1] = (u16)(~checkSum - 14);
  if (msa.type) tm3_write_h(0);
  msa.sendBufCounter = -1;
  if (msa.type && msa.startFlag) tm3_write_h(0xC0);
}

static u32 MultiSioRecvDataCheck(void *recvp) {
  u8 syncRecvFlagBak[4]; int i, ii; s32 checkSum; u16 *t;
  for (i = 0; i < 4; i++) {               // (IME off in the real code)
    t = msa.recvCheckBufp[i]; msa.recvCheckBufp[i] = msa.lastRecvBufp[i]; msa.lastRecvBufp[i] = t;
    syncRecvFlagBak[i] = msa.syncRecvFlag[i]; msa.syncRecvFlag[i] = 0;
  }
  msa.recvSuccessFlags = 0;
  msa.loadSuccessFlag = 0;
  for (i = 0; i < 4; i++) {
    checkSum = 0;
    for (ii = 0; ii < PKT_HWORDS - 2; ii++) checkSum += msa.recvCheckBufp[i][ii];
    if (syncRecvFlagBak[i] && (s16)checkSum == -15) {
      msa.recvSuccessFlags |= 1 << i;
      memcpy((u8 *)recvp + i * MULTI_SIO_BLOCK_SIZE, &msa.recvCheckBufp[i][2], MULTI_SIO_BLOCK_SIZE);
    }
    memset(&msa.recvCheckBufp[i][2], 0, MULTI_SIO_BLOCK_SIZE);
  }
  msa.connectedFlags |= msa.recvSuccessFlags;
  return msa.recvSuccessFlags;
}

static u32 MultiSioMain(const void *sendp, void *recvp) {
  u16 cnt = R_SIOCNT;
  int id = (cnt >> 4) & 3, sd = (cnt >> 3) & 1, si = (cnt >> 2) & 1, enable = (cnt >> 7) & 1;
  switch (msa.state) {
    case 0:
      if (!id) {
        if (!sd || enable) break;
        if (!si && msa.sendBufCounter == -1) {
          ie_serial = 0; ie_timer3 = 1;
          w_siocnt(R_SIOCNT & ~0x4000);            // SIO IRQ off
          tm3_reload = MULTI_SIO_TIMER_COUNT; tm3_write_h(0);
          msa.type = SIO_MULTI_PARENT;
          w_siocnt(R_SIOCNT | 0x80);               // Start send
        }
      }
      msa.state = 1;
      // fallthrough
    case 1:
      if (msa.connectedFlags && !msa.loadSuccessFlag) {
        if (msa.recvFlagsAvailableCounter < 8) ++msa.recvFlagsAvailableCounter;
        else msa.state = 2;
      }
      // fallthrough
    case 2:
      MultiSioRecvDataCheck(recvp);
      MultiSioSendDataSet(sendp);
      break;
  }
  ++msa.sendFrameCounter;
  return msa.recvSuccessFlags
       | (msa.type == SIO_MULTI_PARENT) << 7
       | msa.connectedFlags << 8
       | (msa.hardError != 0) << 12
       | (id >= 4) << 13
       | (msa.recvFlagsAvailableCounter >> 3) << 15;
}

static void MultiSioIntr(void) {
  u16 recvTmp[4]; u16 *t; int i;
  for (i = 0; i < 4; i++) recvTmp[i] = io_registers[REG_SIOMULTI0 + i];
  msa.hardError = (R_SIOCNT >> 6) & 1;
  if (msa.sendBufCounter == -1) {
    io_registers[REG_SIOMLT_SEND] = MULTI_SIO_SYNC_DATA;
    t = msa.currentSendBufp; msa.currentSendBufp = msa.nextSendBufp; msa.nextSendBufp = t;
  } else if (msa.sendBufCounter >= 0) {
    io_registers[REG_SIOMLT_SEND] = msa.currentSendBufp[msa.sendBufCounter];
  }
  if (msa.sendBufCounter < PKT_HWORDS - 1) ++msa.sendBufCounter;
  for (i = 0; i < 4; i++) {
    if (recvTmp[i] == MULTI_SIO_SYNC_DATA && msa.recvBufCounter[i] > PKT_HWORDS - 3)
      msa.recvBufCounter[i] = -1;
    else {
      msa.currentRecvBufp[i][msa.recvBufCounter[i]] = recvTmp[i];
      if (msa.recvBufCounter[i] == PKT_HWORDS - 3) {
        t = msa.lastRecvBufp[i]; msa.lastRecvBufp[i] = msa.currentRecvBufp[i]; msa.currentRecvBufp[i] = t;
        msa.syncRecvFlag[i] = 1;
        if (i != sio_id() && phase == PH_HS)
          DBG("  rx complete from %d: unkE=%02X", i, msa.lastRecvBufp[i][9] & 0xFF);
      }
    }
    if (msa.recvBufCounter[i] < PKT_HWORDS - 1) ++msa.recvBufCounter[i];
  }
  if (msa.type == SIO_MULTI_PARENT) {
    tm3_write_h(0);
    w_siocnt(R_SIOCNT | 0x80);
    tm3_write_h(0xC0);
  }
}

// ------------------------------------------------------- Kirby link code
typedef union { u8 b[20]; } SioData;
#define P_U8(d, o)   ((d)->b[o])
static u16 p_u16(const SioData *d, int o) { return d->b[o] | (d->b[o + 1] << 8); }
static void p_set16(SioData *d, int o, u16 v) { d->b[o] = v; d->b[o + 1] = v >> 8; }
static u32 p_u32(const SioData *d, int o) { return p_u16(d, o) | ((u32)p_u16(d, o + 2) << 16); }
static void p_set32(SioData *d, int o, u32 v) { p_set16(d, o, v); p_set16(d, o + 2, v >> 16); }

static SioData gSend, gRecv[4];
static u32 gStatus;
#define NPLAYERS 2
static int my_id;

static u16 keys_of(int player, u32 f) {    // What player "pressed" on frame f
  u32 h = (u32)player * 0x9E3779B1u ^ (f * 0x85EBCA77u);
  h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
  return (u16)(h & 0x3FF);
}

// gUnk_020382D0
struct LsSub { u32 unk0; u16 unk4; };
static struct {
  u32 unk0; u16 unk4; u8 unk6;
  struct LsSub unk20[16];
  struct LsSub unkA0[4][16];
  u8 unk2A0[4], unk2A4[4], unk2A8[4], unk2AC; s8 unk2AD;
} ls;
static int ls_error;                     // gUnk_02038580
static u32 gstate = 0x1234567;           // "world state" (RNG + positions)
static u32 consumed_next = 0, stall_frames = 0, stall_max_run = 0, stall_run = 0, game_frames = 0;
static u32 hash_frame_target = 600, hash_at_target = 0, hash_done = 0;

static void sub_08031C70(u8 r5) {
  memset(gRecv, 0, sizeof(gRecv)); memset(&gSend, 0, sizeof(gSend));
  memset(&ls, 0, sizeof(ls));
  ls.unk6 = r5;
}

// sub_08030D4C
static int ls_sync(int sp) {
  s32 sb = ls.unk0 - 5; int r3;
  for (r3 = 0; r3 < NPLAYERS; ++r3) {
    for (ls.unk2A8[r3] = (ls.unk2A4[r3] - 1) & 0xF; ls.unk2A8[r3] != ls.unk2A4[r3];
         ls.unk2A8[r3] = (ls.unk2A8[r3] - 1) & 0xF)
      if ((u32)sb == ls.unkA0[r3][ls.unk2A8[r3]].unk0) break;
    if (ls.unk2A8[r3] == ls.unk2A4[r3]) { ls.unk4 |= 0x8000; ls_error = 5; return 0; }
    ls.unk2A0[r3] = (ls.unk2A4[r3] - ls.unk2A8[r3]) & 0xF;
  }
  ls.unk4 |= 2;
  if (sp) ls.unk4 |= 8;
  consumed_next = sb;
  return 1;
}

// sub_08030E44
static void ls_build_send(void) {
  if ((ls.unk4 & 1) && !(ls.unk4 & 4)) {
    struct LsSub *r4 = &ls.unk20[ls.unk2AC];
    u16 r5 = 0, h[6] = {0}; u8 i;
    if (ls.unk4 & 8) r5 = (u16)gstate;
    r4->unk0 = ls.unk0;
    r4->unk4 = keys_of(my_id, ls.unk0) | ((r5 << 10) & 0xC00);
    memset(&gSend, 0, sizeof(gSend));
    P_U8(&gSend, 0) = 0x20;
    P_U8(&gSend, 1) = ls.unk6;
    p_set32(&gSend, 16, r4->unk0);
    {
      u8 r = ls.unk2AC; u16 v[8];
      for (i = 0; i < 8; i++) { v[i] = ls.unk20[r].unk4; r = (r - 1) & 0xF; }
      h[0] = v[0] | (v[1] << 12);
      h[1] = (v[1] >> 4) | (v[2] << 8);
      h[2] = (v[2] >> 8) | (v[3] << 4);
      h[3] = v[4] | (v[5] << 12);
      h[4] = (v[5] >> 4) | (v[6] << 8);
      h[5] = (v[6] >> 8) | (v[7] << 4);
    }
    for (i = 0; i < 6; i++) p_set16(&gSend, 2 + i * 2, h[i]);
    ls.unk2AC = (ls.unk2AC + 1) & 0xF;
  }
}

static void ls_fail(int code) { ls.unk4 |= 0x8000; ls_error = code; }

// sub_08030FE0 (+ the game "consuming" the keys)
static int ls_recv(void) {
  int sb; s8 sp00; u32 r1, r7;
  if (!(ls.unk4 & 1)) return 1;
  for (sb = 0; sb < NPLAYERS; ++sb) {
    if (my_id == sb) {
      struct LsSub *r5 = &ls.unk20[(ls.unk2AC - 1) & 0xF];
      u32 r4 = ls.unk2A4[sb];
      r1 = (r4 - 1) & 0xF;
      if (ls.unkA0[sb][r1].unk0 != r5->unk0) {
        ls.unkA0[sb][r4] = *r5;
        ls.unk2A4[sb] = (ls.unk2A4[sb] + 1) & 0xF;
      }
    } else {
      const SioData *r5 = &gRecv[sb];
      u32 f = p_u32(r5, 16); u16 hw[6]; int k;
      struct LsSub *e;
      for (k = 0; k < 6; k++) hw[k] = p_u16(r5, 2 + k * 2);
      r1 = (ls.unk2A4[sb] - 1) & 0xF;
      sp00 = (s8)(f - ls.unkA0[sb][r1].unk0);
      r7 = (ls.unk2A4[sb] + sp00 - 1) & 0xF;
      e = &ls.unkA0[sb][r7];             e->unk0 = f;     e->unk4 = hw[0];
      r7 = (r7 - 1) & 0xF; e = &ls.unkA0[sb][r7]; e->unk0 = f - 1; e->unk4 = (hw[0] >> 12) | (hw[1] << 4);
      r7 = (r7 - 1) & 0xF; e = &ls.unkA0[sb][r7]; e->unk0 = f - 2; e->unk4 = (hw[1] >> 8) | (hw[2] << 8);
      r7 = (r7 - 1) & 0xF; e = &ls.unkA0[sb][r7]; e->unk0 = f - 3; e->unk4 = hw[2] >> 4;
      r7 = (r7 - 1) & 0xF; e = &ls.unkA0[sb][r7]; e->unk0 = f - 4; e->unk4 = hw[3];
      r7 = (r7 - 1) & 0xF; e = &ls.unkA0[sb][r7]; e->unk0 = f - 5; e->unk4 = (hw[3] >> 12) | (hw[4] << 4);
      r7 = (r7 - 1) & 0xF; e = &ls.unkA0[sb][r7]; e->unk0 = f - 6; e->unk4 = (hw[4] >> 8) | (hw[5] << 8);
      r7 = (r7 - 1) & 0xF; e = &ls.unkA0[sb][r7]; e->unk0 = f - 7; e->unk4 = hw[5] >> 4;
      if (sp00 > 0) ls.unk2A4[sb] = (ls.unk2A4[sb] + sp00) & 0xF;
      for (r7 = (ls.unk2A8[sb] - 1) & 0xF; r7 != ls.unk2A4[sb]; r7 = (r7 - 1) & 0xF) {
        ls.unkA0[sb][r7].unk0 = 0xFFFF; ls.unkA0[sb][r7].unk4 = 0xFFFF;
      }
      if (ls.unk4 & 2) {
        if (P_U8(r5, 0) != 0x20) { ls_fail(3); return 0; }
        if (ls.unk6 != P_U8(r5, 1)) { ls_fail(4); return 0; }
        if (ls.unkA0[sb][ls.unk2A8[sb]].unk4 == 0xFFFF) { ls_fail(6); return 0; }
      }
    }
  }
  if (ls.unk4 & 2) {
    int stall = 0;
    ls.unk4 &= ~4;
    for (sb = 0; sb < NPLAYERS; ++sb) {
      if (my_id != sb) {
        u8 r0; s8 d = (s8)(ls.unkA0[sb][(ls.unk2A4[sb] - 1) & 0xF].unk0 - ls.unkA0[sb][ls.unk2A8[sb]].unk0);
        r0 = ls.unk2A0[sb];
        d = (s8)r0 - d;
        r0 = d + 1;
        if (r0 <= 2) continue;
        if (d > 1) { stall = 1; break; }
      }
    }
    if (stall) { ls.unk4 |= 4; ++ls.unk2AD; }
    else { if (ls.unk2AD < 0) ++ls.unk2AD; else ls.unk2AD = 0; }
  }
  if (!(ls.unk4 & 4)) {
    if (ls.unk4 & 2) {
      u32 sp04 = 0xFFFF, sl = 0, mix = 0;
      for (sb = 0; sb < NPLAYERS; ++sb) {
        struct LsSub *e = &ls.unkA0[sb][ls.unk2A8[sb]];
        // Test: the keys consumed must be what that player pressed then.
        if (e->unk0 != consumed_next)
          FAIL("player %d: consumed frame %u, expected %u", sb, e->unk0, consumed_next);
        if ((e->unk4 & 0x3FF) != keys_of(sb, e->unk0))
          FAIL("player %d: wrong keys for frame %u (%03X, expected %03X)", sb, e->unk0,
               e->unk4 & 0x3FF, keys_of(sb, e->unk0));
        sp04 &= e->unk4 & 0xC00;
        sl |= e->unk4 & 0xC00;
        mix = mix * 31 + (e->unk4 & 0x3FF);
        ls.unk2A8[sb] = (ls.unk2A8[sb] + 1) & 0xF;
      }
      if ((ls.unk4 & 8) && sp04 != sl) { ls_fail(8); return 0; }
      // The game advances its world with everybody's keys.
      gstate = gstate * 1103515245u + 12345u + mix;
      if (consumed_next == hash_frame_target) { hash_at_target = gstate; hash_done = 1; }
      consumed_next++;
    } else goto inc;
  }
  if (ls.unk4 & 2) {
    if (ls.unk2AD > 0x10) { ls_fail(7); return 0; }
  }
inc:
  if (!(ls.unk4 & 4)) ++ls.unk0;
  return 1;
}

// Handshake (sub_0803149C, sub_0803169C ... sub_08031BB0, sub_08032888)
static struct {
  int func;            // 0: 0803169C, 1: 08031764, 2: 08031860, 3: 080319F0, 4: 08031AA8, 5: 08031BB0, 6: 08031D00
  int unkC, unk18, unk1A;
  u16 unk10[4];
  s16 unk04;           // gUnk_020382A0.unk04: result
  u8 unk06;
  u8 unk28, unk29;
  u32 seeds[4];
  int unk1E, unk20;    // sub_08032888 counters
  int restarts;
} hs;
#define HS_GAME_ID 1
static u32 my_seed;

static void hs_send_pat2(u8 unkE, u16 unkC) {
  P_U8(&gSend, 0) = 2; P_U8(&gSend, 1) = HS_GAME_ID; p_set16(&gSend, 2, 0x123);
  p_set32(&gSend, 4, my_seed); p_set32(&gSend, 8, 0xABCD);   // unk4: seed + world checksum
  p_set16(&gSend, 12, unkC); P_U8(&gSend, 14) = unkE;
}
static u16 send_unkC(void) { return p_u16(&gSend, 12); }

static s16 hs_count_players(void) {      // sub_080315B8
  int i; s16 ret = 0;
  hs.unk28 = 0; hs.unk29 = 0;
  for (i = 0; i < 4; ++i) {
    if (sio_id() == i) { hs.unk28 = i + 1; ++hs.unk29; p_set16(&gSend, 12, send_unkC() | (1 << i)); }
    else if (MULTI_SIO_CONNECTED_ID(i) & gStatus) {
      hs.unk28 = i + 1;
      if (P_U8(&gRecv[i], 0) == 2) {
        if (P_U8(&gRecv[i], 1) != HS_GAME_ID) ret = -5;
        else switch (P_U8(&gRecv[i], 14)) {
          case 0x20: case 0x40: case 0x41: ++hs.unk29; p_set16(&gSend, 12, send_unkC() | (1 << i)); break;
        }
      }
    }
  }
  return ret;
}

static void hs_copy_seeds(void) {
  int i;
  for (i = 0; i < 4; i++) hs.seeds[i] = (sio_id() == i) ? my_seed : p_u32(&gRecv[i], 4);
}

static s32 hs_func(void) {
  s32 r; int i;
  switch (hs.func) {
    case 0:   // sub_0803169C
      hs_send_pat2(0, 0);
      hs.unk06 &= ~3;
      if (sio_id() == 0 && (gStatus & MULTI_SIO_PARENT) && (MULTI_SIO_RECV_ID(sio_id()) & gStatus)) { hs.unk06 |= 1; hs.func = 1; }
      else if (sio_id() != 0 && !(gStatus & MULTI_SIO_PARENT) && (MULTI_SIO_RECV_ID(sio_id()) & gStatus)) { hs.unk06 |= 2; hs.func = 3; }
      return 0;
    case 1:   // sub_08031764 (master, 0x20)
      hs_send_pat2(0x20, 1);
      if (sio_id() != 0 || !(gStatus & MULTI_SIO_PARENT) || !(MULTI_SIO_RECV_ID(sio_id()) & gStatus)) { hs.unk06 &= ~3; hs.func = 0; return -1; }
      if ((r = hs_count_players())) return r;
      if (hs.unk28 == hs.unk29 && hs.unk28 > 1) {
        if (hs.unk06 & 4) { hs_copy_seeds(); hs.func = 2; }
        return 1;
      }
      return 0;
    case 2: { // sub_08031860 (master, 0x22)
      s16 sp00 = 0; u16 c = send_unkC() | 1;
      hs_send_pat2(0x22, c);
      if (sio_id() != 0 || !(gStatus & MULTI_SIO_PARENT) || !(MULTI_SIO_RECV_ID(sio_id()) & gStatus)) { hs.unk06 &= ~3; hs.func = 0; return -1; }
      for (i = 0; i < hs.unk28; ++i) {
        if (sio_id() == i) c |= (1 << i) | (0x10 << i);
        else if (MULTI_SIO_CONNECTED_ID(i) & gStatus) {
          if (P_U8(&gRecv[i], 0) == 2) {
            if (P_U8(&gRecv[i], 1) != HS_GAME_ID) sp00 = -5;
            else if (p_u16(&gRecv[i], 2) != 0x123) sp00 = -6;
            else switch (P_U8(&gRecv[i], 14)) {
              case 0x40: case 0x41: c |= 1 << i; break;
              case 0x42: c |= (1 << i) | (0x10 << i); break;
            }
          }
        }
      }
      p_set16(&gSend, 12, c);
      if (sp00) return sp00;
      for (i = 0; i < hs.unk28; ++i) if (!(c & (0x10 << i))) break;
      if (i != hs.unk28) return 1;
      hs.func = 6; return 2;
    }
    case 3:   // sub_080319F0 (slave, 0x40)
      hs_send_pat2(0x40, 0);
      if (sio_id() == 0 || (gStatus & MULTI_SIO_PARENT) || !(MULTI_SIO_RECV_ID(sio_id()) & gStatus)) { hs.unk06 &= ~3; hs.func = 0; return -1; }
      if (P_U8(&gRecv[0], 0) == 2) {
        if ((r = hs_count_players())) return r;
        if (P_U8(&gRecv[0], 14) == 0x20 && ((p_u16(&gRecv[0], 12) >> sio_id()) & 1)) hs.func = 4;
      }
      return 0;
    case 4:   // sub_08031AA8 (slave, 0x41)
      hs_send_pat2(0x41, 0);
      if (sio_id() == 0 || (gStatus & MULTI_SIO_PARENT) || !(MULTI_SIO_RECV_ID(sio_id()) & gStatus)) { hs.unk06 &= ~3; hs.func = 0; return -1; }
      if (P_U8(&gRecv[0], 0) != 2) return -1;
      if ((r = hs_count_players())) return r;
      if (P_U8(&gRecv[0], 14) == 0x22) { hs_copy_seeds(); hs.func = 5; hs.unk1A = 2; P_U8(&gSend, 14) = 0x42; }
      return 0;
    case 5:   // sub_08031BB0 (slave: 0x42 pulse, then 0x41 x2, then 0x42)
      if (hs.unk1A) { --hs.unk1A; hs_send_pat2(0x41, 0); return 0; }
      hs.unkC = 1; hs_send_pat2(0x42, 0); return 2;
    case 6:   // sub_08031D00
      hs.unkC = 1; hs_send_pat2(0x22, send_unkC()); return 2;
  }
  return 0;
}

static void hs_task(void) {              // sub_0803149C
  int i;
  if (hs.unkC) return;
  if (gStatus & MULTI_SIO_HARD_ERROR) FAIL("handshake: hard error");
  if (gStatus & MULTI_SIO_ID_OVER_ERROR) FAIL("handshake: id over");
  if (!(gStatus & 0x0F00)) {
    if (hs.unk18 > 8) { hs.unk04 = -1; hs.unkC = 1; return; }
    ++hs.unk18;
  } else hs.unk18 = 0;
  for (i = 0; i < 4; ++i) {
    if ((MULTI_SIO_CONNECTED_ID(i) & gStatus) && !(MULTI_SIO_RECV_ID(i) & gStatus)) {
      if (hs.unk10[i] > 10) { hs.unk04 = -4; hs.unkC = 1; return; }
      ++hs.unk10[i];
    } else hs.unk10[i] = 0;
  }
  hs.unk04 = (s16)hs_func();
  hs.unk06 &= ~4;
}

static void hs_start(void) {             // sub_08032818 -> sub_08030C94
  memset(gRecv, 0, sizeof(gRecv)); memset(&gSend, 0, sizeof(gSend));
  int restarts = hs.restarts, unk1E = hs.unk1E;
  memset(&hs, 0, sizeof(hs));
  hs.restarts = restarts; hs.unk1E = unk1E;
  MultiSioStart();
}

// ---------------------------------------------------------------- phases
static u32 phase_frame = 0;
static int connect_ok = 0;
#define WORLD_CHUNKS 40
static struct { int chunk, unk1E; } world;
static u32 enable_at, game_seconds;
static u32 sync_wait;
static u32 done_at;
static u32 pause_left, paused_once;   // both games pause together (a save)
static u32 t_world, t_hs, t_hs_done, t_sync, t_game;

static void set_phase(int p) { phase = p; phase_frame = 0; }

static u8 world_byte(int chunk, int i) { return (u8)(chunk * 37 + i * 11 + 5); }

static void world_master(void) {         // sub_080324BC
  int i;
  if (!P_U8(&gSend, 2)) P_U8(&gSend, 2) = 1;
  if ((u8)(P_U8(&gSend, 2) + 1) == P_U8(&gRecv[1], 2)) {
    world.unk1E = 0;
    ++P_U8(&gSend, 2);
    if (++world.chunk >= WORLD_CHUNKS) { set_phase(PH_WAIT); return; }   // sub_08032CA8
  } else if (P_U8(&gRecv[1], 0) != 3) world.unk1E = 0;   // slave not in the transfer screen yet
  else if (world.unk1E++ > 0x10) FAIL("world data: no answer from the slave for 17 frames (chunk %d)", world.chunk);
  P_U8(&gSend, 0) = 3;
  for (i = 0; i < 16; i++) P_U8(&gSend, 4 + i) = world_byte(world.chunk, i);
}

static void world_slave(void) {          // sub_080326C0
  int i;
  const SioData *ip = &gRecv[0];
  if (!P_U8(ip, 2)) { if (world.unk1E++ > 0x40) FAIL("world data: nothing from the master for 65 frames"); }
  else if (P_U8(ip, 2) != P_U8(&gSend, 2)) { if (world.unk1E++ > 0x10) FAIL("world data: master stuck for 17 frames (chunk %d)", world.chunk); }
  else {
    world.unk1E = 0;
    for (i = 0; i < 16; i++)
      if (P_U8(ip, 4 + i) != world_byte(world.chunk, i)) FAIL("world data corrupted (chunk %d)", world.chunk);
    ++P_U8(&gSend, 2);
    if (++world.chunk >= WORLD_CHUNKS) { set_phase(PH_WAIT); return; }   // sub_08032CA8
  }
}


// ------------------------------------------- player detection (katam port)
// multi_boot_util.c: sub_0803024C, sub_080302EC, sub_0803040C, sub_08030898,
// sub_08030B38, sub_08030C40, sub_08030C1C, and the menu task sub_08031DF0.
static struct {
  u8 unk00, unk01, unk02, unk03;
  u16 unk06, unk08, unk0A, unk0C, unk0E;
  u16 unk1E[3];
  u8 unk24, unk25;
  u16 unk28;
  u8 unk2A, unk2B;
  u16 data[4];                           // gMultiBootDataRecv
} mbs;
static int det_state = -1;               // gUnk_0300050C
static struct { u16 unk54, unk56; u32 unk58, unk20; int restarts; } menu;
static u32 det_reset_wait;
static u32 t_detect;

static void det_start(void) {            // sub_08031D24 + sub_0803024C
  memset(&mbs, 0, sizeof(mbs));
  w_rcnt(0);
  mbs.unk08 = 0x100; mbs.unk06 = mbs.unk08;
  det_state = 0;
  w_siocnt(0x2000);
  w_siocnt(R_SIOCNT | 0x4000 | 3);
  io_registers[REG_SIOMLT_SEND] = 0;
  ie_serial = 1;
  menu.unk54 = mbs.unk06; menu.unk56 = mbs.unk08; menu.unk58 = 0; menu.unk20 = 0;
}

static void det_stop(void) {             // sub_08030B38
  det_state = -1;
  w_siocnt(R_SIOCNT & 0xBFFF);
  io_registers[REG_SIOMLT_SEND] = 0x8F52;
  mbs.unk02 = 0; mbs.unk01 = 0;
  ie_timer3 = 0;
}

static void det_irq(void) {              // sub_08030898
  int i; s32 r8; u8 r5;
  u16 cnt = R_SIOCNT;
  mbs.unk28 = cnt;
  for (i = 0; i < 4; i++) mbs.data[i] = io_registers[REG_SIOMULTI0 + i];
  mbs.unk00 = (cnt & 0x30) >> 4;
  mbs.unk03 = (mbs.unk03 & 0xBF) | (cnt & 0x40);
  if (det_state == 2 || det_state == 0) {
    if (R_SIOCNT & 4) io_registers[REG_SIOMLT_SEND] = 0x8F51;
    if (mbs.data[1] == 0xFFFF) mbs.unk24 = 0;
    for (i = 0; i < 3; i++) {
      if (mbs.data[1 + i] != mbs.unk1E[i]) mbs.unk24 = 0;
      mbs.unk1E[i] = mbs.data[1 + i];
    }
    if (++mbs.unk24 < 0x1E) return;
    mbs.unk24 = 0x1E;
  } else {
    if (mbs.data[0] == 0xE4E4) { io_registers[REG_SIOMLT_SEND] = 0xE4E4; mbs.unk02 = 3; return; }
    if (!(cnt & 4)) {
      if (mbs.unk0A > 0x13) mbs.unk02 = 2;
    } else {
      mbs.unk08 = (mbs.unk08 + 1) & 0x1FFF;
      if (mbs.unk08 < 0x100) mbs.unk08 = 0x100;
      if (mbs.unk08 == (mbs.data[0] & 0x1FFF)) {
        if (mbs.unk0A > 3) {
          if (mbs.unk0C != (mbs.data[0] & 0xE000)) {
            if (mbs.data[0] & 0xE000) { mbs.unk03 |= 1; mbs.unk0A = 0; }
          } else { mbs.unk03 &= 0xFE; ++mbs.unk0A; }
        } else ++mbs.unk0A;
      } else mbs.unk0A = 0;
      mbs.unk08 = mbs.data[0];
      if (mbs.unk0A > 0x1E) { mbs.unk02 = 2; io_registers[REG_SIOMLT_SEND] = 0x70AE; }
      else { mbs.unk02 = 0; io_registers[REG_SIOMLT_SEND] = 0x8F51; }
    }
    mbs.unk01 = 1;
    r5 = 1;
    r8 = mbs.unk0E;
    mbs.unk0E = 0;
    for (i = 1; i < 4; ++i) {
      if (mbs.data[i] == 0xFFFF) mbs.unk0E |= 1 << i;
      if (!((r8 >> i) & 1)) {
        if (mbs.data[i] == 0x70AE) {
          if (mbs.data[i - 1] == 0xFFFF) { r5 = 0; mbs.unk02 = 1; }
          if (r5) ++mbs.unk01; else mbs.unk01 = 1;
        } else if (mbs.data[i] == 0x8F51) {
          mbs.unk02 = 1;
          if (mbs.data[i - 1] == 0xFFFF) { r5 = 0; mbs.unk0A = 0; }
        } else r5 = 0;
      } else r5 = 0;
    }
  }
}

static void det_state0(void) {           // sub_080302EC
  u16 bkp = R_SIOCNT; int i; u32 r3;
  if (!(R_SIOCNT & 4)) {                 // master: MultiBootMain probing, no client
    if (!(R_SIOCNT & 0x80)) { io_registers[REG_SIOMLT_SEND] = 0x6200; w_siocnt(R_SIOCNT | 0x80); }
  }
  mbs.unk25 = 0;
  if (!(bkp & 8)) {
    if (bkp & 0x80) return;
    mbs.unk03 = 0; mbs.unk25 = 0; mbs.unk24 = 0;
  } else {
    if (mbs.unk24 < 0x1E) return;
    r3 = 0;
    for (i = 0; i < 3; ++i) {
      u16 r0 = mbs.unk1E[i] & 0xFFF0;
      if (r0 == 0x7200) r3 |= 1;
      if (r0 == 0x8F50) r3 |= 2;
    }
    mbs.unk25 = r3;
    if ((r3 & 1) && (r3 & 2)) mbs.unk03 |= 2;
    else {
      mbs.unk2A = 0; mbs.unk02 = 0; mbs.unk0A = 0;
      if (mbs.unk25 == 1) det_state = 2;
      else if (mbs.unk25 == 2) { det_state = 1; DBG("detect: other GBA found, multi-cartridge mode"); }
    }
  }
}

static void det_reset_vars(void) {
  mbs.unk01 = 0; mbs.unk25 = 0; mbs.unk24 = 0; mbs.unk02 = 0; mbs.unk2A = 0; det_state = 0;
}

static void det_state1(void) {           // sub_0803040C
  u16 bkp = R_SIOCNT;
  if ((mbs.unk28 & 0x40) || !(mbs.unk28 & 8)) { det_reset_vars(); return; }
  if (!(mbs.unk28 & 4) && (bkp & 0xFC) != 0x08) { det_reset_vars(); return; }
  if (mbs.data[0] == 0xE4E4 && (mbs.unk28 & 4)) return;
  if (mbs.unk2B) { io_registers[REG_SIOMLT_SEND] = 0xE4E4; w_siocnt(R_SIOCNT | 0x80); return; }
  if (mbs.unk2A) {
    if (mbs.unk02 != 2 || mbs.unk01 == 1) { det_reset_vars(); return; }
  } else if (mbs.unk02 == 2) mbs.unk2A = 1;
  if (mbs.data[0] == 0xE4E4) return;
  if (!(mbs.unk28 & 4)) {
    if ((bkp & 0xFC) != 0x08) mbs.unk02 = 0;
    mbs.unk06 = (mbs.unk06 + 1) & 0x1FFF;
    if (mbs.unk06 <= 0xFF) mbs.unk06 = 0x100;
    io_registers[REG_SIOMLT_SEND] = mbs.unk06 | mbs.unk0C;
    if (!(mbs.unk28 & 0x4000)) mbs.unk02 = 0;
    else { ++mbs.unk0A; w_siocnt(R_SIOCNT | 0x80); }
  } else {
    if (mbs.unk06 == mbs.unk08) { mbs.unk02 = 0; mbs.unk03 &= 0xFE; }
    mbs.unk06 = mbs.unk08;
  }
}

static void det_frame(void) {            // sub_08030C40(1) + sub_08031DF0
  if (det_state != -1 && mbs.unk02 != 3) {
    mbs.unk0C = 1 << 13;
    if (det_state == 0) det_state0();
    else if (det_state == 1) det_state1();
    else FAIL("detect: single-cartridge (download) mode chosen");
  }
  if (mbs.unk01 > 1 && mbs.unk02 == 3 && det_state == 1) {
    DBG("detect: start (players %u, id %u)", mbs.unk01, mbs.unk00);
    det_stop();
    MultiSioInit(0);                     // sub_08032BEC: ResetMultiSio
    det_reset_wait = 0;
    set_phase(PH_RESET);
    return;
  }
  if (menu.unk54 != mbs.unk06 || menu.unk56 != mbs.unk08) {
    menu.unk54 = mbs.unk06; menu.unk56 = mbs.unk08; menu.unk58 = 0;
  } else {
    if (menu.unk58 > 180) { det_stop(); menu.restarts++; DBG("detect: restart"); det_start(); return; }
    ++menu.unk58;
  }
  if (mbs.unk03 & 1) FAIL("detect: error flag (the other GBA is in another mode)");
  else if (!mbs.unk03) {
    if (!mbs.unk00 && det_state == 1) {
      if (mbs.unk02 == 2) {
        if (menu.unk20 > 90) {           // "press START": the host's player starts
          if (mbs.unk2B == 0 && mbs.unk02 == 2) { mbs.unk2B = 1; DBG("detect: host presses start"); }
        } else ++menu.unk20;
      } else menu.unk20 = 0;
    } else if (det_state == 2) FAIL("detect: single-cartridge mode");
  } else { det_stop(); menu.restarts++; det_start(); }
}

static void game_frame(void) {
  frame++; phase_frame++;

  if (phase == PH_BOOT) {
    if (frame == 1) MultiSioInit(0);
    if (frame >= enable_at) { t_detect = frame; det_start(); set_phase(PH_DETECT); }
    return;
  }
  if (phase == PH_DETECT) {
    det_frame();
    if (phase_frame > 60 * 30) FAIL("detect: never found the other GBA (state %d, unk02=%u, unk01=%u)", det_state, mbs.unk02, mbs.unk01);
    return;
  }
  if (phase == PH_RESET) {               // sub_08032D3C: 9 frames, then EnableMultiSio
    if (++det_reset_wait > 8) { MultiSioInit(0); set_phase(PH_CONNECT); memset(&gSend, 0, sizeof(gSend)); P_U8(&gSend, 0) = 1; }
    return;
  }

  // Both games stop their main loop for a while at the same lockstep frame,
  // like when they save: no MultiSioMain(), no packets.
  if (pause_left) { pause_left--; if (!pause_left) DBG("pause over"); return; }

  // GameLoop(): sub_08030E44, MultiSioMain, sub_08030FE0, then the tasks.
  if (phase >= PH_SYNC) ls_build_send();
  gStatus = MultiSioMain(&gSend, gRecv);
  MultiSioStart();
  if (phase >= PH_SYNC && !(done_at && ls_error) && !ls_recv() && !done_at)
    FAIL("Kirby link error %d (3: bad packet, 5: sync, 6: missing keys, 7: stalled too long, 8: desync)", ls_error);

  switch (phase) {
    case PH_CONNECT:
      if (gStatus & MULTI_SIO_RECV_ID(my_id ^ 1)) connect_ok++;
      if (connect_ok >= 10) {
        t_world = frame; set_phase(PH_WORLD); memset(&gSend, 0, sizeof(gSend));
        if (my_id) { P_U8(&gSend, 0) = 3; P_U8(&gSend, 1) = 2; P_U8(&gSend, 2) = 1; }
      }
      if (phase_frame > 1200) FAIL("never saw the other GBA");
      break;
    case PH_WORLD:
      if (my_id == 0) world_master(); else world_slave();
      break;
    case PH_WAIT:                        // sub_08032E08: 9 frames, send buffer kept
      if (phase_frame >= 9) { t_hs = frame; set_phase(PH_HS); hs_start(); hs.unk1E = 60; }
      break;
    case PH_HS: {
      s16 r0;
      hs_task();
      r0 = hs.unk04;
      DBG("hs func=%d r=%d send unkE=%02X peer unkE=%02X recv=%X", hs.func, r0, P_U8(&gSend, 14), P_U8(&gRecv[my_id ^ 1], 14), gStatus & 0xF);
      if (--hs.unk1E < 0) FAIL("handshake: 60 frame timeout (func %d, %d restarts)", hs.func, hs.restarts);
      if (r0 == 2) {
        if (hs.unk28 != NPLAYERS) FAIL("handshake: %u players", hs.unk28);
        if (hs.seeds[0] != 0x1111 || hs.seeds[1] != 0x2222) FAIL("handshake: seeds %X %X", hs.seeds[0], hs.seeds[1]);
        t_hs_done = frame;
        // sub_080329C8: start the lockstep
        sub_08031C70(1); ls.unk4 |= 1; sync_wait = 0;
        set_phase(PH_SYNC);
      } else if (r0 == 1) { if (hs.unk20++ > 8) hs.unk06 |= 4; }
      else if (r0 < 0) { hs.restarts++; printf("[%s] handshake restart (%d) at frame %u\n", role, r0, frame); hs_start(); }
      else hs.unk20 = 0;
      break;
    }
    case PH_SYNC:
      DBG("sync wait %u: unk0=%u peer latest frame=%u", sync_wait, ls.unk0,
          ls.unkA0[my_id ^ 1][(ls.unk2A4[my_id ^ 1] - 1) & 0xF].unk0);
      if (sync_wait++ > 8) {             // sub_08032A80
        if (!ls_sync(1)) FAIL("lockstep sync failed (error 5): the other player's frame %u was not here yet", ls.unk0 - 5);
        t_sync = frame; set_phase(PH_GAME);
        printf("[%s] lockstep sync at frame %u: margin set to %u (peer latest frame %u, needed %u)\n", role, frame, ls.unk2A0[my_id ^ 1], ls.unkA0[my_id ^ 1][(ls.unk2A4[my_id ^ 1] - 1) & 0xF].unk0, ls.unk0 - 5);
      }
      break;
    case PH_GAME:
      if (done_at) break;                // keep playing so the other side can finish too
      if (!paused_once && getenv("SIM_SAVE_PAUSE") && consumed_next >= 300) {
        paused_once = 1; pause_left = (u32)atoi(getenv("SIM_SAVE_PAUSE"));
        printf("[%s] both games pause for %u frames (save) at lockstep frame %u\n", role, pause_left, consumed_next);
      }
      game_frames++;
      if (ls.unk4 & 4) { stall_frames++; if (++stall_run > stall_max_run) stall_max_run = stall_run; }
      else stall_run = 0;
      if (game_frames >= game_seconds * 60) done_at = frame;
      break;
  }
}

static void sim_fail_info(void) {
  printf("[%s]   timeline: world@%u hs@%u hs_done@%u sync@%u, phase %d\n", role, t_world, t_hs, t_hs_done, t_sync, phase);
}

static void run_cycles(s32 n) {
  while (n > 0) {
    s32 step = n < 256 ? n : 256;
    u32 se = (serial_mode != SERIAL_MODE_DISABLED) ? serial_next_event() : ~0u;
    if (se < (u32)step) step = se ? (s32)se : 1;
    if (tm3_on && tm3_count < step) step = tm3_count > 0 ? tm3_count : 1;
    cpu_ticks += step; n -= step;
    if (serial_mode != SERIAL_MODE_DISABLED && update_serial(step) && ie_serial) {
      if (det_state != -1) det_irq(); else MultiSioIntr();
    }
    if (tm3_on) {
      tm3_count -= step;
      if (tm3_count <= 0) { tm3_count += 0x10000 - tm3_reload; if (tm3_irq && ie_timer3) MultiSioIntr(); }
    }
  }
}

static void sleep_until_us(u64 t) {
  for (;;) {
    u64 now = mock_now_us();
    if (now >= t) return;
    if (t - now > 2000) sceKernelDelayThread((u32)(t - now - 1000)); else sceKernelDelayThread(100);
  }
}

int main(int argc, char **argv) {
  const char *r = getenv("LINK_ROLE");
  int as_host = r && !strcmp(r, "host");
  double fps = getenv("SIM_FPS") ? atof(getenv("SIM_FPS")) : 60.0;
  u64 frame_us = (u64)(1000000.0 / fps), t_next;
  u32 waits_before = 0;
  role = as_host ? "host" : "guest";
  sim_debug = getenv("SIM_DEBUG") != NULL;
  game_seconds = argc > 1 ? atoi(argv[1]) : 20;
  setvbuf(stdout, NULL, _IONBF, 0);
  if (getenv("LINK_LOGDIR")) snprintf(main_path, sizeof(main_path), "%s/", getenv("LINK_LOGDIR"));
  if (getenv("LINK_MODE")) option_link_mode = atoi(getenv("LINK_MODE"));

  io_registers[REG_RCNT] = 0x800F;
  io_registers[REG_SIOCNT] = 0x0004;
  my_seed = as_host ? 0x1111 : 0x2222;
  enable_at = as_host ? 30 : 75;          // the players enter the menu at different times

  link_game_loaded("B8KP", "KIRBY AM");
  if (!link_connect(as_host)) { printf("[%s] connect failed: %s\n", role, link_status_line1()); return 2; }
  printf("[%s] %s\n", role, link_status_line1());
  if (serial_mode != SERIAL_MODE_SERIAL_MSIO) FAIL("wrong serial mode %d", serial_mode);
  my_id = netplay_client_id;

  t_next = mock_now_us();
  while (!(done_at && frame >= done_at + 180)) {
    if (frame > 60 * (60 + game_seconds)) FAIL("too slow: phase %d", phase);
    {
      // The game reaches MultiSioMain() some time after the vblank starts
      // (input, other work): 0..40 lines, so our packet is sometimes still
      // being sent when FrogGBA's per-frame link update runs (line 228).
      s32 pre = (rand() % 41) * CYCLES_PER_LINE;
      run_cycles(pre);
      game_frame();
      run_cycles(68 * CYCLES_PER_LINE - pre);
    }
    link_frame_update();                  // FrogGBA: vcount 227 -> 0
    mock_pump();
    if (!link_is_active()) FAIL("session closed");
    run_cycles(160 * CYCLES_PER_LINE);    // visible lines
    t_next += frame_us;
    {
      u64 now = mock_now_us();
      if (now > t_next + 2 * frame_us) t_next = now;   // like synchronize(): no catch up
    }
    sleep_until_us(t_next);
  }

  (void)waits_before;
  printf("[%s] timeline: detect@%u world@%u hs@%u hs_done@%u sync@%u (frames), detect restarts %d, handshake restarts %d\n",
         role, t_detect, t_world, t_hs, t_hs_done, t_sync, menu.restarts, hs.restarts);
  printf("[%s] gameplay %u frames, stalled %u (longest run %u), keys verified up to frame %u\n",
         role, game_frames, stall_frames, stall_max_run, consumed_next);
  printf("[%s] mock: sent=%lu dropped=%lu recv=%lu\n", role, mock_sent, mock_dropped, mock_recv);
  if (!hash_done) FAIL("did not reach lockstep frame %u", hash_frame_target);
  printf("[%s] HASH frame=%u state=%08X\n", role, hash_frame_target, hash_at_target);

  // Keep the session up a little so the peer can finish too.
  {
    u64 end = mock_now_us() + 500000;
    while (mock_now_us() < end) { link_menu_tick(); mock_pump(); sceKernelDelayThread(2000); }
  }
  printf("[%s] PASS\n", role);
  link_shutdown();
  return 0;
}
