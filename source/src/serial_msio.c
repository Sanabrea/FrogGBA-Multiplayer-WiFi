/* FrogGBA - Link over ad-hoc
 *
 * Link cable emulation for games built on Nintendo's "MultiSio" library
 * (AGB SDK multi-play communication), such as Kirby & the Amazing Mirror.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 */

// How the MultiSio library works (from the katam decompilation of Kirby &
// the Amazing Mirror, src/multi_sio.c and asm/multi_sio_asm.s):
//
// - The link port is in Multiplayer mode (16-bit words, 115200 bps).
// - Once per frame the game calls MultiSioMain(), which builds a packet
//   (frame counter + flags, checksum, BLOCK_SIZE bytes of game data and two
//   "overrun" words) and checks the packets received during the last frame.
// - The master sends one word per Timer 3 interrupt, about 16 per frame:
//   the sync word (0xFEFE) and then the packet words. Every GBA (master and
//   slaves) shifts out its own word in the same transfer and receives the
//   words of every other GBA, like with any multiplayer transfer.
// - The receiver of each player stores words after a sync word. When word
//   number PKT-3 arrives, the packet is complete and is checked once per
//   frame: header + data must add up to a fixed checksum (0xFFF1 in Kirby).
//   A sync word is only accepted once the previous packet was complete, so
//   0xFEFE can appear inside the data.
//
// The game layer above it exchanges small "state" packets: Kirby sends its
// current frame number plus the keys of its last 8 frames in every packet,
// and runs a lockstep with an input delay of a few frames, so it tolerates
// packets that arrive late, are missing or are repeated.
//
// Emulation over the PSP ad-hoc link (same idea as gpSP's Pokemon mode):
//
// - Every word our game sends is parsed exactly like the MultiSio receiver
//   would. When a valid packet is complete it is sent to the other PSP as a
//   single message ("MSI1").
// - The packets of the other PSP are queued and played back to our game as
//   a proper word stream (sync word + packet words) in the other player's
//   SIOMULTI slot, one transfer at a time.
// - HOST = master: its game starts every transfer (Timer 3), and each one
//   gets the next word of the guest's stream immediately.
// - GUEST = slave: there is no real master, so a fake one raises a transfer
//   + serial IRQ while the host's game is running its MultiSio master.
// - Latency: on a real cable a packet reaches the other GBA while it is
//   being sent. Here it has to be sent completely first, cross the WiFi and
//   then be played back. Kirby's start-up sync only tolerates about 8 frames
//   of round trip, so the transfers run 3 times faster than on hardware
//   (host: Timer 3 ticks are shortened, guest: the fake master is faster).
//   A packet then leaves and is played back in about 1/3 frame.
// - At most one packet of the other player completes per frame of our game
//   (between two of our own sync words, i.e. two MultiSioMain() calls), as
//   on hardware. Otherwise the game would only see the last one: some
//   states of the start-up handshake last a single frame.
// - Late packets: when the queue builds up (WiFi burst), consecutive packets
//   with the same game data are merged. Kirby's gameplay packets (frame
//   number + 8 frames of keys) go straight to the newest one (up to
//   MAX_SKIP skipped in a row), since each one repeats the previous frames.
//   When no new packet is there for two frames, the last one is played
//   again, which is what the game sees anyway when the other GBA has a lag
//   frame.
// - Kirby start-up: 10 frames after both games start the lockstep, each one
//   must already hold the keys of the other for (its frame - 5), or the
//   link fails. On a cable both start within a frame of each other; over
//   WiFi one of them may start several frames later, and the other would
//   check too early. So during the first STARTUP_FRAMES frames of a
//   lockstep, our emulator does not run more than STARTUP_LEAD frames
//   ahead of the newest frame received from the other player (it waits at
//   the end of the frame, like for a stall). After the start-up, the game's
//   own stalls are left alone, except when it has stalled STALL_GUARD frames
//   in a row (it drops the link after 16): then the emulator waits for the
//   other player's next frame.
//   The game also sets its stall threshold at that check, from how many
//   frames of the other player it holds beyond the one it needs. The more
//   it holds then, the sooner it stalls later when the WiFi is a bit slower.
//   So during the start-up the other player's packets are played back just
//   in time (the one with the frame needed next), not the newest: the game
//   then only stalls when a frame it needs is really missing.
// - Player detection (before MultiSio): Kirby's multiplayer screen first
//   finds the other GBAs word by word, one transfer per frame
//   (multi_boot_util.c in the decompilation): the master probes with the
//   MultiBoot protocol (0x62xx) and a GBA with the cartridge answers 0x8F51;
//   then the master sends a counter and each slave checks that it goes up by
//   exactly one per transfer, 31 times, before answering "ready" (0x70AE);
//   0xE4E4 starts the game. While our game is doing this (a few transfers per
//   frame and no MultiSio packet), every word the HOST's game sends is relayed
//   and the GUEST's fake master replays them in order, one per frame, and the
//   guest reports the word its game answers, which the host's game reads.
// - Long WiFi stalls: Kirby gives up after about 16 frames without progress
//   from the other player. If nothing arrives from the other PSP for
//   FREEZE_FRAMES frames while both games are linked, the emulator waits at
//   the end of the frame (polling the network) until the other PSP is heard
//   again, so the game itself never sees the stall. It only does so while
//   our own game keeps sending packets: when both games pause at once (a
//   save), both PSPs are silent and must not wait for each other. After FREEZE_TIMEOUT
//   the other PSP is considered gone and the game is left to notice it.

