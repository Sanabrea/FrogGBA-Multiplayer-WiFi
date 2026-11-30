# How it works

This document explains how FrogGBA links two PSPs so that two GBA games think they are connected by a link cable or by GBA Wireless Adapters. It's meant for developers and for anyone curious about the internals. For usage, see the [Multiplayer guide](MULTIPLAYER_GUIDE.md).

- [1. The problem](#1-the-problem)
- [2. Architecture](#2-architecture)
- [3. The ad-hoc transport (`link.c`)](#3-the-ad-hoc-transport-linkc)
- [4. The reliable channel (`link_rel.c`)](#4-the-reliable-channel-link_relc)
- [5. Link port emulation (`serial.c`)](#5-link-port-emulation-serialc)
- [6. Pokémon cable mode (`serial_proto.c`)](#6-pokémon-cable-mode-serial_protoc)
- [7. Wireless Adapter mode (`rfu.c`)](#7-wireless-adapter-mode-rfuc)
- [8. Kirby cable mode (`serial_msio.c`)](#8-kirby-cable-mode-serial_msioc)
- [9. Integration with the emulator](#9-integration-with-the-emulator)
- [10. Saving during a link session](#10-saving-during-a-link-session)
- [11. Diagnostics](#11-diagnostics)
- [12. Known limitations](#12-known-limitations)
- [13. Source map](#13-source-map)

---

## 1. The problem

A GBA link cable is **synchronous**. When the master GBA starts a transfer, every connected GBA shifts its 16-bit word out and receives the others' words within microseconds, and then a serial interrupt fires on all of them. The games rely on this timing.

Two PSPs talking over WiFi are **asynchronous**: a message takes milliseconds to arrive, sometimes much longer, and sometimes it never arrives. Forwarding each raw transfer over the air and waiting for the reply would freeze the emulated CPU for milliseconds on every word. Games transfer thousands of words per second, so that can't work.

The solution, taken from [gpSP for libretro](https://github.com/libretro/gpsp) by David Guillen Fandos, is **high-level emulation of the link protocols**:

- Each PSP emulates the *other* console locally. Its own game always gets an immediate answer, just as with a real cable.
- Only the **game data** goes over the network (for example, the 8-word blocks of the Pokémon protocol, or the packets sent through the Wireless Adapter). It is queued on arrival and fed to the game when the game's protocol expects it.
- The game's own protocol tolerates the extra latency. Its blocks simply arrive "later", as if the other player were slower.

This only works for protocols that are emulated, which is why there are several **modes** (Pokémon cable, Advance Wars cable, Wireless Adapter).

gpSP was designed for RetroArch netplay over TCP. On the PSP there is no TCP between consoles, only **ad-hoc PDP datagrams**, which can be lost, duplicated or reordered. So this fork adds a transport with its own reliability layer, plus PSP-specific fixes for timing, thread scheduling and flow control.

## 2. Architecture

```mermaid
flowchart TB
  subgraph PSP_A["PSP A (HOST)"]
    GA["GBA game (Pokémon)"] <--> SIOA["Link port registers<br/>SIOCNT / RCNT / SIOMULTI<br/>(serial.c)"]
    SIOA <--> PA["Protocol emulation<br/>serial_proto.c (cable)<br/>rfu.c (Wireless Adapter)"]
    PA <--> RA["Reliable channel<br/>link_rel.c"]
    RA <--> LA["Ad-hoc transport<br/>link.c"]
  end
  subgraph PSP_B["PSP B (GUEST)"]
    LB["Ad-hoc transport<br/>link.c"] <--> RB["Reliable channel<br/>link_rel.c"]
    RB <--> PB["Protocol emulation"]
    PB <--> SIOB["Link port registers<br/>(serial.c)"]
    SIOB <--> GB["GBA game"]
  end
  LA <-- "PSP ad-hoc WiFi<br/>PDP datagrams, port 0x4C4B" --> LB
```

| Layer | File | Role |
|---|---|---|
| Menu | `gui.c` | *Link cable (ad-hoc)* submenu: mode, debug log, connect and disconnect, status. |
| Transport | `link.c` | Brings up the PSP network stack, joins the ad-hoc group, pairs HOST and GUEST, negotiates the mode, runs the session, sends and receives datagrams. |
| Reliable channel | `link_rel.c` | Exactly-once, in-order delivery of protocol messages over lossy datagrams. No PSP dependencies, so it is unit tested on a PC. |
| Link port | `serial.c` | Emulates the GBA serial registers and schedules serial events. Dispatches to the active protocol. |
| Protocols | `serial_proto.c`, `rfu.c`, `serial_msio.c` | Pokémon and Advance Wars cable protocols and the Wireless Adapter (ported from gpSP), and the MultiSio cable protocol used by Kirby & the Amazing Mirror (this fork). |
| Diagnostics | `link_log.c` | Optional `link_log.txt` with events and a status line per second. |
| Saving | `memory.c` | Background Memory Stick writes while a session is open. |

The protocol code sees the HOST as client `0` and the GUEST as client `1`, the same convention as gpSP's RetroArch netplay. That keeps the ported code almost unchanged.

## 3. The ad-hoc transport (`link.c`)

### Network bring-up

When the player chooses *Connect as HOST/GUEST*, `link.c`:

1. Checks that a game is loaded and the **WLAN switch** is on.
2. Loads the PSP network modules (`sceUtilityLoadNetModule`) and initializes `sceNet`, `sceNetAdhoc` and `sceNetAdhocctl`. The network stack threads are created at **priority 0x18**, higher than the emulator thread (0x20). Otherwise a busy emulator delays incoming packets and they arrive in bursts.
3. Joins the ad-hoc group **`FROGLNK1`**, with product code `FROG00001`. This times out after 20 s.
4. Opens a PDP socket on port **0x4C4B** ("LK").

### Datagram format

Every datagram starts with a 20-byte header:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Magic `FGL1` (0x46474C31) |
| 4 | 1 | Type: 1 HELLO, 2 JOIN, 3 WELCOME, 4 DATA, 5 ACK, 6 PING, 7 BYE |
| 5 | 1 | Link protocol version (currently **4**). Datagrams with a different version are ignored. |
| 6 | 2 | Session id (random, chosen by the HOST) |
| 8 | 2 | Sequence (unused by DATA; records carry their own) |
| 10 | 2 | Cumulative ACK: next message sequence expected |
| 12 | 2 | Payload length |
| 14 | 1 | Serial mode of the sender |
| 15 | 1 | Sender role (0 host, 1 guest) |
| 16 | 4 | SACK mask (see [section 4](#4-the-reliable-channel-link_relc)) |

**Every** datagram carries the ACK, so acknowledgements piggyback on data and keepalives.

### Pairing

```mermaid
sequenceDiagram
  participant H as HOST
  participant G as GUEST
  Note over H,G: Both joined ad-hoc group FROGLNK1
  loop every 200 ms
    H-->>G: HELLO (broadcast): session id, game code/title, mode, "auto?"
  end
  G->>H: JOIN: game code/title, mode, "auto?"
  Note over H: Negotiates the final mode
  H->>G: WELCOME: final mode
  Note over H,G: Session open: DATA / ACK / PING
  H-->>G: BYE (on Disconnect / exit)
```

The pairing payload carries the game code (e.g. `BPRE`), the first 10 characters of the title, the requested serial mode, and whether it was chosen automatically. The HOST negotiates the final mode:

1. Same mode on both sides → that mode.
2. A mode chosen by hand wins over *Auto*.
3. Both automatic but different → the Pokémon cable mode if either side requested it (it works for every Gen3 game), otherwise the HOST's mode.

If the GUEST's JOIN or the HOST's WELCOME is lost, the HELLO/JOIN keep repeating, and a JOIN that arrives during the session is answered with another WELCOME. The HOST gives up after 90 s without a GUEST. If a HOST hears another HELLO, it tells the player that both PSPs chose HOST.

### Session

- `link_frame_update()` runs **once per emulated frame**. It receives pending datagrams (at most 64 per call, so a flood can't stall the emulator), sends data and acknowledgements, runs protocol timers, and writes the debug log.
- **Keepalive:** a PING is sent when nothing else was sent for 250 ms.
- **Peer lost:** after 6 s without any datagram the status shows *No answer from the other PSP...*. The session stays open and recovers if packets come back.
- **Disconnect** sends BYE, closes the debug log and tears down the network.
- **CPU yield:** after each frame's network work the emulator thread sleeps 100 µs. This lets lower-priority helper threads of the PSP network stack run even when the emulator has no idle time. Without it, cable mode showed round-trip times about 4 times higher than wireless mode (median about 220 ms vs 53 ms, peaks of 1.5 s).

### Sending policy

- **Wireless Adapter mode** is latency sensitive, so each message is sent immediately in its own datagram.
- **Cable modes** tolerate latency, so messages are packed and sent once per frame (up to 2 datagrams per frame), which keeps the packet rate low. The PSP ad-hoc link only sustains a few hundred small packets per second.
- **Kirby mode** sends one message per frame (the game's packet), right away, and every datagram also carries copies of the recent messages that are not acknowledged yet (see [section 4](#4-the-reliable-channel-link_relc)). A lost datagram is then repaired by the next one, 16 ms later, instead of by a re-send one round trip later.

## 4. The reliable channel (`link_rel.c`)

Lost datagrams are fatal to the link protocols: a missing Pokémon block breaks the game's checksum or desyncs the two games. `link_rel.c` provides a small reliable, ordered message channel over the unreliable datagrams:

- **Messages and records.** Each protocol message (up to 576 bytes) gets a 16-bit sequence number. Several messages are packed into one datagram (up to 1024 bytes of payload) as *records*: `seq (2) + length (2) + data`.
- **Selective repeat.** The receiver keeps a 32-message reorder buffer. Each datagram carries the cumulative ACK (next sequence expected) and a 32-bit **SACK** mask of later messages it already holds. So only what's missing is re-sent.
- **Windows.** Up to 256 unacknowledged messages can be queued. Only the 32 after the oldest unacknowledged one are sent, matching the receiver's buffer, so no airtime is wasted on messages the receiver would drop.
- **Adaptive timeout.** The retransmission timeout (RTO) follows the measured round-trip time (RFC 6298 style: smoothed RTT + 4×variance), clamped to 120 ms…2 s. It starts at 250 ms. Samples use **Karn's rule**: messages that were re-sent or already SACKed are never sampled.
- **Back-off.** If the oldest message keeps timing out, the RTO doubles, up to 16 times. A slow link doesn't turn into a retransmission storm. Holes reported by SACK (a later message arrived, this one didn't) are re-sent after half an RTO (minimum 40 ms) without back-off.
- **Duplicates** are discarded, and messages are delivered to the protocol layer **exactly once, in order**.
- **Redundant copies** (`rel_collect_redundant`, Kirby mode): each new message is sent together with copies of up to 8 unacknowledged ones: the oldest ones (the receiver delivers in order, so it is blocked on the oldest hole) and the newest ones (the latest losses). The copies don't touch the re-send timers, so the normal re-send path stays as a fallback. In the unit test with 5% loss, the 99th percentile latency of one message per frame drops from 160 ms to 56 ms, and a 150 ms outage costs at most 259 ms. (A first version copied only the 6 newest ones; after a burst of losses on real PSPs the oldest hole waited for the slow timer and the round trip went up to ~580 ms.)

The status line *resent: N* in the menu is the number of re-sent messages, a quick indicator of WiFi quality.

## 5. Link port emulation (`serial.c`)

`serial.c` (from gpSP) emulates the GBA link port registers: `SIOCNT`, `RCNT`, `SIODATA32`, `SIOMULTI0-3` and `SIOMLT_SEND`. It works out which hardware mode the game selected (Normal 8/32-bit, Multiplayer, UART or GPIO) from those registers. When the game starts a transfer, it schedules the completion and serial IRQ after the right number of cycles for the selected baud rate, and calls the active protocol emulator. `serial_next_event()` tells the CPU loop when the next serial event is due, so it is handled at the right cycle.

The **mode** chosen at connection time (`serial_mode`) selects which protocol handles the transfers:

| `serial_mode` | Handler |
|---|---|
| `SERIAL_MODE_SERIAL_POKE` | `serial_proto.c`, Pokémon multiplayer protocol |
| `SERIAL_MODE_SERIAL_AW1` / `AW2` | `serial_proto.c`, Advance Wars protocols |
| `SERIAL_MODE_RFU` | `rfu.c`, Wireless Adapter |
| `SERIAL_MODE_SERIAL_MSIO` | `serial_msio.c`, Nintendo's MultiSio library (Kirby & the Amazing Mirror) |
| `SERIAL_MODE_DISABLED` | No session: the link port behaves as with nothing plugged in |

## 6. Pokémon cable mode (`serial_proto.c`)

Gen3 Pokémon games use **Multiplayer mode** (16-bit words, up to 4 GBAs). The master's game sends **blocks of 1 checksum word + 8 data words**, one word per transfer, paced by a timer. Each slave answers with its own words in the same transfer. Before that, the games run a **handshake**: the slaves send `0xB9A0`, the master answers `0x8FFF`.

The emulation (gpSP's "latency tolerant" Pokémon protocol) has three states per console: **PREINIT (0) → HANDSHAKE (1) → CONNECTED (2)**.

- **HOST = master.** When the host's game starts a transfer, it immediately gets an answer. During the handshake, the answer is the handshake value of the guest, if the guest has reported being in that state. Once connected, the answer is the next word of the oldest **queued block** received from the guest, or zeros if none has arrived yet.
- **GUEST = slave.** A real slave doesn't start transfers. The master does. So on the guest, the emulator **fakes a master**: it raises serial IRQs on its own, about every 16.7 ms during the handshake and about every 1.7 ms (≈9.5 per frame) when connected. Each one feeds the game the next word of the host's queued blocks.
- **Blocks over the network.** When a console completes an 8-word block, it sends it as one 24-byte message (`MPK1` header + state flags + 8 words). Blocks that are all zero aren't sent, only the state is. Each side queues the other's blocks (up to **256**, about 4 s of data) and feeds them in order. The checksum word is computed locally from the words actually delivered, so it always matches.
- **Re-handshake detection.** If a game starts sending handshake tokens again (more than 18 in a row), the emulation goes back to the HANDSHAKE state. This happens when the game re-initializes the link, for example when entering the Cable Club room.
- **Peer timeout.** If a console hears nothing from the other's protocol layer for 240 frames (4 s), it forgets the peer's state. The game then sees the link as lost.

The log line `POKE blk M=… S=…` shows each completed block as the game saw it: master words and slave words.

The Advance Wars modes, in the same file, emulate a packet-based protocol with a "sync" phase for real-time key exchange. They are ported unchanged from gpSP and haven't been tested on PSP hardware.

## 7. Wireless Adapter mode (`rfu.c`)

The GBA Wireless Adapter (RFU) talks to the game over the link port in **Normal 32-bit mode**, with a command/response protocol: the game sends a command word (`0x9966LLCC`: CC = command, LL = number of argument words) plus arguments, and the adapter answers with `0x9966LL(CC+0x80)` plus data. In some phases the clock direction reverses so the adapter can push events to the game (*wait* responses). `rfu.c` is a **high-level emulation of the adapter** (from gpSP). It answers commands such as system status, broadcast setup (`0x16`), host start/accept (`0x19/0x1A`), broadcast search (`0x1C-0x1E`), connect (`0x1F-0x21`), send data (`0x24/0x25`), receive data (`0x26`), wait (`0x27`) and retransmit-and-wait (`0x37`). It exchanges broadcast and data packets with the other PSP through the transport.

### Flow control (added in this fork)

On a real adapter both consoles run in lockstep with the radio. Over ad-hoc WiFi, a hiccup can delay several packets, which then arrive **all at once**. Pokémon's wireless library (librfu, as decompiled by [pret](https://github.com/pret/pokefirered)) keeps a **20-slot receive queue** on the child console, and treats an overflow as a **fatal link error**. With gpSP's original logic, a burst of 21-22 packets after a WiFi hiccup broke the session right after both players sat down in the trade room.

This fork adds flow control between the two adapters:

- **Guest (child) pacing.** The guest's game receives at most **one data packet per frame**, with a small burst allowance of 2. Extra packets wait in the emulator's 64-packet queue instead of the game's 20-slot queue.
- **Consumption reports.** The guest reports how many host packets its game has actually consumed (a counter piggybacked on its data packets, tagged `CNS1`, plus a report at least every 30 frames).
- **Host back-pressure.** If the guest falls more than **12 packets** behind, the host's adapter answers the game's *wait* with **"no ACK from that child"** instead of "all acknowledged". librfu then simply re-sends that data on a later frame. This is behavior the library already handles on real hardware when a radio frame is lost. Back-pressure gives up after 180 consecutive stalls (3 s), so a dead guest can't block the host forever.
- **Retransmit requests** (`RTX_WAIT`, 0x37) don't re-send over the network. The transport is already reliable, and duplicates would fill the guest's queue.

The result: the game may slow down for a moment when WiFi hiccups, but it no longer overflows and drops the link. This made wireless trades, the Union Room chat and wireless battles work on real PSPs.

### Timer prescaler

FrogGBA has a speed hack that runs timers 2 and 3 faster at the 1024-cycle prescaler. librfu times its handshakes with those timers, so the hack is **disabled while a link session is open**.

## 8. Kirby cable mode (`serial_msio.c`)

Status: **works on two real PSPs** (story mode and sub-games, multiplayer v7). The full story, with the game's protocols in detail, the messages on the air and what each test build found, is in [KIRBY_LINK.md](KIRBY_LINK.md). This section is the summary.

Kirby & the Amazing Mirror doesn't have a protocol of its own like Pokémon: it uses **MultiSio**, Nintendo's multi-play communication library from the AGB SDK. Its source is known from the [katam decompilation](https://github.com/jiangzhengwenjz/katam) (`src/multi_sio.c`, `asm/multi_sio_asm.s`), and the European ROM (`B8KP`) contains the same library (`MultiSio4Sio32Load020820`).

### The MultiSio library

- Multiplayer mode, 115200 bps. Once per frame the game calls `MultiSioMain()`, which builds a **packet** of 14 halfwords: frame counter + flags, checksum, 20 bytes of game data, 2 "overrun" words.
- The master sends one word per **Timer 3** interrupt, 16 per frame: the sync word `0xFEFE`, then the packet. Every GBA shifts out its own word in the same transfer.
- Each receiver stores the words after a sync word; when word 11 arrives the packet is complete. A sync word is only accepted after a complete packet, so `0xFEFE` may appear inside the data. Once per frame the game checks the last complete packet of each player (the 12 checked words must add up to `0xFFF1`).

### What Kirby sends

Kirby runs a **lockstep** (`sub_08030E44` / `sub_08030FE0` in the decompilation): each packet carries the sender's frame number and the keys of its **last 8 frames**; every GBA uses everybody's keys of the frame 5 frames back, so the input delay is 5 frames. When a player's keys are late the game **stalls** (skips its logic for a frame), and it gives up after 16 stalled frames in a row. Before playing, the master sends its world data in 16-byte chunks with a stop-and-wait counter, and the players go through a handshake (`0x20/0x22/0x40/0x41/0x42`, where the slave's `0x42` is a single-frame pulse).

### Emulation

Same idea as the Pokémon mode: each PSP plays the other GBA.

- **Capture.** Every word our game shifts out is parsed exactly like the MultiSio receiver does. Each complete packet with a valid checksum is sent as one 32-byte message (`MSI1` header + flags + 12 words).
- **Playback.** The other player's packets are queued and played back to our game as a proper word stream (sync word + packet) in that player's `SIOMULTI` slot. On the HOST (master) every transfer started by the game gets the next word; on the GUEST (slave) a fake master raises the transfers and serial IRQs while the host's game runs its master (the host reports it in its messages).
- **One packet per game frame.** At most one packet of the other player completes between two of our game's sync words (two `MultiSioMain()` calls), as on hardware. Otherwise the game only sees the last one and could miss a one-frame state.
- **Faster transfers.** On a cable a packet reaches the other GBA while it is being sent. Here it must be sent completely, cross the WiFi and be played back, so the transfers run **3 times faster** than on hardware: on the host, Timer 3 ticks are shortened while it paces MultiSio (`main.c`); on the guest, the fake master is faster. A packet leaves and is played back in about 1/3 of a frame. (A tick must stay longer than one emulated 2-player transfer, 5242 cycles, so 3x is the limit.)
- **Catching up.** When packets pile up after a WiFi hiccup, consecutive packets with the same game data are merged, and Kirby's lockstep packets jump to the newest one (up to 6 skipped: each one repeats the previous 8 frames of keys). With no new packet for two frames, the last one is played again, which is what the game sees anyway when the other GBA has a lag frame.

### Player detection (before MultiSio)

Kirby's multiplayer screen doesn't start with MultiSio. It first finds the other GBAs **word by word**, one transfer per frame (`multi_boot_util.c` in the decompilation):

1. The master probes with Nintendo's MultiBoot protocol (`0x62xx`, looking for GBAs without a cartridge). A GBA with the cartridge answers `0x8F51`. The master needs the same answer in 30 transfers in a row.
2. The master then sends a counter, once per frame. Each slave checks that it goes up by exactly one per transfer, 31 times in a row, and then answers "ready" (`0x70AE`).
3. When the host's player starts, the master sends `0xE4E4` and both games reset MultiSio and continue with it.

The MultiSio emulation alone doesn't carry this, so the first test on real PSPs stopped here: the host kept probing (`send=6200`) and saw nobody (`0xFFFF`). Now, while the host's game makes 1 to 4 transfers per frame and no MultiSio packet, every word it sends is relayed (`MSR1` messages, once per frame). The guest's fake master replays them **in order**, one per frame (two when behind), so the counter check passes. The guest reports the word its game answers, and the host's game reads it from player 2's slot.

### Start-up

Ten frames after starting the lockstep (`sub_08030D4C`), each game must already hold the other player's keys for its own frame − 5, or the link fails. On a cable both start within a frame of each other. Over WiFi the master learns about the slave's last handshake step one trip later, so it starts later, and the slave would check too early. Measured in the simulator with about 30 ms per direction, that failed almost every time. Two things fix it, only during the first 12 frames of a lockstep (detected from the frame numbers in the packets):

- **Start-up wait.** Our emulator doesn't run more than 1 frame ahead of the newest frame received from the other player. It waits at the end of the frame, like for a stall.
- **Just-in-time playback.** The game sets its stall threshold at that check, from how many frames of the other player it holds then. The more it holds, the sooner it stalls later. So during the start-up the packet with the frame needed next is played (2 frames behind ours), not the newest. With 2 frames the game only stalls when a frame it needs is really missing. Not less: with a threshold of 1 the game's own ring buffer gets corrupted when it runs dry (it marks the newest entry as invalid).

### Stall guard

After the start-up, the game's own stalls (a frame without progress while the other player's keys are late) are left alone: they are short and the game handles them. Only when our game has stalled **8 frames in a row** (it drops the link after 16) does the emulator wait at the end of the frame, until a newer frame of the other player has arrived; then the game runs again, one frame per new frame received if needed, so it never reaches its limit. After 3 s without anything new the guard gives up.

A first version (test build 4) instead kept each emulator within 3 frames of the other player's newest frame. With a normal 30-60 ms WiFi that made both PSPs wait almost every frame: the game got slower and slower, and the extra ACKs sent while waiting made the WiFi itself slower. While waiting, re-sends and ACKs now go out at most once per frame time.

### Long WiFi stalls

If nothing arrives from the other PSP for 6 frames while both games are linked and our own game is still sending a packet every frame, the emulator **waits at the end of the frame** (servicing the network) until the other PSP is heard again, for up to 4 s. The game doesn't run during the wait, so it never counts those frames as stalls. The other PSP, receiving nothing either, waits too; whichever stopped first gets the other's last messages and resumes, so they can't block each other. After 4 s the other PSP is considered gone and the game is left to notice it (communication error). When both games pause at the same time (Kirby saves on both consoles at once), both PSPs go silent together; that's why a PSP whose own game stopped sending doesn't wait: otherwise both would wait for each other, which happened in the second test on real PSPs.

### Results in the simulator

`tests/link/sim/kirby_sim.c` runs the MultiSio library and Kirby's link code ported from the decompilation (player detection, connection, world data transfer, handshake, lockstep start and 15 to 30 s of play), on top of the real link sources, and checks every key consumed and the game state on both sides:

| Simulated WiFi | Result | Game stalls |
|---|---|---|
| 3 ms, no loss | pass | 0% |
| 12 ms + 6 ms jitter, 1% loss | pass | 0.2% |
| 25 ms + 10 ms jitter, 2% loss | pass | ~5% |
| 20 ms + 8 ms jitter, 10% loss | pass | ~5% |
| 20 ms, 1.5 s outage every 6 s | pass | ~1% |
| 45 ms + 15 ms jitter, 2% loss | pass | ~22% |
| one PSP at 57-58 fps | pass | ~4% |

The stalls are the game's own lockstep waiting for keys that are late: the game slows down a little, it doesn't break.

On **real PSPs** (round trip about 31 ms) the final build played the story mode and the sub-games without drops. The problems found on the way (player detection, both PSPs waiting for each other, burst losses, a pacing that slowed the game down, the start-up margin, Memory Stick writes) are described build by build in [KIRBY_LINK.md](KIRBY_LINK.md#6-development-journal-test-builds-1-to-7).

## 9. Integration with the emulator

- **CPU loop (`main.c`).** While a session is open, serial events are part of the cycle scheduler (`serial_next_event()` / `update_serial()`), and the serial IRQ is raised like any other interrupt. `link_frame_update()` is called once per frame from the vblank path.
- **Polling during waits.** When the game busy-waits on the Wireless Adapter, the network is polled at most once per ~1 ms of emulated time (16384 cycles), so answers arrive without hurting performance.
- **Menu.** While the FrogGBA menu is open, the network keeps being serviced (`link_menu_tick()`), but the game is paused. The other console waits, which is why opening the menu during a trade isn't recommended.
- **Exiting FrogGBA** closes the session (`link_shutdown()`, which also tells the other PSP). **Loading a save state** restarts the link protocol state, which isn't part of save states, so avoid it in the middle of a link activity.

## 10. Saving during a link session

FrogGBA writes the game's save memory (SRAM/Flash/EEPROM) to the Memory Stick a few frames (`WRITE_BACKUP_DELAY` = 10) after the game stops writing to it. That write is **synchronous** and can take one to several seconds on a Memory Stick, and the emulator freezes meanwhile. Pokémon saves right after a link battle or trade. The other console keeps running, sees silence, and the link breaks: one player ends up taken out of the room.

Since multiplayer v5, **while a link session is open**:

1. The save memory (up to 128 KB) is copied to a snapshot buffer.
2. A background thread writes the snapshot to the `.sav` file. The thread runs at priority 0x21, just below the emulator: it runs while the emulator yields (every frame during a session) or waits for the vblank. (It first ran just above the emulator, and the CPU part of each write could stop the game for a moment.) It holds a power lock while writing.
3. The emulator keeps running. If another save arrives while a write is in progress, it is retried on the next frame, so the newest data is always written last.
4. Any synchronous save path (exiting, suspending, loading another game) waits for the background write to finish first (up to 15 s).

Outside link sessions the original synchronous behavior is unchanged.

## 11. Diagnostics

With *Debug log* on, `link_log.c` writes `link_log.txt` (on the PSP from a low priority thread, so a slow Memory Stick never stops the emulation). It records connection steps, protocol events (handshakes, timeouts, queue overflows, Wireless Adapter commands), and every second a status block with CPU, link register, protocol and network counters (RTT, re-sends, unacknowledged messages, time since the last packet). Comparing both PSPs' logs side by side is the main debugging tool. It is buffered in RAM, written in large chunks and rate-limited, so it doesn't slow the game down. See [DEBUG_LOG.md](DEBUG_LOG.md).

## 12. Known limitations

- **Two consoles only.**
- **Only emulated protocols link:** Pokémon Gen3 cable, Advance Wars 1/2 cable, Kirby & the Amazing Mirror (MultiSio), and the Wireless Adapter. Generic cable games (Mario Kart Super Circuit, Four Swords, single-pak downloads, GameCube link) don't. Kirby's single-pak download play (sub-games with one cartridge) isn't supported either: both PSPs need the ROM.
- **WiFi quality matters.** Interference shows up as latency. The reliable channel and flow control keep the games consistent, but a long outage (several seconds) still exceeds the games' own timeouts.
- **Wireless Adapter mode is beta.** Only Pokémon FireRed has been tested on hardware.
- **Kirby: two players, each with the ROM.** Single-pak download play isn't emulated. Opening the FrogGBA menu drops the link after a few seconds. The game slows down for a moment when the WiFi is slow (its own lockstep stalls).
- **Fast forward and pausing** desynchronize the two games' pace and should be avoided during link activities.
- **PPSSPP** hasn't been tested.

## 13. Source map

| File | Origin | Notes |
|---|---|---|
| `source/src/link.c`, `link.h` | New | Ad-hoc transport, pairing, session, menu screens |
| `source/src/link_rel.c`, `link_rel.h` | New | Reliable ordered channel (PC-testable) |
| `source/src/link_log.c`, `link_log.h` | New | Debug log and counters |
| `source/src/serial.c`, `serial.h` | gpSP (libretro), adapted | Link port registers and scheduling |
| `source/src/serial_proto.c` | gpSP (libretro), adapted | Pokémon and Advance Wars cable protocols, 256-block queue, diagnostics |
| `source/src/rfu.c` | gpSP (libretro), extended | Wireless Adapter HLE + flow control for the PSP transport |
| `source/src/serial_msio.c` | New | MultiSio cable protocol (Kirby & the Amazing Mirror): capture, playback, player detection relay, start-up assist, stall guard, waits, lockstep trace |
| `.github/workflows/build.yml` | New | Builds `EBOOT.PBP` with the pspdev image on every push |
| `docs/KIRBY_LINK.md` | New | Kirby technical notes and development journal |
| `source/src/main.c` | FrogGBA, modified | Serial events in the CPU loop, frame hook, shutdown, faster Timer 3 in Kirby mode (host) |
| `source/src/memory.c`, `memory.h` | FrogGBA, modified | Link register access, background save thread |
| `source/src/gui.c` | FrogGBA, modified | *Link cable (ad-hoc)* submenu |
| `source/Makefile` | FrogGBA, modified | New objects; links `pspnet`, `pspnet_adhoc`, `pspnet_adhocctl`, `psputility`, `pspwlan` |
| `tests/link/` | New | PC unit test and two-process simulators (see [BUILDING_AND_TESTING.md](BUILDING_AND_TESTING.md)) |
