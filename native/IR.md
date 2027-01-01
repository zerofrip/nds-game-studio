# Infrared (plan)

Goal: the infrared features of the Pokemon cartridges over the 3DS's own infrared port (the black window on the back).

| Target | Games | Status |
|---|---|---|
| A real DS with the game's cartridge | Pokemon Black, Black 2 | planned: stages R1-R6 below |
| Pokewalker | HeartGold | planned, after R6: stage P1. No device to test with for now |

Nothing of this is implemented yet. Seen on a New 3DS with Black 2 (DS mode): Mystery Gift, GET VIA INFRARED, searches and
ends with "There were no gifts to be found..."; the other infrared menus were not tried. This plan is about infrared only: local wireless
with a real DS is another subject (`WIFI.md` covers the 3DS with melonDS).

## What is known

### The chip in the cartridge

Read in the translated code of Black 2 (overlay 31, overlay 338 for the identity), Black (overlay 15) and HeartGold (main
program, 0x020DDD44-0x020DE248). The chip sits between the card's SPI bus and the save memory, and the ARM9 drives it itself
through AUXSPICNT (0x040001A0) and AUXSPIDATA (0x040001A2):

| Command | Then | Meaning |
|---|---|---|
| 0x00 | save memory command | passed on to the save memory. Not needed here: the runtime answers the save at the ARM7's side |
| 0x01 | length, then that many bytes | the last packet received; length 0: none. More than 0xB5 is taken as none |
| 0x02 | the bytes | send a packet |
| 0x08 | one byte | identity: 0xAA. Black 2 asks twice and looks at the second answer |

AUXSPICNT is 0xA042 while bytes follow and 0xA002 for the last one, which ends the command. The games leave 50 us between two
bytes and 60 us after the command (Black and Black 2; HeartGold has the same two constants).

### The link between two games

Read in Black 2; Black has the same constants. Every byte is XORed with 0xAA, in both directions. A packet is a header of 4 bytes
(type, parameter, 16-bit checksum) and the data. The receiving side takes at most 181 bytes (0xB5) for the whole packet, header
included; the sending side's own check would let 183 pass (165 bytes of the game's data, 14 of a second header, 4 of this one),
so the largest packets really used must be 181 or less.

| Type | Meaning |
|---|---|
| 0xFC (one byte alone, 0x56 on the air) | "somebody there?", repeated while the game searches |
| 0xFA | answer to it: asks for the connection |
| 0xF8 | answer to 0xFA, when the parameter is the game's own number (3 in Black 2): connected. Its sender is the one that searched |
| 0xF4 | sent when the game ends the connection itself |
| below 0xF0 | the game's data |

- A connection with no valid packet for 100 ms is ended. That is the time budget of the whole path, in both directions.
- The game looks for a packet when its own update runs, so an answer usually waits for an image (17 ms).

### The 3DS side

- `ir:u` (libctru: `ir.h`) gives raw bytes: bit rate value 3 is 115200 bit/s. With its variable length flag a receive goes on for
  ever into a ring buffer, and its event is signalled each time the signal stops: that is where a packet ends. This is from
  the documentation on 3dbrew, not tried yet.
- The 3DS's port can talk to this family of devices: published homebrew (pwalkerHax, PocketPKMN) exchanges data with a real
  Pokewalker, PocketPKMN on a New 3DS XL by its own account. They are GPL: nothing is copied from them.
- No report was found of a 3DS program talking to a DS cartridge's chip. The Pokewalker talks to that same chip and to the 3DS,
  so the signal should match; R4 tests it before the rest is built on it.
- The largest packet, 181 bytes, takes 16 ms on the air (10 bits a byte), well inside the 100 ms.
- melonDS answers only the identity; its infrared is not emulated, so it cannot be the other side of a test.

## Design

- `nds_ir` in `patches.json` (default 0): only the games that have it see any change.
- `ir.c`: the chip, seen from `nds_io_read` and `nds_io_write` (`io.c`). Takes the SPI bytes, keeps whole received packets in a
  short queue, and hands whole packets to a transport. No knowledge of the games' protocol.
- Transport, chosen by argument:
  - `--ir-lan <a.b.c.d>[:<port>]`: packets over UDP to a test peer on the PC. No hardware.
  - none: the 3DS's port (`os_ir_*` in `os_3ds.c`; the other platforms have none).
- The port is open only while the game uses it: from the first send or receive command until some seconds without any.
- A thread of its own receives. The receiver is off, or its bytes are dropped, while sending: the port can hear itself.
- `--ir-log`: each packet with its time, type and length. Logs hold save data of both players, so they stay local.
- `tools/ir_peer.py`: the other side for tests (the table above, then recorded or made-up data), with delay, loss and damage on
  request.

## Stages

| Stage | Content | Done when | Needs the user |
|---|---|---|---|
| R1 | the chip in `ir.c`, `nds_ir` for Black and Black 2 | identity answered; a search sends 0xFC; save and card reads as before | no |
| R2 | `--ir-lan` and `ir_peer.py` | the game connects with the peer as the one that searches and as the one that answers, keeps the link for 5 minutes, sends 0xF4 at the end, and reports a lost peer cleanly | no |
| R3 | `os_ir_*` over `ir:u` | the port opens and closes 50 times; ZL, ZR and the C-stick still work afterwards (the same system module reads them); the game's speed is unchanged | once: a New 3DS, ZL, ZR and the C-stick pressed by hand |
| R4 | first contact: a small test program that only listens, then answers 0xFC with 0xFA | 0x56 is received from a searching DS, then 0xF8 | yes: a DS and a cartridge |
| R5 | the game itself against the DS, on copies of the save | each side once as the one that searches; then, one by one: friend code exchange, trade, battle, and Black 2's Mystery Gift by infrared | yes |
| R6 | measurements and limits | packets lost and answer times by distance, angle, light and charger; 20 connections in a row; results in this file | yes |
| P1 | Pokewalker (HeartGold): `nds_ir` for IPKE | send a Pokemon, bring it back | a Pokewalker: not available for now |

R1 and R2 need no infrared device and no user; R3 needs the New 3DS only. R4 decides: if the DS is not heard there, R5 and R6 stop and the result is written here.

For R4 to R6: a DS, DS Lite, DSi or a second 3DS with an original Black, White, Black 2 or White 2 cartridge (the
infrared chip is in the cartridge, so a flash card does not do). A trade changes the save on the real cartridge: only with
a save its owner can spare, and battle and friend codes first.

## Risks

| Risk | Answer |
|---|---|
| `ir:u` and the C-stick's service exclude each other | R3 finds out; close one while the other is open. A second way to the port is the service `i2c::IR` (from 3dbrew's list of services; pwalkerHax uses it; not tried here) |
| the end of a packet is signalled too late or in the middle | cut by the length of the silence between bytes, measured in R4 |
| the game's update is late by several images (loading), and the DS ends the link after 100 ms | found in R2 with the peer's delay; the queue keeps packets, but the game must answer in time itself |
| the signal is weak or disturbed | short distance; published projects advise running on battery, since a charger disturbed the receiver |
| the Pokewalker's times are stricter than a DS's | not known here: HeartGold's protocol layer above the chip has not been read yet; first step of P1 |