#include "common.h"

#define NET_MSIO_HEADER        0x4D534931   // MSI1 (MultiSio)
#define NET_MSIO_RAW_HEADER    0x4D535231   // MSR1 (word relay, player detection)

#define MSIO_MAX_WORDS         16           // Packet words handled (max block size 24 bytes)
#define MSIO_RXQ_SIZE          64           // Queued packets from the peer (~1 s)
#define MSIO_XFER_CYCLES       17476        // 16.78MHz / 60 / 16: library timer period
#define MSIO_SPEEDUP           3            // Transfers run this much faster than on hardware
                                            // (a tick must stay longer than one 2-player
                                            // transfer at 115200 bps: 5242 cycles)
#define MSIO_REPEAT_WINDOWS    2            // Replay the last packet after 2 frames without one
#define MSIO_ACTIVE_FRAMES     8            // "Linked" if a packet was made in the last 8 frames
#define MSIO_STATUS_FRAMES     15           // Status message period when idle
#define MSIO_FREEZE_FRAMES     6            // Wait for the peer after 6 silent frames
#define MSIO_FREEZE_TIMEOUT_US 4000000      // ...but for 4 s at most
#define MSIO_TRACE_LEN         40           // Lockstep frames kept for the debug log
#define MSIO_WAIT_OWN_RECENT   2            // ...and only if our game sent a packet this or last frame
#define MSIO_GONE_FRAMES       240          // Forget the peer after 4 s without messages
#define MSIO_RAW_MAX_WORDS     4            // Host transfers per frame still relayed one by one
#define MSIO_RELAY_Q           128          // Guest: host words waiting to be replayed
#define MSIO_SLOW_FRAMES       8            // Guest: relay mode while host words came recently
#define MSIO_RAW_REPORT_FRAMES 10           // Guest: report our word at least this often
#define MSIO_RAW_STALE_FRAMES  60           // Host: forget the guest's word after 1 s
#define MSIO_RELAY_GAP_CYCLES  35000        // Guest: min cycles between replayed words
#define MSIO_STARTUP_FRAMES    12           // Kirby: lockstep frames up to its sync check (frame 10)
#define MSIO_STARTUP_LEAD      1            // ...max frames ahead of the other player's newest
                                            // frame received (1 frame of slack for the WiFi's
                                            // bursts before it is played back just in time)
#define MSIO_STARTUP_TIMEOUT_US 3000000     // ...and how long it may wait in total
#define MSIO_STALL_GUARD       8            // Kirby lockstep: our game stalled 8 frames in a row
                                            // (it drops the link after 16): wait for the other
                                            // player's next frame before letting it run on
#define MSIO_PACE_TIMEOUT_US   3000000      // ...for 3 s at most
#define MSIO_STARTUP_FEED_LAG  2            // ...frames behind ours played back (just in time).
                                            // Not less: with a margin under 2 frames the game
                                            // corrupts its key ring when it runs dry.

// Message flags
#define MSIO_F_SEQ_MASK        0x0000FFFF
#define MSIO_F_ACTIVE          0x00010000   // Our game is running MultiSio (making packets)
#define MSIO_F_MASTER          0x00020000   // Our game is the MultiSio master (many transfers per frame)
#define MSIO_F_PACKET          0x80000000   // A packet follows

// Per game library settings
typedef struct
{
  const char *code;     // Game code prefix
  u8 block_size;        // MULTI_SIO_BLOCK_SIZE (bytes of game data)
  u16 sync;             // MULTI_SIO_SYNC_DATA
  u16 checksum;         // Expected 16-bit sum of the checked words
  u8 max_skip;          // Stale tagged packets that may be skipped in a row
  // Lockstep packets ("tagged"): (word[tag_word] & tag_mask) == tag_value,
  // their frame number is word[frame_word] (low) + word[frame_word + 1]
  // (high). tag_word 0 = none.
  u8 tag_word;
  u16 tag_mask;
  u16 tag_value;
  u8 frame_word;
} msio_game_t;

static const msio_game_t msio_games[] =
{
  // Kirby & the Amazing Mirror (all regions). Gameplay packets start with
  // 0x20 (data byte 0 = packet word 2, low byte) and carry the frame number
  // at data byte 16 (words 10-11) plus the keys of the last 8 frames, so up to
  // 6 stale ones can be skipped without losing any key.
  { "B8K", 20, 0xFEFE, 0xFFF1, 6, 2, 0x00FF, 0x0020, 10 },
};

static const msio_game_t msio_default = { "", 20, 0xFEFE, 0xFFF1, 0, 0, 0, 0, 0 };

static struct
{
  const msio_game_t *game;
  u32 pkt_words;        // Words in a packet (header, checksum, data, overrun)
  u32 chk_words;        // Words checked by the receiver (pkt_words - 2)

  // Our own words, parsed like the MultiSio receiver does
  s32 tx_pos;
  u16 tx_buf[MSIO_MAX_WORDS];
  u16 tx_seq;           // Packets sent to the peer
  u32 tx_idle_frames;   // Frames since our game completed a valid packet

