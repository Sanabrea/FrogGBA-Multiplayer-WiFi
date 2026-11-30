FrogGBA + Multiplayer WiFi for Pokemon and Kirby  -  multiplayer v7
====================================================================
Link two PSPs over ad-hoc WiFi (no cable, router or internet): Pokemon
trades and battles, and Kirby & the Amazing Mirror multiplayer.
Full guide: https://github.com/Sanabrea/FrogGBA-Multiplayer-WiFi

Install
- New install: copy the PSP folder to the Memory Stick root of BOTH PSPs and
  put your gba_bios.bin in PSP/GAME/FrogGBA/ (custom firmware required).
- Updating: replace PSP/GAME/FrogGBA/EBOOT.PBP. Saves and settings are kept.
- Both PSPs must run this same build: the "Link cable (ad-hoc)" menu shows
  [MP-WiFi v7] in its status line. v7 does not connect to v6 or older.

Pokemon, Cable Club (trades and battles)
1. Both PSPs: WLAN switch ON, load the game, save in-game.
2. Menu (HOME) > "Link cable (ad-hoc)" > Mode: Auto.
3. One PSP "Connect as HOST", the other "Connect as GUEST".
4. When "Connected!" appears, go up to the Pokemon Center 2nd floor
   (if you were already there, go down and up again) and talk to the
   Cable Club attendant on both games.

Pokemon, Union Room (wireless, beta - FireRed/LeafGreen/Emerald)
- Mode: Wireless (beta) on BOTH PSPs, and connect BEFORE entering the
  Pokemon Center. Then talk to the Wireless Club attendant.

Kirby & the Amazing Mirror (story mode and sub-games, 2 players)
1. Each PSP needs its own copy of the game (same ROM on both).
2. Connect HOST and GUEST with Mode: Auto (it picks "Cable (Kirby)").
3. On BOTH PSPs choose multiplayer in the game. The game finds the other
   player; the host's player starts.
4. Don't open the FrogGBA menu while playing together (the other game
   gives up after a few seconds): leave multiplayer in the game first.
- Single-cartridge (download) play is not supported.

Tips
- Don't open the menu, pause, sleep or use fast forward during a trade,
  battle or Kirby game. Let the game finish saving before exiting.
- Problems? Set "Debug log: On" on both PSPs and send both link_log.txt.
