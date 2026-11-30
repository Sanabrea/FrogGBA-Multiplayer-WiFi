# Kirby & the Amazing Mirror over ad-hoc WiFi

Technical notes and development journal of the *Cable (Kirby)* link mode: how the game links on a real cable, why that is hard over WiFi, how FrogGBA emulates it between two PSPs, what each test build found on real hardware, and how it was tested.

**Status:** works on two real PSPs, in the story mode and in the sub-games (multiplayer v7). Round trip on the test PSPs: about 31 ms. The Pokémon modes are described in [HOW_IT_WORKS.md](HOW_IT_WORKS.md) and are unchanged.

- [1. Sources](#1-sources)
- [2. How Kirby links on a real cable](#2-how-kirby-links-on-a-real-cable)
- [3. Why it is hard over WiFi](#3-why-it-is-hard-over-wifi)
- [4. The emulation](#4-the-emulation)
- [5. Messages on the air](#5-messages-on-the-air)
- [6. Development journal (test builds 1 to 7)](#6-development-journal-test-builds-1-to-7)
- [7. Problems found in the simulator before any PSP test](#7-problems-found-in-the-simulator-before-any-psp-test)
- [8. Testing tools](#8-testing-tools)
- [9. Diagnostics](#9-diagnostics)
- [10. Limitations and notes](#10-limitations-and-notes)
- [11. Constants](#11-constants)

---

## 1. Sources

- The [katam](https://github.com/jiangzhengwenjz/katam) decompilation of Kirby & the Amazing Mirror (USA), which builds a matching ROM. The files that matter: `src/multi_sio.c` and `asm/multi_sio_asm.s` (Nintendo's MultiSio library), `src/multi_boot_util.c` (player detection), `src/multi_08030C94.c` (handshake, world data, lockstep), `src/multi_08032E98.c` (link error screen), `src/main.c` (game loop).
- The European ROM (`B8KP`) was checked to use the same library: it contains the version string `MultiSio4Sio32Load020820` and the same constants in `MultiSioIntr` (packet size 14 halfwords, receive complete at word 11: `cmp r10,#13` / `cmp r10,#11` at ROM offset `0x1598EC`).
- The debug logs (`link_log.txt`) of both PSPs from each test on real hardware.

## 2. How Kirby links on a real cable

Kirby uses the link port in **Multiplayer mode** (16-bit words, 115200 bps, up to 4 GBAs, one cartridge each). There are three layers, in the order the game uses them.

### 2.1 Player detection (word by word)

When the players choose multiplayer, `multi_boot_util.c` takes over the serial interrupt and finds the other GBAs with **one transfer per frame**. Each GBA's serial interrupt handler (`sub_08030898`) sees the words of all GBAs.

| Word | Who | Meaning |
|---|---|---|
| `0x62xx` | master | MultiBoot `MASTER_INFO` probe (Nintendo's single-pak protocol, looking for GBAs **without** a cartridge) |
| `0x72xx` | slave | A GBA without cartridge in the BIOS MultiBoot mode |
| `0x8F51` | slave | A GBA **with** the Kirby cartridge, in the multiplayer screen |
| `0x2000`+counter | master | Counter 0x100..0x1FFF in the low 13 bits, mode flags in the top 3 (`1 << 13` for the main game) |
| `0x70AE` | slave | "Ready": the counter went up by one in 31 transfers in a row |
| `0xE4E4` | master, then slaves | Start |
| `0x8F52` | any | Written when detection ends |

States (`gUnk_0300050C`):

- **0, detection.** The master probes with MultiBoot. Every handler stores the other GBAs' words; after **30 transfers in a row** with the same, non-`0xFFFF` words, the master looks at them: `0x72xx` means single-pak mode (download the game), `0x8F5x` means multi-cartridge mode, both means error.
- **1, multi-cartridge.** Each frame the master sends its counter. Each slave checks that the counter goes up by exactly one per transfer (and that the mode flags match its own), and answers `0x70AE` after 31 good ones, `0x8F51` before. The master counts the slaves that answer `0x70AE`. When everybody has been ready for 90 frames the master's player can press START: the master sends `0xE4E4`, every GBA answers `0xE4E4` and leaves detection (`unk02 = 3`), resets MultiSio and waits 9 frames.
- If nothing changes for 180 frames, detection restarts.

### 2.2 The MultiSio library

Nintendo's AGB SDK multi-play library, configured in Kirby for 20-byte blocks.

**Packet** (`struct MultiSioPacket`, 14 halfwords):

| Halfword | Content |
|---|---|
| 0 | Frame counter (low byte); flags (high byte): receive error flags, load request, download success, load success |
| 1 | Checksum: `~(sum of the other 11 checked words) - 14`, so the 12 checked words add up to `0xFFF1` |
| 2-11 | 20 bytes of game data |
| 12-13 | "Overrun catch" area, not checked |

**Transfers.** The master runs Timer 3 with a count of `16777216 / 60 / 16` = 17476 cycles: **16 transfers per frame**. Its Timer 3 interrupt (`MultiSioIntr`) sends the sync word `0xFEFE`, then the 14 packet words, then repeats the last word until the next frame. Slaves run the same routine on their serial interrupt. Once per frame the game calls `MultiSioMain()`, which builds the next packet (`MultiSioSendDataSet`, restarting the master's timer) and checks the packets received during the last frame (`MultiSioRecvDataCheck`).

**Receiver.** For each player: a sync word is only accepted when the previous packet is complete (word counter above 11), so `0xFEFE` may appear inside the data. When word 11 arrives the packet is complete (`syncRecvFlag`). Once per frame the last complete packet of each player is checked (checksum `0xFFF1`) and copied to `gMultiSioRecv[player]`; a failed or missing packet leaves the previous one there. Each GBA also receives **its own** packet (its own word comes back in its own slot), and the game checks that it did.

**Master detection.** The master is the GBA with ID 0 and SI low, with SD high ("all GBAs ready").

### 2.3 Game protocol on top of MultiSio

The 20-byte block has three layouts, told apart by the first byte:

| First byte | Use | Content |
|---|---|---|
| `0x02` | Handshake (`pat2`) | game mode, `0x123`, 8 bytes per player (random seed + world checksum), player bit masks, state byte |
| `0x03` | World data (`pat1`) | chunk counter, 16 bytes of the master's world data |
| `0x20` | Lockstep (`pat0`) | game mode, keys of the last 8 frames, frame number (u32) |

**Handshake** (`sub_0803169C` ... `sub_08031BB0`): the master sends `0x20` until every slave reports `0x40`/`0x41` for 10 frames, then `0x22`; a slave goes `0x40` → `0x41` when it sees `0x20` with its bit, and when it sees `0x22` it sends **`0x42` for a single frame**, `0x41` for two frames, then `0x42`. The master finishes when it sees `0x42`. Errors: a connected player missing for more than 10 frames (`-4`), wrong game mode (`-5`), overall timeout of 60 frames.

**World data** (`sub_080324BC` / `sub_080326C0`): stop-and-wait. The master sends a chunk with a counter and moves on when the slave's counter is one higher; either side gives up after 16 frames without progress (the slave after 64 frames if it never hears the master).

**Lockstep** (`sub_08030E44`, `sub_08030FE0`, `sub_08030D4C`): every frame each GBA sends its frame number and the keys of its last 8 frames (12 bits each: 10 keys + 2 bits of a game state check), packed into 6 halfwords. Received keys go to a 16-entry ring per player. Each GBA plays everybody's keys of **5 frames earlier** (input delay). Ten frames after the lockstep starts, `sub_08030D4C` checks that every player's frame `(our frame − 5)` is already in the ring and records how many frames beyond it are there: the **margin** `u`. From then on:

- a GBA **stalls** (doesn't run its game logic that frame) when the other player's newest frame minus the frame being played is less than `u − 1`;
- error **7** after more than 16 stalled frames in a row; **6** if a needed frame is missing; **3** if a packet isn't a lockstep packet; **4** wrong game mode; **5** sync check failed; **8** the state check bits differ (desync).

On any error the game shows the communication error screen and **turns MultiSio off at once** (`sub_08032E98`).

A detail that turned out to matter: the ring marks the entries between the write and read positions as invalid every frame. With a margin `u` of 1, the game may play the last frame it has; if no new packet arrives the next frame, the read position equals the write position and the marking overwrites the newest entry. The next packet is then parsed against garbage, and a later frame fails with error 6. On a cable `u` is 4 or 5 and this never happens.

## 3. Why it is hard over WiFi

On a cable a packet reaches the other GBA while it is being sent: the one-way delay is one frame, the same on every GBA, every frame. Over ad-hoc WiFi:

- **A packet must be complete before it can be sent.** Capture (the packet goes out word by word, 16 per frame), radio, playback (word by word again) and the wait for the next `MultiSioMain()` all add up.
- **Two independent clocks.** Each PSP emulates at its own pace; nothing locks one GBA's frame to the other's.
- **Jitter, bursts and losses.** Datagrams arrive in clumps, sometimes 2 per frame and then none; losses come in bursts.
- **The start-up check has a tight budget.** The master finishes the handshake when it sees the slave's single-frame `0x42`, one trip later than the slave. Ten frames after starting, each side needs the other's frame 5. Working it out with a one-way latency of `P` frames: if the master sees the `0x42` pulse, the check passes only if `P(slave→master) + P(master→slave) ≤ 8` frames; if the pulse is missed (packet skipped or overwritten), `≤ 5`. With about 30 ms per direction, the first version of the emulation failed this check almost every time in the simulator.
- **The game's margin is set once,** at that check, from the latency of that moment. If the WiFi is slower later, the game stalls; if it was set to 1, the ring corruption above can follow.
- **Short stalls are harmless; 16 in a row are fatal.**

## 4. The emulation

The code is in `source/src/serial_msio.c`, with small hooks in `serial.c`, `link.c`, `link_rel.c` and `main.c`. The HOST is player 1 (MultiSio master), the GUEST player 2 (slave).

### 4.1 Packets: capture and playback

- **Capture.** Every word our game shifts out goes through a copy of the MultiSio receiver logic. Each complete packet with a valid checksum is sent to the other PSP as one message. Packets with a bad checksum (the game has the port set up but isn't calling `MultiSioMain()`) are not sent.
- **Playback.** The other player's packets are queued (64) and played to our game as a proper word stream: sync word, then the 12 checked words, in that player's `SIOMULTI` slot. The idle line is `0x0000` (or `0xFFFF` when nobody is there), never the sync word, so the game's receiver stays aligned.
- **Host:** every transfer the game starts gets the guest's next word, its own word in slot 0 and `0xFFFF` in slots 2-3.
- **Guest:** a fake master raises a transfer and a serial interrupt every 5825 cycles while the host reports that its MultiSio master is running (more than 4 transfers per frame).
- **At most one packet per game frame.** A frame window opens when our game sends its own sync word (it has just called `MultiSioMain()` and read its packets). At most one packet of the other player completes per window; a packet still being played at the boundary uses the next window. Without this, two packets could complete before one `MultiSioMain()` and the game would only see the second one: the handshake's single-frame `0x42` was lost that way.
- **3 times faster transfers.** On the host, Timer 3 is started with a third of its count while the game paces MultiSio with it (`main.c`, `timer_control_high`); on the guest the fake master runs at the same rate. A packet leaves and is played back in about a third of a frame instead of a whole frame. (4 times was tried first: a 4369-cycle tick is shorter than one emulated 2-player transfer at 115200 bps, 5242 cycles, so every other word was lost.)
- **Catching up.** When the queue has more than one packet: consecutive packets with the same game data are merged, and lockstep packets (first byte `0x20`) jump to the newest one, up to 6 skipped: each one repeats the previous 8 frames of keys. With nothing new for two frames, the last packet is played again, which is what the game sees anyway when the other GBA has a lag frame.

### 4.2 Player detection relay

The packet emulation doesn't carry the word-by-word detection (section 2.1), so the first test on PSPs stopped there. While the host's game makes 1 to 4 transfers per frame and no MultiSio packet:

- every word the host's game sends is relayed (`MSR1` message, once per frame with that frame's words);
- the guest's fake master **replays them in order**, one per frame (two when behind), at least 35000 cycles apart, so the counter check (exactly +1 per transfer, 31 times) passes;
- the guest reports the word its game answers (when it changes, and every 10 frames); the host's game reads it in player 2's slot (or `0xFFFF` if no report for 1 s).

### 4.3 Start-up assist

During the first 12 lockstep frames (detected from the frame numbers in our own packets; a new lockstep restarts its counter at 0):

- **Start-up wait.** Our emulator doesn't run more than **1 frame** ahead of the newest frame received from the other player (it waits at the end of the frame), up to 3 s in total per lockstep. The frame "now" counts the packet being sent (a packet is complete only a third of a frame after `MultiSioMain()`).
- **Just-in-time playback.** The packet played is the oldest one with a frame number of at least `ours − 2`; older ones are dropped, newer ones wait. If none is recent enough the window is kept free for it.

Result: the sync check always passes, and the game's margin is 2 or 3 (simulator) instead of whatever the WiFi gave at that moment. 2 is the minimum safe value (section 2.3).

### 4.4 Waits

All waits happen at the end of a frame (`link_wait_for_peer()` in `link.c`), keep servicing the network, and are bounded:

| Reason | When | Ends | Timeout |
|---|---|---|---|
| Other PSP silent | Nothing from it for 6 frames while both games are linked **and our own game sent a packet this or last frame** | Any message from it | 4 s, then the other PSP is considered gone and the game notices |
| Start-up | Section 4.3 | The needed frame arrives | 3 s in total per lockstep |
| Stall guard | Our game has stalled 8 frames in a row (same frame number in 8 packets; it gives up after 16) | A newer frame of the other player arrives (one game frame then runs) | 3 s |

While waiting, re-sends and ACKs go out at most once per 16 ms.

Two rules come from real-PSP failures: a PSP whose own game stopped sending never waits (both games pause together when they save, and both PSPs waiting for each other blocked for 4 s), and there is no general "stay close to the other player" pacing (it made both PSPs wait almost every frame, see build 4/5).

### 4.5 Reliable channel: redundant copies

Kirby mode sends each message (one per frame) right away, and every datagram also carries copies of up to **8 unacknowledged messages: the oldest ones and the newest ones** (`rel_collect_redundant()` in `link_rel.c`). The receiver delivers in order, so it is blocked on the oldest hole: copying it repairs a lost datagram 16 ms later instead of after the re-send timer. The copies don't touch the re-send timers, so the normal re-send path stays as a fallback.

| Unit test, one message per frame | p99 | max |
|---|---|---|
| immediate send, 5% loss | 160 ms | 282 ms |
| + copies (oldest and newest), 5% loss | 56 ms | 93 ms |
| + copies, 30% loss | 87 ms | 160 ms |
| + copies, 150 ms outage every 2 s | 219 ms | 259 ms |
| copies of the newest 6 only (build 3), same outages | 276 ms | 392 ms |

### 4.6 Memory Stick writes

Two things could stop one PSP for 100-300 ms while the other waited for it: the debug log, written once per second from the emulation thread, and the background save thread, which ran above the emulator. On the PSP the log is now written by a low priority thread (double buffer; lines are dropped and counted if it falls behind), and the save thread runs just below the emulator.

## 5. Messages on the air

These travel as messages of the reliable channel (records inside `DATA` datagrams, see [HOW_IT_WORKS.md](HOW_IT_WORKS.md#3-the-ad-hoc-transport-linkc)). Link protocol version **4**. Little endian.

### `MSI1`: MultiSio packet / status

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Magic `0x4D534931` (`MSI1`) |
| 4 | 4 | Flags: bits 0-15 packet sequence; bit 16 our game is making packets; bit 17 our game is the MultiSio master (many transfers per frame); bit 31 a packet follows |
| 8 | 24 | (if bit 31) the 12 checked words of the packet |

Sent for every valid packet our game completes, and without a packet when the flags change or every 15 frames.

### `MSR1`: word relay (player detection)

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Magic `0x4D535231` (`MSR1`) |
| 4 | 4 | Flags: bit 0 the next field is valid |
| 8 | 2 | The sender's current `SIOMLT_SEND` word (the guest's answer) |
| 10 | 1 | Number of words that follow (0-4) |
| 11 | 1 | Unused |
| 12 | 2 × n | Host: the words its game sent this frame, in order |

## 6. Development journal (test builds 1 to 7)

Each build was tested on two real PSPs with the debug log on, and the logs of both were compared. "Simulator" means `tests/link/sim/kirby_sim.c` (section 8).

### Build 1: first version (`Cable (Kirby)` mode)

- **Contents:** MultiSio packet emulation (4.1), start-up assist with a 2-frame lead, silent-peer wait, redundant copies of the 6 newest messages. Passed the simulator, which at that point started directly with MultiSio.
- **PSP test:** nothing connected. Host log: `send=6200`, `mul=6200/FFFF/FFFF/FFFF`, one transfer per frame for 74 s; guest: no packets. The host's game was probing with MultiBoot and saw nobody (`0xFFFF`) in player 2's slot.
- **Cause:** Kirby finds the players word by word before MultiSio (2.1); only MultiSio packets were carried. (The guest's game wasn't in the multiplayer screen in that session either: both players must choose multiplayer.)
- **Fix (build 2):** the word relay (4.2). The simulator got the detection phase, ported from `multi_boot_util.c`; with build 1 it reproduces the exact log above.

### Build 2: player detection relay

- **PSP test:** detection worked and both games reached the lockstep, twice.
  - Story mode: the guest's game turned MultiSio off about 45 frames after the lockstep started (a game error); the host followed 20 frames later.
  - Mini-games: 8 s of lockstep at 60 packets per second each way, round trip ~31 ms. Then both games stopped sending packets for a few frames at the same moment, and **both PSPs waited for each other for 4 s** (`MSIO waited 4000 ms ... giving up` in both logs); the link was lost.
- **Cause:** the silent-peer wait started on 6 silent frames while our own game had sent a packet in the last 8 frames. When both games pause at once (both save after the menu), both PSPs see silence and both wait, with nothing in flight.
- **Fix (build 3):** wait only while our own game still sends every frame. Reproduced in the simulator with `SIM_SAVE_PAUSE` and a low delay (the pauses must fall within 2 frames of each other). Also added the lockstep trace (section 9) to find the story-mode error.

### Build 3: no mutual wait, lockstep trace

- **PSP test:** the **story mode played perfectly** (3669 lockstep frames, over a minute) and dropped only when the FrogGBA menu was opened on one PSP (expected: that game pauses and the other gives up). Mini-games: after the menu, the game paused to load, continued the same lockstep, and about 95 frames later it dropped.
- **Logs:** in that stretch the round trip went from 31 ms to about 580 ms, unacknowledged messages from 2 to 45, and only 42-46 new messages per second arrived although 60 were sent (datagram loss about 25-30%).
- **Cause:** the copies covered the 6 newest unacknowledged messages. After a burst of losses the oldest one, which the receiver was blocked on, was not copied and waited for the re-send timer (with back-off), so everything behind it waited too. Kirby stalled more than 16 frames.
- **Fix (build 4):** copies of the oldest and newest unacknowledged messages, up to 8 (4.5); and a "lockstep pacing" that kept each emulator within 3 frames of the other player's newest frame, so that slow WiFi would slow both down instead of stalling the game.

### Build 4: burst repair, lockstep pacing

- **PSP test:** **nothing dropped**, story mode or mini-games; Pokémon still worked. But the game got **slower and slower** as it went on, first on one PSP (whose own controls felt slow while the same character looked fine on the other PSP), then on both.
- **Logs:** pacing waits on almost every frame: up to 300-600 ms per 60 frames on the host, 100-200 ms on the guest. Datagrams went from ~60 to 110-124 per second, and the round trip from 31 ms to 160-260 ms.
- **Cause:** with a normal 30-60 ms WiFi the two leads add up to about the round trip in frames, so "3 frames each" made both wait constantly. And the wait loop serviced the network every millisecond, sending an ACK for almost every datagram received: more traffic, higher latency, more waiting.
- **Fix (build 5):** the pacing was replaced by the stall guard (4.4: only after 8 stalled frames in a row), and the wait loop sends at most once per 16 ms. Simulator with a normal WiFi: each side waits about 0.1 s in 25 s of play.

### Build 5: stall guard

- **PSP test:** the mini-games were fine; the story mode dropped twice and worked the third time; still slow.
- **Logs:** both PSPs were still running **build 4** (hundreds of `waited ... for the other player to catch up` lines, a build 4 message; none of build 5). The build 5 download had very likely given the previous file: every build was delivered with the same file name, `EBOOT.PBP`.
- **Also found:** one story-mode drop happened right at a lockstep start: in the frame of the sync check, the other player's frame arrived one frame late (real WiFi delivers in bursts more than the simulator), so the check failed, or passed with a margin of 1 (the ring corruption of 2.3, the likely cause of a drop after 30 s of play).
- **Fix (build 6):** start-up lead of 1 frame instead of 2, start-up waits up to 3 s; the build name shown in the Link menu and written to the log; builds delivered as uniquely named zip files.

### Build 6: safer start, build name

- **PSP test:** both PSPs on `MP-WiFi v7 test 6`; **smooth, no drops**; now and then a short jump.
- **Logs:** waits of 100-300 ms every 10-20 s, nearly always on **one** PSP at a time while the other was silent (a radio outage usually affects both directions). A PSP was stopping for a moment.
- **Cause:** synchronous Memory Stick writes: the debug log (once per second from the emulation thread) and the background save thread running above the emulator (Kirby saves often in the story mode).
- **Fix (build 7):** asynchronous log writer thread, save thread below the emulator, and log lines for slow Memory Stick writes and save durations (4.6).

### Build 7: Memory Stick writes in the background

- **PSP test:** "works perfectly" in Kirby (story mode and sub-games) and in Pokémon.
- Released as **multiplayer v7** (build name `MP-WiFi v7`).

## 7. Problems found in the simulator before any PSP test

| Problem | How it showed | Fix |
|---|---|---|
| Speed-up of 4 | The host's packets always had a bad checksum: a 4369-cycle tick is shorter than one emulated 2-player transfer (5242 cycles), so every other word was dropped | 3 times (5825 cycles) |
| Lockstep sync check | `lockstep sync failed (error 5)` with 25 ms + jitter: one side started several frames later | Start-up wait (4.3) |
| Lost handshake pulse | The master missed the slave's single-frame `0x42` and started 3 frames late | One packet per game frame (4.1) |
| Head-of-line blocking | With 2% loss a lost datagram held all the following messages for a re-send timeout (~120 ms or more) | Redundant copies (4.5) |
| Margin of 1 | The game failed with error 6 tens of frames after starting: the ring corruption of 2.3 | Just-in-time playback 2 frames behind (4.3), never less |
| Stale "own frame" | At the start of a frame our packet isn't complete yet, so the target was computed from the previous frame | Count the packet being sent |
| Frame number wrap | The frame number is 32 bits; reading 16 would have restarted the start-up logic after ~18 minutes | Read both halfwords |

## 8. Testing tools

- **`tests/link/sim/kirby_sim.c`** (run with `run_kirby.sh`): two processes, one per PSP, each with a GBA model (timers, serial IRQs, Timer 3 paced MultiSio master or serial IRQ slave) running C ports of `multi_sio.c` and of Kirby's link code: player detection (`multi_boot_util.c`, `sub_08031DF0`), connection, world data stop-and-wait, the handshake with its timeouts, the lockstep start check and the lockstep with stalls and errors 3 to 8. They use the real `link.c`, `link_rel.c`, `serial.c`, `serial_msio.c` and a mock of the PSP ad-hoc API over UDP with loss, delay, jitter, rate limit and outages. Each side checks every key it plays for the other player (keys are a known function of player and frame) and prints a hash of the game state at lockstep frame 600: both must match. Variables: `SIM_FPS_HOST`, `SIM_FPS_GUEST`, `SIM_DEBUG=1`, `SIM_SAVE_PAUSE=N`.
- **Reproducing a PSP failure first.** For builds 1, 2 and 3 the simulator was run with the previous build's `serial_msio.c` and reproduced the failure seen in the PSP logs (detection stuck at `0x6200`; both PSPs waiting 4 s; burst recovery), then with the fix.
- **`tests/link/unit/test_link_rel.c`:** the reliable channel over a simulated link, now with one-message-per-frame cases with and without redundant copies and with periodic outages.
- **Windows:** `run_kirby.sh`, `run_cable.sh` and the unit test build with zig (`pip install ziglang`) from Git Bash; the PSP mock has a Winsock / Win32 timer path.
- **GitHub Actions:** `.github/workflows/build.yml` builds `EBOOT.PBP` with the `pspdev/pspdev` image on every push and keeps it as an artifact. All test builds were made this way.

Final simulator results (build 7):

| Simulated WiFi | Result | Game stalls |
|---|---|---|
| 3 ms | pass | 0% |
| 25 ms + 10 ms jitter, 2% loss | pass | ~5-8% |
| 30 ms + 20 ms jitter, 25% loss | pass | ~20% (runs of at most 5-6) |
| 45 ms + 15 ms jitter, 2% loss | pass | ~20-29% |
| 1.5 s outage every 6 s | pass | ~1-2% |
| both games pause 25 frames together | pass | 0% |
| one PSP at 57 fps | pass | ~2-7% |

## 9. Diagnostics

With *Debug log* on, the Kirby mode adds to `link_log.txt` (field by field in [DEBUG_LOG.md](DEBUG_LOG.md)):

- `LINK build MP-WiFi v7, link protocol 4` at the start of each session.
- `S msio` once per second: our state, the other player's, queue, packets sent / received / played / merged / skipped / replayed, fake master transfers, word relay counters, waits (and stall guard waits).
- Events: `MSIO host is in word-by-word mode (player detection)`, `MSIO lockstep started`, `MSIO lockstep ended`, `MSIO waited N ms for the other PSP`, `MSIO lockstep: our game stalled N frames, waited ...`, `LOG a Memory Stick write took N ms`, `SAVE written in the background in N ms`.
- `MSIO trace`: the last 40 lockstep frames as `our_frame/played_frame/queue/events` when a lockstep ends or a game stops sending in the middle of one. A repeated `our_frame` means our game stalled; the trace shows whether the other player's frames were arriving late, in bursts, or not at all.

## 10. Limitations and notes

- **Two players.** The game supports four; the link is between two PSPs.
- **Both PSPs need the ROM.** Single-pak download play (the master sends a sub-game to a GBA without cartridge, `Sio32MultiLoad`) isn't emulated.
- **Opening the FrogGBA menu drops the link** after a few seconds: that game pauses and the other one gives up. Leave multiplayer in the game first.
- **WiFi quality.** When the WiFi is slow the game stalls more often (it slows down for a moment) instead of dropping; a short outage can show as a jump.
- The Kirby-specific parts (lockstep packets, frame numbers, start-up check) are described in the table at the top of `serial_msio.c`. Another game using MultiSio could get packet emulation by adding its block size, sync word and checksum there; the start-up assist and the stall guard need a lockstep with frame numbers in the packets.

## 11. Constants

| Constant | Value | Why |
|---|---|---|
| `MSIO_SPEEDUP` | 3 | Faster transfers; 4 is too fast for the emulated 115200 bps transfer |
| `MSIO_RXQ_SIZE` | 64 | Packets queued from the other PSP (~1 s) |
| `MSIO_REPEAT_WINDOWS` | 2 | Replay the last packet after 2 frames without one |
| `max_skip` (Kirby) | 6 | Lockstep packets skipped in a row (each carries 8 frames) |
| `MSIO_STARTUP_FRAMES` | 12 | Start-up covers the sync check at frame 10 |
| `MSIO_STARTUP_LEAD` | 1 | Max frames ahead of the other player during the start-up |
| `MSIO_STARTUP_FEED_LAG` | 2 | Just-in-time playback; less gives a margin of 1 |
| `MSIO_STARTUP_TIMEOUT_US` | 3 s | Total start-up waiting per lockstep |
| `MSIO_STALL_GUARD` | 8 | The game gives up after 16 stalled frames |
| `MSIO_FREEZE_FRAMES` | 6 | Silent frames before waiting for the other PSP |
| `MSIO_WAIT_OWN_RECENT` | 2 | Only wait if our game sent a packet this or last frame |
| `MSIO_FREEZE_TIMEOUT_US` | 4 s | Then the other PSP is considered gone |
| `MSIO_RAW_MAX_WORDS` | 4 | Host transfers per frame still relayed word by word |
| `LINK_MSIO_COPIES` | 8 | Redundant copies per datagram |