  // Packets from the peer and their playback
  u16 rxq[MSIO_RXQ_SIZE][MSIO_MAX_WORDS];
  u32 rxq_head;
  u32 rxq_count;
  u16 cur[MSIO_MAX_WORDS];
  u8 have_cur;
  s32 feed_pos;         // -1: between packets, else next word of cur
  u8 window_used;       // A packet was played in this frame of our game
  u8 sync_this_frame;   // Our game sent a sync word during this frame
  u32 empty_windows;    // Frames of our game without a packet played

  // Peer status
  u8 peer_seen;         // Heard at least once (since the last timeout)
  u8 peer_active;       // Its game is making packets
  u8 peer_master;       // Its game is the master and running transfers
  u8 peer_gone;         // Freeze timed out: stop waiting / replaying
  u16 peer_seq;
  u32 peer_silent_frames;

  // Master activity (host)
  u32 master_xfers;     // Transfers started during this frame
  u32 master_idle_frames;

  // Fake master (guest)
  u32 slave_cycles;

  // Kirby lockstep frames (-1: the last packet was not a lockstep one)
  s32 own_frame;        // In the last packet our game sent
  u8 own_pending;       // Our game is sending a new packet (frame own_frame + 1)
  s32 peer_frame;       // In the newest packet received from the peer
  u32 startup_waited_us;
  u8 startup_off;       // Start-up wait gave up for this lockstep
  u8 pace_off;          // Stall guard gave up (re-armed when our game stops stalling)
  u32 own_stall_run;    // Consecutive packets of our game with the same lockstep frame
  s32 guard_peer_frame; // Newest frame of the other player when the guard started waiting

  // Word relay (player detection)
  u16 raw_words[MSIO_RAW_MAX_WORDS];  // Host: words our game sent this frame
  u32 raw_count;
  u16 relay_q[MSIO_RELAY_Q];          // Guest: host words to replay, in order
  u32 relay_head;
  u32 relay_count;
  u32 relay_budget;     // Guest: words that may still be replayed this frame
  u32 relay_cycles;
  u32 peer_slow_frames; // Guest: frames since host words last arrived
  u16 peer_raw;         // Host: last word reported by the guest
  u8 peer_raw_valid;
  u32 peer_raw_age;
  u16 raw_sent;         // Guest: last word reported
  u32 raw_timer;

  // Debug trace of the last lockstep frames (dumped when it ends)
  struct
  {
    s32 own;            // Our lockstep frame (repeats while our game stalls)
    s32 fed;            // Newest frame of the other player played back (-1: none / other packet)
    u8 q;               // Packets queued
    u8 ev;              // 1 played, 2 replayed, 4 waited, 8 skipped, 0x10 merged, 0x20 not a lockstep packet
  } trace[MSIO_TRACE_LEN];
  u32 trace_pos;
  u32 trace_count;
  u8 trace_ev;
  s32 trace_fed;
  u8 trace_dumped;

  u32 status_timer;
  u32 last_flags_sent;
  u8 sent_this_frame;
  u8 wait_reason;       // 1: peer silent, 2: Kirby start-up, 3: Kirby stall guard
  u8 last_wait_reason;  // Reason of the wait in progress
} msio;

// ---------------------------------------------------------------------------
// Helpers

static void msio_trace_dump(const char *why);

static void put_u32le(u8 *p, u32 v)
{
  p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

static u32 get_u32le(const u8 *p)
{
  return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24);
}

static u32 msio_local_active(void)
{
  return msio.tx_idle_frames < MSIO_ACTIVE_FRAMES;
}

static u32 msio_local_master(void)
{
  return (netplay_client_id == 0) && (msio.master_idle_frames < MSIO_ACTIVE_FRAMES);
}

static u32 msio_flags(void)
{
  return msio.tx_seq |
         (msio_local_active() ? MSIO_F_ACTIVE : 0) |
         (msio_local_master() ? MSIO_F_MASTER : 0);
}

static s32 msio_tagged_frame(const u16 *pkt)
{
  const msio_game_t *g = msio.game;

  if (!g->tag_word || ((pkt[g->tag_word] & g->tag_mask) != g->tag_value))
    return -1;
  return (s32)((pkt[g->frame_word] | ((u32)pkt[g->frame_word + 1] << 16)) & 0x7FFFFFFF);
}

// Frame of the packet our game is sending now. A packet is complete only
// ~1/3 frame after MultiSioMain(), and during the start-up the lockstep
// frame goes up by one every frame (it can not stall yet).
static s32 msio_own_frame_now(void)
{
  return (msio.own_frame >= 0) ? msio.own_frame + msio.own_pending : -1;
}

static u32 msio_in_startup(void)
{
  s32 f = msio_own_frame_now();
  return (f >= 0) && (f < MSIO_STARTUP_FRAMES);
}

static void msio_send(const u16 *packet)
{
  u8 buf[8 + MSIO_MAX_WORDS * 2];
  u32 flags = msio_flags() | (packet ? MSIO_F_PACKET : 0);
  u32 len = 8;
  u32 i;

  put_u32le(buf, NET_MSIO_HEADER);
  put_u32le(buf + 4, flags);

  if (packet)
  {
    for (i = 0; i < msio.chk_words; i++)
    {
      buf[len++] = packet[i] & 0xFF;
      buf[len++] = packet[i] >> 8;
    }
  }

  netpacket_send(LINK_BROADCAST_ID, buf, len);

  msio.last_flags_sent = flags & ~(MSIO_F_SEQ_MASK | MSIO_F_PACKET);
  msio.sent_this_frame = 1;
  msio.status_timer = 0;
}

