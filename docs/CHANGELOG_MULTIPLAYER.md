# Multiplayer changelog

The multiplayer WiFi feature was developed through a series of test builds, each checked on two real PSPs (Pokémon FireRed for v1-v6, Kirby & the Amazing Mirror and Pokémon for v7) and with debug logs from both consoles. This is what each build changed and why.

## v7: Kirby & the Amazing Mirror

*Link protocol version 4. Incompatible with older builds (both PSPs must be updated). Build name in the menu: `MP-WiFi v7`.*

Kirby & the Amazing Mirror now links between two PSPs: story mode and sub-games, tested on real hardware. Pokémon (Cable Club and Union Room) works as in v6 and was tested again with this build. The technical story is in [KIRBY_LINK.md](KIRBY_LINK.md); the list below follows the seven test builds in order.

### What v7 adds

- **New link mode *Cable (Kirby)*** (`serial_msio.c`), chosen by *Auto* for Kirby & the Amazing Mirror (game code `B8K*`, every region). It emulates Nintendo's **MultiSio** library, which Kirby uses for its 2-4 player link, for two PSPs. See [HOW_IT_WORKS.md](HOW_IT_WORKS.md#8-kirby-cable-mode-serial_msioc).
- Each PSP captures its game's MultiSio packets and plays back the other player's ones as a proper word stream, at most one per game frame. The transfers run 3 times faster than on hardware (host: shorter Timer 3 ticks; guest: faster fake master) to save latency.
- **Player detection relay**: the word-by-word detection Kirby runs before MultiSio is relayed between the PSPs.
- **Kirby start-up assist.** Kirby checks, 10 frames after starting its lockstep, that it already holds the other player's keys from 5 frames back. Over WiFi one side starts several frames later and the check failed. During the first 12 lockstep frames the emulator stays close to the other player and plays its packets just in time, so the check passes and the game sets the lowest safe stall threshold.
- **Waiting for the other PSP.** When nothing arrives for 6 frames while both games are linked (and our own game is still sending), the emulator waits at the end of the frame (up to 4 s) instead of letting the game run ahead and give up.
- **Stall guard**: when the game has stalled 8 frames in a row (it drops the link after 16), the emulator waits for the other player's next frame.
- **Redundant copies in the reliable channel** (`rel_collect_redundant`): Kirby's one message per frame goes out with copies of unacknowledged ones (the oldest and the newest), so a lost datagram is repaired 16 ms later instead of a round trip later.
- **Debug log and saves in the background**: neither can stop the emulation any more while the Memory Stick is slow.
- **Diagnostics**: `S msio` status line, lockstep trace, word relay counters, build name, slow Memory Stick writes and save durations in `link_log.txt`.
- **New simulator** `tests/link/sim/kirby_sim.c` with the MultiSio library and Kirby's link code (player detection, handshake, world data, lockstep) ported from the [katam](https://github.com/jiangzhengwenjz/katam) decompilation. Passes with up to 45 ms + 15 ms of jitter per direction, 25% loss, 1.5 s outages, both games pausing together and PSPs running at different speeds.
- The PC simulators and the unit test also build on **Windows** with zig (`pip install ziglang`), from Git Bash.
- **GitHub Actions** builds `EBOOT.PBP` on every push.
- Pokémon modes: unchanged (the Pokémon cable simulator still passes).

### Test build 1: first version

- MultiSio emulation, start-up assist (2 frames), waiting for a silent PSP, redundant copies of the 6 newest unacknowledged messages. Passed the simulator, which then started directly with MultiSio.
- **On PSPs nothing connected**: the host kept probing with MultiBoot (`send=6200`) and saw nobody (`0xFFFF`). Before MultiSio, Kirby's multiplayer screen finds the other GBA word by word (MultiBoot probe, `0x8F51` answer, a counter checked 31 times, `0x70AE`, `0xE4E4`), and only MultiSio packets were carried.

### Test build 2: player detection relay

- **Player detection relay**: the host's words are relayed and replayed in order by the guest, and the guest's answer is reported back. The simulator got the detection phase (it reproduces the build 1 failure).
- **On PSPs**: detection worked and both games reached the lockstep. Story mode: the guest's game dropped about 45 frames after the lockstep started. Mini-games: 8 s of lockstep, then both games stopped sending packets at the same moment (both pausing at once, most likely to save) and **both PSPs waited for each other for 4 s**, so the link was lost.

### Test build 3: no mutual wait, lockstep trace