// Word relay message: header, flags (bit 0: raw word present), our current
// word, number of words that follow (host: what its game sent this frame).
static void msio_send_raw(u16 raw, const u16 *words, u32 n)
{
  u8 buf[12 + MSIO_RAW_MAX_WORDS * 2];
  u32 len = 12;
  u32 i;

  put_u32le(buf, NET_MSIO_RAW_HEADER);
  put_u32le(buf + 4, 1);
  buf[8] = raw & 0xFF;
  buf[9] = raw >> 8;
  buf[10] = n;
  buf[11] = 0;
  for (i = 0; i < n; i++)
  {
    buf[len++] = words[i] & 0xFF;
    buf[len++] = words[i] >> 8;
  }

  netpacket_send(LINK_BROADCAST_ID, buf, len);
  link_ctr.msio_raw_tx++;
}

static void msio_raw_receive(const u8 *p, size_t len)
{
  u32 n, i;

  if (len < 12)
    return;
  n = p[10];
  if ((n > MSIO_RAW_MAX_WORDS) || (len < 12 + n * 2))
    return;

  link_ctr.msio_raw_rx++;

  if (netplay_client_id == 0)
  {
    // The guest's answer: what the host's game reads from player 2.
    if (get_u32le(p + 4) & 1)
    {
      msio.peer_raw = p[8] | (p[9] << 8);
      msio.peer_raw_valid = 1;
      msio.peer_raw_age = 0;
    }
    return;
  }

  // Guest: words the host's game sent, to be replayed in order.
  if (n)
  {
    if (msio.peer_slow_frames >= MSIO_SLOW_FRAMES)
      LLOG("MSIO host is in word-by-word mode (player detection)");
    msio.peer_slow_frames = 0;
  }
  for (i = 0; i < n; i++)
  {
    if (msio.relay_count >= MSIO_RELAY_Q)
    {
      msio.relay_head = (msio.relay_head + 1) % MSIO_RELAY_Q;
      msio.relay_count--;
      link_ctr.msio_drops++;
    }
    msio.relay_q[(msio.relay_head + msio.relay_count) % MSIO_RELAY_Q] = p[12 + i * 2] | (p[13 + i * 2] << 8);
    msio.relay_count++;
  }
}

// ---------------------------------------------------------------------------
// Our side: capture the packets the game sends

static void msio_tx_packet_done(void)
{
  u32 i;
  u16 sum = 0;

  msio.own_pending = 0;

  for (i = 0; i < msio.chk_words; i++)
    sum += msio.tx_buf[i];

  if (sum != msio.game->checksum)
  {
    // The library on the other side would drop it too. This happens while
    // the game has the port set up but is not calling MultiSioMain().
    link_ctr.msio_tx_bad++;
    return;
  }

  if (!msio_local_active())
    LLOG("MSIO our game started sending packets (%s)",
         netplay_client_id ? "slave" : "master");

  {
    s32 f = msio_tagged_frame(msio.tx_buf);
    if ((f >= 0) && ((msio.own_frame < 0) || (f < msio.own_frame)))
    {
      // A new lockstep has started (Kirby: its frame counter is reset).
      msio.startup_waited_us = 0;
      msio.startup_off = 0;
      msio.trace_count = 0;
      msio.trace_dumped = 0;
      LLOG("MSIO lockstep started (our frame %d)", (int)f);
    }
    if ((f >= 0) && (f == msio.own_frame))
      msio.own_stall_run++;
    else
    {
      msio.own_stall_run = 0;
      msio.pace_off = 0;
      msio.guard_peer_frame = -1;
    }
    if ((f < 0) && (msio.own_frame >= 0))
    {
      LLOG("MSIO lockstep ended (our frame %d, other player's frame %d)",
           (int)msio.own_frame, (int)msio.peer_frame);
      msio_trace_dump("lockstep ended");
    }
    msio.own_frame = f;
  }

  msio.tx_idle_frames = 0;
  msio.tx_seq++;
  link_ctr.msio_tx++;
  msio_send(msio.tx_buf);
}

// Every word our game shifts out, in transfer order.
static void msio_new_window(void)
{
  if (!msio.window_used && (msio.empty_windows < 0xFFFF))
    msio.empty_windows++;
  // A packet still being played completes in the new window: it uses it.
  msio.window_used = (msio.feed_pos >= 0);
}

static void msio_tx_word(u16 w)
{
  if ((w == msio.game->sync) && (msio.tx_pos > (s32)(msio.pkt_words - 3)))
  {
    // Our game has just called MultiSioMain(): it read the packets received
    // during its last frame. The other player may complete a new one now.
    msio.tx_pos = -1;
    msio.own_pending = 1;
    msio.sync_this_frame = 1;
    msio_new_window();
  }
  else
  {
    msio.tx_buf[msio.tx_pos] = w;
    if (msio.tx_pos == (s32)(msio.pkt_words - 3))
      msio_tx_packet_done();
  }

  if (msio.tx_pos < (s32)(msio.pkt_words - 1))
    msio.tx_pos++;
}

// ---------------------------------------------------------------------------
// Peer side: play its packets back to our game

static int msio_same_data(const u16 *a, const u16 *b)
{
  u32 i;

  // Word 0 is the frame counter (low byte) + flags, word 1 the checksum.
  if ((a[0] ^ b[0]) & 0xFF00)
    return 0;
  for (i = 2; i < msio.chk_words; i++)
    if (a[i] != b[i])
      return 0;
  return 1;
}

static void msio_rxq_drop_head(void)
{
  msio.rxq_head = (msio.rxq_head + 1) % MSIO_RXQ_SIZE;
  msio.rxq_count--;
}

static u32 msio_pick_packet(void)
{
  // Do not wait for the next frame to see packets that are already here.
  netpacket_poll_receive();

  if (msio.rxq_count)
  {
    u32 skipped = 0;

    // Behind (WiFi burst): merge packets that repeat the same game data.
    while ((msio.rxq_count > 1) &&
           msio_same_data(msio.rxq[msio.rxq_head],
                          msio.rxq[(msio.rxq_head + 1) % MSIO_RXQ_SIZE]))
    {
      msio_rxq_drop_head();
      link_ctr.msio_merged++;
      msio.trace_ev |= 0x10;
    }

    if (msio_in_startup() && !msio.startup_off)
    {
      // Start-up: the oldest lockstep packet with the frame needed next.
      // Older ones are dropped (the next ones repeat their keys). If none
      // is recent enough yet, keep this frame free for it.
      s32 own = msio_own_frame_now();
      s32 target = own - MSIO_STARTUP_FEED_LAG;

      while (msio.rxq_count)
      {
        s32 f = msio_tagged_frame(msio.rxq[msio.rxq_head]);

        if ((f < 0) || ((f >= target) && (f <= own + 64)))
          break;
        msio_rxq_drop_head();
        link_ctr.msio_skipped++;
        msio.trace_ev |= 8;
      }

      if (!msio.rxq_count)
        return 0;
    }
    else
    {
      // Lockstep packets repeat the previous frames: go to the newest one.
      while ((msio.rxq_count > 1) && (skipped < msio.game->max_skip) &&
             (msio_tagged_frame(msio.rxq[msio.rxq_head]) >= 0) &&
             (msio_tagged_frame(msio.rxq[(msio.rxq_head + 1) % MSIO_RXQ_SIZE]) >= 0))
      {
        msio_rxq_drop_head();
        skipped++;
        link_ctr.msio_skipped++;
      }
    }

    if (skipped)
      msio.trace_ev |= 8;
    memcpy(msio.cur, msio.rxq[msio.rxq_head], sizeof(msio.cur));
    msio_rxq_drop_head();
    msio.have_cur = 1;
    link_ctr.msio_fed++;
    msio.trace_fed = msio_tagged_frame(msio.cur);
    msio.trace_ev |= (msio.trace_fed < 0) ? 0x21 : 1;
    return 1;
  }

  // Nothing new for two frames: play the last packet again, as long as the
  // other game is supposed to be sending.
  if (msio.have_cur && msio.peer_active && !msio.peer_gone &&
      (msio.empty_windows >= MSIO_REPEAT_WINDOWS))
  {
    link_ctr.msio_repeated++;
    msio.trace_ev |= 2;
    return 1;
  }

  return 0;
}

// Next word the other player shifts out in this transfer.
static u16 msio_peer_word(void)
{
  if (msio.feed_pos < 0)
  {
    if (!msio.window_used && msio_pick_packet())
    {
      msio.feed_pos = 0;
      msio.window_used = 1;
      msio.empty_windows = 0;
      return msio.game->sync;
    }

    // Idle line. Never the sync word, so the receiver stays aligned.
    return (msio.have_cur && msio.peer_active) ? 0x0000 : 0xFFFF;
  }

  {
    u16 w = msio.cur[msio.feed_pos++];

    if (msio.feed_pos >= (s32)msio.chk_words)
      msio.feed_pos = -1;   // Packet complete for the receiver
    return w;
  }
}

// ---------------------------------------------------------------------------
// Serial port hooks

void serialmsio_reset(void)
{
  const char *code = link_local_game_code();
  u32 i;

  memset(&msio, 0, sizeof(msio));

  msio.game = &msio_default;
  for (i = 0; i < sizeof(msio_games) / sizeof(msio_games[0]); i++)
  {
    if (strncmp(code, msio_games[i].code, strlen(msio_games[i].code)) == 0)
      msio.game = &msio_games[i];
  }

  msio.pkt_words = 2 + msio.game->block_size / 2 + 2;
  if (msio.pkt_words > MSIO_MAX_WORDS)
    msio.pkt_words = MSIO_MAX_WORDS;
  msio.chk_words = msio.pkt_words - 2;

  msio.tx_pos = msio.pkt_words - 1;   // Wait for a sync word first
  msio.tx_idle_frames = MSIO_ACTIVE_FRAMES;
  msio.master_idle_frames = MSIO_ACTIVE_FRAMES;
  msio.feed_pos = -1;
  msio.status_timer = MSIO_STATUS_FRAMES;   // Report our state right away
  msio.own_frame = -1;
  msio.peer_frame = -1;
  msio.guard_peer_frame = -1;
  msio.peer_slow_frames = MSIO_SLOW_FRAMES;
}