- **No mutual wait**: a PSP now only waits for the other one while its own game is still sending packets every frame. Reproduced in the simulator with `SIM_SAVE_PAUSE`.
- **Lockstep trace in the debug log**: the last 40 lockstep frames (our frame, the other player's frame played back, queue, events) are written when a lockstep ends or a game stops sending, to find out why the story mode broke right after the players were detected.
- **On PSPs**: the story mode played perfectly and dropped only when the FrogGBA menu was opened. In a mini-game the WiFi lost about 25-30% of the datagrams for ~2 s; the round trip went from 31 ms to ~580 ms and Kirby dropped the link.

### Test build 4: burst repair, lockstep pacing

- **Lost datagrams repaired right away, even after a burst**: the redundant copies only covered the 6 most recent unacknowledged messages, so after a burst the oldest one, which the receiver was blocked on, waited for the slow re-send timer. Now each datagram carries up to 8 copies: the oldest unacknowledged messages and the newest ones. In the unit test, 150 ms outages now cost at most 259 ms instead of 392 ms.
- **Lockstep pacing** (replaced in build 5): during the whole Kirby lockstep a PSP didn't run more than 3 frames ahead of the other player's newest frame. In the simulator with 25% loss and 30+20 ms of delay, the game's stalls went from 22% of the frames (runs of up to 6) to 3% (runs of 1).
- **On PSPs**: nothing dropped any more, story mode or mini-games, and Pokémon still worked; but the game got slower and slower.

### Test build 5: stall guard instead of pacing, fewer ACKs

- The pacing of build 4 made both PSPs wait almost every frame with a normal 30-60 ms WiFi (up to 600 ms per second on the host, whose own controls then felt slow), and the wait loop sent an ACK for almost every datagram received: 110-124 datagrams per second instead of ~60, which pushed the round trip from 31 ms to 160-260 ms and caused even more waiting.
- Now the game's own short stalls are left alone, as in build 3; the emulator only waits when the game has stalled 8 frames in a row (it drops the link after 16), until the other player's next frame arrives. During a wait, re-sends and ACKs go out at most once per frame time. In the simulator with a normal WiFi each side now waits about 0.1 s in 25 s of play.
- **On PSPs**: the logs showed both PSPs still running build 4 (the download had given the previous file, which had the same name).

### Test build 6: safer lockstep start, build shown in the menu

- The logs of the build 5 test (build 4 on both PSPs) showed the story mode dropping right at a lockstep start: the other player's frame that Kirby checks arrived one frame late, because on real WiFi packets come in bursts more than in the simulator. Arriving just in time also lets the game set a stall threshold of 1, which later corrupts its key ring when it runs dry (the drop after 30 s of play).
- During the first 12 lockstep frames a PSP now stays at most 1 frame ahead of the other player's newest frame (it was 2), and may wait up to 3 s in total. In the simulator the game's threshold is now always 2 or 3.
- The build name (`MP-WiFi v7 test 6`) is shown in the Link menu status line and written to the debug log, to check which build each PSP runs. Builds are handed out as uniquely named zip files.
- **On PSPs**: smooth, no drops; an occasional short jump.

### Test build 7: no Memory Stick hitches

- The logs showed one PSP going silent for 100-300 ms every 10-20 s while the other waited for it. Writing the debug log (once per second, from the emulation thread) and the background save thread (it ran above the emulator) can both stop the emulation for that long when the Memory Stick is slow.
- The debug log is now written by a low priority thread, and the save thread runs just below the emulator. The log notes Memory Stick writes over 30 ms and how long each background save took.
- **On PSPs**: works perfectly in Kirby (story mode and sub-games) and in Pokémon. Released as **v7**.

## v6: cable mode latency and buffer

*Link protocol version 3. Compatible with v4 and v5.*

- **Cable mode now gives the PSP network stack CPU time every frame**, as wireless mode already did (a 100 µs yield). In logs from a working v4 cable session, round-trip times in cable mode were about 4 times higher than in wireless mode (median about 220 ms vs 53 ms, peaks of 1.5 s) whenever the emulator had no idle time. The network helper threads were being starved.
- **The Pokémon cable receive queue is twice as deep**: 256 blocks (about 4 s) instead of 128. In the same session, a WiFi stall delivered a burst that overflowed the old queue, and 4 blocks were dropped. They happened to be room movement keys (`CAFE` commands), but a dropped block can desync the players' positions or corrupt data. In the simulator with 2.8 s outages, v5 lost data 11 times and v6 none.

## v5: background saving during link sessions

- While a link session is open, the save is written to the Memory Stick by a **background thread** from a snapshot, instead of freezing the emulator for one to several seconds.
- Why: after a wireless battle, both games saved. One PSP finished and left the room, while the other was frozen writing the Memory Stick, fell behind, and was taken out of the room by the game. The same freeze was visible in cable logs (more than 1 s of silence on both PSPs right after saving).
- Synchronous saves (exit, suspend, loading another game) wait for any background write to finish first.

## v4: Wireless Adapter flow control: Union Room works

*Link protocol version 3. Incompatible with older builds.*

- **Flow control between the emulated adapters.** The guest's game receives at most one data packet per frame (burst of 2). The guest reports how many packets its game has consumed. The host answers "no ACK" to its game when the guest falls more than 12 packets behind, so librfu re-sends later. That's a situation the game already handles.
- **No network re-send for `RTX_WAIT`**: the transport is already reliable, so duplicates would only fill the guest's queue.
- Wireless mode sends about half as much WiFi traffic as v3.
- Why: in v3, the session broke in the trade room right after both players were ready. Pokémon's wireless library keeps a 20-slot receive queue on the child console. After a WiFi hiccup, up to 22 packets arrived at once, the game raised a link error and reset the adapter.
- **Result on real PSPs:** wireless trades, Union Room chat and a wireless battle worked (FireRed). A cable trade session (English FireRed) also worked.

## v3: Wireless Adapter groundwork

- The PSP network threads run at a higher priority than the emulator, and in wireless mode the emulator yields briefly every frame. When the game spins waiting for the adapter, the network had no CPU time, so packets arrived in bursts.
- Wireless packet queues 4 times larger.
- A lighter debug log: buffered writes, a rate limit, collapsed repeated lines.
- Result: the Union Room was reached and the trade room entered, but the session broke when both players were ready (fixed in v4).

## v2: new transport: the cable works

*Link protocol version 2.*

- New reliable channel: several messages packed per datagram (records), selective acknowledgements, adaptive retransmission timeout with Karn's rule and exponential back-off.
- Result: Pokémon cable battles worked on real PSPs.

## v1: first ad-hoc link

- First implementation: PSP ad-hoc transport (group `FROGLNK1`), HOST/GUEST pairing with mode negotiation, link port and protocol emulation ported from gpSP for libretro (Pokémon and Advance Wars cable, Wireless Adapter), the *Link cable (ad-hoc)* menu and the debug log.

Also done in the early builds: FrogGBA's timer prescaler speed hack is disabled during link sessions, because the games time their link handshakes with those timers.