// Host: our game started a multiplayer transfer as the master.
void serialmsio_master_send(void)
{
  u16 mvalue = read_ioreg(REG_SIOMLT_SEND);
  u16 guest;

  // The guest: its MultiSio packets when its game makes them, otherwise
  // the last word its game answered (player detection), or nobody.
  if (msio.peer_active || (msio.feed_pos >= 0))
    guest = msio_peer_word();
  else if (msio.peer_raw_valid)
    guest = msio.peer_raw;
  else
    guest = 0xFFFF;

  write_ioreg(REG_SIOMULTI0, mvalue);            // Our own word
  write_ioreg(REG_SIOMULTI1, guest);
  write_ioreg(REG_SIOMULTI2, 0xFFFF);            // Nobody there
  write_ioreg(REG_SIOMULTI3, 0xFFFF);

  msio_tx_word(mvalue);
  if (msio.master_xfers < MSIO_RAW_MAX_WORDS)
    msio.raw_words[msio.master_xfers] = mvalue;
  msio.master_xfers++;
}

// Guest: fake master, one transfer + serial IRQ every MSIO_XFER_CYCLES.
bool serialmsio_update(unsigned cycles)
{
  u16 siocnt, mvalue;
  u32 i;

  if (!netplay_client_id)
    return false;

  // Player detection: replay the host's words in order, one per frame
  // (two when behind), like the real master sends them.
  if ((msio.peer_slow_frames < MSIO_SLOW_FRAMES) || msio.relay_count)
  {
    u16 w;

    msio.slave_cycles = 0;
    msio.relay_cycles += cycles;
    if (!msio.relay_count || !msio.relay_budget || (msio.relay_cycles < MSIO_RELAY_GAP_CYCLES))
      return false;

    siocnt = read_ioreg(REG_SIOCNT);
    if ((read_ioreg(REG_RCNT) & 0x8000) || ((siocnt & 0x3000) != 0x2000))
      return false;

    msio.relay_cycles = 0;
    msio.relay_budget--;
    w = msio.relay_q[msio.relay_head];
    msio.relay_head = (msio.relay_head + 1) % MSIO_RELAY_Q;
    msio.relay_count--;

    mvalue = read_ioreg(REG_SIOMLT_SEND);
    write_ioreg(REG_SIOMULTI0, w);
    for (i = 1; i <= 3; i++)
      write_ioreg(REG_SIOMULTI0 + i, (i == netplay_client_id) ? mvalue : 0xFFFF);
    link_ctr.msio_relayed++;

    return (siocnt & 0x4000) != 0;
  }

  // Only while the host's game is running its master transfers.
  if (!msio.peer_master || msio.peer_gone)
  {
    msio.slave_cycles = 0;
    return false;
  }

  msio.slave_cycles += cycles;
  if (msio.slave_cycles < MSIO_XFER_CYCLES / MSIO_SPEEDUP)
    return false;
  msio.slave_cycles -= MSIO_XFER_CYCLES / MSIO_SPEEDUP;
  if (msio.slave_cycles >= MSIO_XFER_CYCLES / MSIO_SPEEDUP)
    msio.slave_cycles = 0;   // Do not try to catch up after a long run

  // Our port must be in Multiplayer mode to take part.
  siocnt = read_ioreg(REG_SIOCNT);
  if ((read_ioreg(REG_RCNT) & 0x8000) || ((siocnt & 0x3000) != 0x2000))
    return false;

  mvalue = read_ioreg(REG_SIOMLT_SEND);

  write_ioreg(REG_SIOMULTI0, msio_peer_word());   // The host
  for (i = 1; i <= 3; i++)
    write_ioreg(REG_SIOMULTI0 + i, (i == netplay_client_id) ? mvalue : 0xFFFF);

  msio_tx_word(mvalue);
  link_ctr.msio_slave_xfers++;

  return (siocnt & 0x4000) != 0;
}

static void msio_trace_dump(const char *why)
{
  char line[200];
  u32 i, n, start;

  if (!link_log_active || !msio.trace_count || msio.trace_dumped)
    return;
  msio.trace_dumped = 1;

  n = msio.trace_count;
  start = (msio.trace_pos + MSIO_TRACE_LEN - n) % MSIO_TRACE_LEN;
  link_log("MSIO trace (%s), last %u frames, oldest first, our_frame/played_frame/queue/events:", why, n);
  for (i = 0; i < n; i += 8)
  {
    u32 j, len = 0;
    for (j = i; (j < n) && (j < i + 8); j++)
    {
      u32 k = (start + j) % MSIO_TRACE_LEN;
      len += snprintf(line + len, sizeof(line) - len, " %d/%d/%u/%02X",
                      (int)msio.trace[k].own, (int)msio.trace[k].fed,
                      (unsigned)msio.trace[k].q, (unsigned)msio.trace[k].ev);
    }
    link_log("MSIO trace%s", line);
  }
}

void serialmsio_frame_update(void)
{
  u32 was_active = msio_local_active();
  u32 flags;

  // Debug trace: one entry per frame while our game is in a lockstep.
  if (msio.own_frame >= 0)
  {
    u32 k = msio.trace_pos;
    msio.trace[k].own = msio.own_frame;
    msio.trace[k].fed = (msio.trace_ev & 1) ? msio.trace_fed : -2;
    msio.trace[k].q = (msio.rxq_count > 255) ? 255 : msio.rxq_count;
    msio.trace[k].ev = msio.trace_ev;
    msio.trace_pos = (msio.trace_pos + 1) % MSIO_TRACE_LEN;
    if (msio.trace_count < MSIO_TRACE_LEN)
      msio.trace_count++;
  }
  msio.trace_ev = 0;

  // Our game is not making packets: one packet of the peer per frame.
  if (!msio.sync_this_frame)
    msio_new_window();
  msio.sync_this_frame = 0;

  if (msio.tx_idle_frames < 0xFFFF)
    msio.tx_idle_frames++;

  if (msio.master_xfers > MSIO_RAW_MAX_WORDS)
    msio.master_idle_frames = 0;   // MultiSio: many transfers per frame
  else if (msio.master_idle_frames < 0xFFFF)
    msio.master_idle_frames++;

  if (netplay_client_id == 0)
  {
    // Host: relay the words of a slow (word by word) exchange.
    if (msio.master_xfers && (msio.master_xfers <= MSIO_RAW_MAX_WORDS) && !msio_local_active())
      msio_send_raw(read_ioreg(REG_SIOMLT_SEND), msio.raw_words, msio.master_xfers);
    if (msio.peer_raw_valid && (++msio.peer_raw_age > MSIO_RAW_STALE_FRAMES))
      msio.peer_raw_valid = 0;
  }
  else
  {
    // Guest: report the word our game answers while the host is in that mode.
    u16 w = read_ioreg(REG_SIOMLT_SEND);

    if (msio.peer_slow_frames < 0xFFFF)
      msio.peer_slow_frames++;
    msio.relay_budget = (msio.relay_count > 3) ? 2 : 1;
    if ((msio.peer_slow_frames < MSIO_SLOW_FRAMES) &&
        ((w != msio.raw_sent) || (++msio.raw_timer >= MSIO_RAW_REPORT_FRAMES)))
    {
      msio_send_raw(w, NULL, 0);
      msio.raw_sent = w;
      msio.raw_timer = 0;
    }
  }
  msio.master_xfers = 0;

  if (was_active && !msio_local_active())
  {
    LLOG("MSIO our game stopped sending packets");
    if (msio.own_frame >= 0)
      msio_trace_dump("our game stopped in a lockstep");
  }

  if (msio.peer_seen && (msio.peer_silent_frames++ >= MSIO_GONE_FRAMES))
  {
    LLOG("MSIO nothing from the other PSP for %u frames, forgetting it", MSIO_GONE_FRAMES);
    msio.peer_seen = 0;
    msio.peer_active = 0;
    msio.peer_master = 0;
    msio.rxq_count = 0;
    msio.have_cur = 0;
  }

  // Tell the peer about state changes, and keep it informed when idle.
  flags = msio_flags() & ~MSIO_F_SEQ_MASK;
  msio.status_timer++;
  if (!msio.sent_this_frame &&
      ((flags != msio.last_flags_sent) || (msio.status_timer >= MSIO_STATUS_FRAMES)))
    msio_send(NULL);

  msio.sent_this_frame = 0;
}

void serialmsio_net_receive(const void *buf, size_t len, uint16_t client_id)
{
  const u8 *p = (const u8 *)buf;
  u32 flags;
  u32 i;

  (void)client_id;

  if ((len >= 12) && (get_u32le(p) == NET_MSIO_RAW_HEADER))
  {
    msio.peer_seen = 1;
    msio.peer_silent_frames = 0;
    msio_raw_receive(p, len);
    return;
  }

  if ((len < 8) || (get_u32le(p) != NET_MSIO_HEADER))
    return;

  flags = get_u32le(p + 4);

  if (!msio.peer_seen)
    LLOG("MSIO other PSP heard (%s)", (flags & MSIO_F_ACTIVE) ? "linked" : "not linked yet");
  if (((flags & MSIO_F_ACTIVE) != 0) != (msio.peer_active != 0))
  {
    LLOG("MSIO other game %s sending packets", (flags & MSIO_F_ACTIVE) ? "started" : "stopped");
    if (!(flags & MSIO_F_ACTIVE) && (msio.own_frame >= 0))
      msio_trace_dump("other game stopped in a lockstep");
  }
  if (msio.peer_gone)
    LLOG("MSIO other PSP is back");

  msio.peer_seen = 1;
  msio.peer_gone = 0;
  msio.peer_active = (flags & MSIO_F_ACTIVE) != 0;
  msio.peer_master = (flags & MSIO_F_MASTER) != 0;
  msio.peer_seq = flags & MSIO_F_SEQ_MASK;
  msio.peer_silent_frames = 0;

  if (!(flags & MSIO_F_PACKET))
    return;

  if (len < 8 + msio.chk_words * 2)
  {
    link_ctr.msio_rx_bad++;
    return;
  }

  link_ctr.msio_rx++;

  if (msio.rxq_count >= MSIO_RXQ_SIZE)
  {
    // Drop the oldest one: the newest packets matter most.
    msio.rxq_head = (msio.rxq_head + 1) % MSIO_RXQ_SIZE;
    msio.rxq_count--;
    link_ctr.msio_drops++;
  }

  {
    u16 *dst = msio.rxq[(msio.rxq_head + msio.rxq_count) % MSIO_RXQ_SIZE];
    for (i = 0; i < msio.chk_words; i++)
      dst[i] = p[8 + i * 2] | (p[9 + i * 2] << 8);
    for (; i < MSIO_MAX_WORDS; i++)
      dst[i] = 0;
    msio.rxq_count++;
    msio.peer_frame = msio_tagged_frame(dst);
  }

  if (msio.rxq_count > link_ctr.msio_q_max)
    link_ctr.msio_q_max = msio.rxq_count;
}

// ---------------------------------------------------------------------------
// Frame level waiting (see the top of the file)

// Host: how much faster Timer 3 ticks while it paces MultiSio transfers.
u32 serialmsio_timer3_speedup(void)
{
  return (netplay_client_id == 0) ? MSIO_SPEEDUP : 1;
}

// Kirby start-up: are we too far ahead of the other player?
static u32 msio_startup_ahead(void)
{
  s32 lead;

  if (msio.startup_off || !msio_in_startup())
    return 0;

  // Not started yet on the other side (or still the previous lockstep).
  if ((msio.peer_frame < 0) || (msio.peer_frame > msio_own_frame_now() + 64))
    return 1;

  lead = msio_own_frame_now() - msio.peer_frame;
  return lead > MSIO_STARTUP_LEAD;
}

// Kirby lockstep, after the start-up: our game has been stalling (waiting
// for the other player's keys) for STALL_GUARD frames in a row. It gives up
// after 16, so the emulator waits here until a newer frame of the other
// player has arrived; then the game can go on. Normal stalls of a few
// frames are left alone: an earlier version that kept both emulators
// within 3 frames of each other made them wait almost every frame, which
// slowed the game down and the extra traffic made the WiFi slower.
static u32 msio_stall_guard(void)
{
  if (msio.pace_off || (msio.own_frame < 0) || msio_in_startup() ||
      (msio.own_stall_run < MSIO_STALL_GUARD) || (msio.peer_frame < 0))
    return 0;

  if (msio.guard_peer_frame < 0)
    msio.guard_peer_frame = msio.peer_frame;   // Start waiting for a newer one
  if (msio.peer_frame > msio.guard_peer_frame)
  {
    msio.guard_peer_frame = msio.peer_frame;   // Arrived: let one frame run
    return 0;
  }
  return 1;
}

bool serialmsio_should_wait(void)
{
  msio.wait_reason = 0;

  if (!msio_local_active() || !msio.peer_seen || !msio.peer_active || msio.peer_gone)
    return false;

  // Only while our game is still sending packets every frame: when both
  // games pause at the same time (e.g. both save), both PSPs go silent and
  // neither may wait for the other, or they would block each other.
  if ((msio.peer_silent_frames >= MSIO_FREEZE_FRAMES) &&
      (msio.tx_idle_frames <= MSIO_WAIT_OWN_RECENT))
    msio.wait_reason = 1;
  else if (msio_startup_ahead())
    msio.wait_reason = 2;
  else if (msio_stall_guard())
    msio.wait_reason = 3;

  if (msio.wait_reason)
    msio.last_wait_reason = msio.wait_reason;
  return msio.wait_reason != 0;
}

u32 serialmsio_wait_timeout_us(void)
{
  if (msio.wait_reason == 2)
  {
    u32 left = (msio.startup_waited_us < MSIO_STARTUP_TIMEOUT_US) ?
               MSIO_STARTUP_TIMEOUT_US - msio.startup_waited_us : 0;
    return left;
  }
  if (msio.wait_reason == 3)
    return MSIO_PACE_TIMEOUT_US;
  return MSIO_FREEZE_TIMEOUT_US;
}

void serialmsio_wait_done(u32 waited_us, bool timed_out)
{
  u8 reason = msio.last_wait_reason;

  msio.last_wait_reason = 0;
  link_ctr.msio_waits++;
  msio.trace_ev |= 4;
  link_ctr.msio_wait_ms += waited_us / 1000;

  if (reason == 2)
  {
    msio.startup_waited_us += waited_us;
    if (timed_out)
    {
      LLOG("MSIO start-up: waited %u ms in total for the other player, giving up",
           msio.startup_waited_us / 1000);
      msio.startup_off = 1;
    }
    return;
  }

  if (reason == 3)
  {
    link_ctr.msio_paced++;
    if (timed_out)
    {
      LLOG("MSIO lockstep: our game stalled %u frames, nothing new from the other player for %u ms, not waiting any more",
           msio.own_stall_run, waited_us / 1000);
      msio.pace_off = 1;
    }
    else if (waited_us >= 100000)
      LLOG("MSIO lockstep: our game stalled %u frames, waited %u ms for the other player",
           msio.own_stall_run, waited_us / 1000);
    return;
  }

  if (timed_out)
  {
    LLOG("MSIO waited %u ms for the other PSP, giving up (the game will see the link lost)",
         waited_us / 1000);
    msio.peer_gone = 1;
    msio.peer_master = 0;
    msio.rxq_count = 0;
  }
  else if (waited_us >= 100000)
    LLOG("MSIO waited %u ms for the other PSP", waited_us / 1000);
}

void serialmsio_debug_info(u32 *local_active, u32 *peer_active, u32 *queued,
                           u32 *tx_seq, u32 *peer_seq)
{
  *local_active = msio_local_active() | (msio_local_master() << 1);
  *peer_active = msio.peer_active | (msio.peer_master << 1) | (msio.peer_gone << 2);
  *queued = msio.rxq_count;
  *tx_seq = msio.tx_seq;
  *peer_seq = msio.peer_seq;
}
