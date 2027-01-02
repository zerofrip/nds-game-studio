# Infrared

Goal: the infrared features of the Pokemon cartridges over the 3DS's own infrared port (the black window on the back).

| Target | Games | Status |
|---|---|---|
| A real DS with the game's cartridge | Pokemon Black, Black 2 | Black's Feeling Check works with a DSi (R5, see Results); friend codes, battles and trades cannot, see below |
| Pokewalker | HeartGold | planned, after R6: stage P1. No device to test with for now |

Black and Black 2 send and receive through the 3DS's infrared port. Black's Feeling Check was played to the end with a real DSi.

What the C-Gear's infrared menu and the other menus do with it (read in Black 2, seen for Black's friend codes):

| Feature | Infrared for | With a real DS |
|---|---|---|
| Feeling Check | everything | works (Black) |
| Mystery Gift by infrared, live battle registration | everything | not tried |
| Friend code, battle, trade | only finding each other; the rest goes over the DS's local wireless | **not possible**: both sides wait for ever (seen for friend codes): the runtime's local wireless speaks to melonDS only |

Without another side a search ends as with no other DS around. This file is about infrared only: local wireless with a real DS is another subject (`WIFI.md` covers the 3DS with melonDS).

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
- The two sides take turns: each one speaks once for each packet it receives, and the side that sent 0xFA begins. Nothing is ever said
  twice, so one lost packet ends the connection; the games then call again and connect anew. A side that speaks out of turn breaks
  the connection too.
- Inside the game's data comes a second header of 14 bytes: CRC-16 (CCITT, starts at 0xFFFF), type, a byte with the number of the
  last packet received (high half) and of this one (low half), the sender's id, the other side's id, a kind, a pad. Type 0xEE is a
  packet without data.
- The game looks for a packet when its own update runs, so an answer usually waits for an image (17 ms).
- The 50 us between two bytes are a loop on the system clock. Here one turn of it took 118 us: 28 ms for a packet of 118 bytes in and one out.

### The 3DS side

- `ir:u` (libctru: `ir.h`) gives raw bytes: bit rate value 3 is 115200 bit/s. It sends or receives, never both. **It is no use for the
  games' packets:** of packets longer than 64 bytes (the size of the chip's FIFO) many never end, between 1 and 17 of 20 depending
  on the length, 13 to 15 of 20 at the 82 bytes of the games' data. Up to 64 bytes none failed.
- The port is an NXP SC16IS750 (UART, infrared mode, two FIFOs of 64 bytes; public data sheet), device 13 of `i2c::IR`. That service
  has one session, held by the system's module: asking for another waits for ever. Luma3DS's system call 0xB0 (operation 0) gives a
  handle to the session there is. One register takes about 0.2 ms.
- The chip's output pin 0 turns the transceiver off: 1 between `ir:u`'s transfers, 0 during them. With both ways on, the port hears
  its own light.
- The 3DS's port can talk to this family of devices: published homebrew (pwalkerHax, PocketPKMN) exchanges data with a real
  Pokewalker, PocketPKMN on a New 3DS XL by its own account. They are GPL: nothing is copied from them.
- No report was found of a 3DS program talking to a DS cartridge's chip. The Pokewalker talks to that same chip and to the 3DS,
  so the signal should match; R4 showed that it does.
- The largest packet, 181 bytes, takes 16 ms on the air (10 bits a byte), well inside the 100 ms.
- melonDS answers only the identity; its infrared is not emulated, so it cannot be the other side of a test.

## Design

- `nds_ir` in `patches.json` (default 0): only the games that have it see any change.
- `ir.c`: the chip, called at a write to AUXSPIDATA (`io.c`). Takes the SPI bytes, keeps the newest received packet only, and hands
  whole packets to a transport. No knowledge of the games' protocol. (With a queue, calls that came while the game was busy
  stayed ahead of the packets that mattered.)
- Transport, chosen by argument:
  - `--ir-lan <a.b.c.d>[:<port>]`: packets over UDP (port 7065) to a test peer on the PC. No hardware. A datagram is a number
    (one byte), then the packet. A Wi-Fi loses some and the games do not repeat: the last packet goes out again with the same
    number at up to four looks that find nothing, and the peer answers the same number with the same answer. For this transport only.
  - none: the 3DS's port (`os_ir_*`; the other platforms have none).
- `os_ir.c`: `ir:u` powers the port and sets the speed, then a thread drives the chip itself. It looks for bytes every 2 ms; a silence of
  1.5 ms ends a packet. The port is open from the first send or receive command until 5 seconds without any.
- The receiver is off while sending: the port can hear itself.
- Answering in time: the game's two functions for one byte are replaced by ones without the wait (`gates` in `patches.json`:
  `nds_gate_ret_ir_put`, `nds_gate_ret_ir_get`, and its wait after a command is skipped). While a packet waits and the game
  has not looked yet, the next VBlank comes early (`ir_hurry`, `io.c`), at the soonest a quarter of an image after the last one; the time
  goes back into the images after it, so the game's pace stays. Only with the real port.
- `tools/ir_probe`: a 3DS program for R3 and R4, without a game.
- `--ir-log`: each packet with its time, type and length, not its contents.
- `tools/ir_peer.py`: the other side for tests: connects in either role, answers each packet, has nothing to give. Delay, loss,
  damage and silence on request; `--self-test` needs no runtime.

## Stages

| Stage | Content | Done when | Needs the user |
|---|---|---|---|
| R1 | the chip in `ir.c`, `nds_ir` for Black and Black 2 | identity answered; a search sends 0xFC; save and card reads as before | no |
| R2 | `--ir-lan` and `ir_peer.py` | the game connects with the peer as the one that searches and as the one that answers, keeps the link for 5 minutes, sends 0xF4 at the end, and reports a lost peer cleanly | no |
| R3 | `os_ir_*` | the port opens and closes 50 times; ZL, ZR and the C-stick still work afterwards (the same system module reads them); the game's speed is unchanged | once: a New 3DS, ZL, ZR and the C-stick pressed by hand |
| R4 | first contact: a small test program that only listens, then answers 0xFC with 0xFA | 0x56 is received from a searching DS, then 0xF8 | yes: a DS and a cartridge |
| R5 | the game itself against the DS, on copies of the save | the Feeling Check (done with Black, the 3DS searching); open: the DS searching, Black 2, Mystery Gift by infrared | yes |
| R6 | measurements and limits | packets lost and answer times by distance, angle, light and charger; 20 connections in a row; results in this file | yes |
| P1 | Pokewalker (HeartGold): `nds_ir` for IPKE | send a Pokemon, bring it back | a Pokewalker: not available for now |

### Results of R1 and R2

On a New 3DS in DS mode, Black 2 and Black, test saves, the peer on a PC with a cable, 1 January 2027:

| Test | Connections | Lost | Longest |
|---|---|---|---|
| Black 2 searches, 8.6 minutes | 8 | 8 | 96.6 s |
| Black 2 is called, 106 s | 4 | 3; the last one ended by the game with 0xF4 as the menu was left | 59.7 s |
| Black 2, the peer goes silent | 2 | 1, then the silence: the game calls again, and leaves the menu as usual | 15 s |
| Black searches, 3.2 minutes | 5 | 5 | 59.6 s |

- The identity is answered, the search sends 0xFC, both roles connect, and the games start from their saves as before.
- **Not met: 5 minutes without a loss.** The games connect again by themselves, mostly within 0.1 to 0.3 s. 13 of the 17 losses
  were within 0.35 s of a pause of the Wi-Fi seen by a ping running beside the test. Most of them came once a minute, at the same second of
  the minute in all four tests although the game was started anew each time, so neither the game nor `ir.c` sets that beat; whether the access
  point or the console's Wi-Fi does is not known. A pause of 0.2 s is longer than the 100 ms the game allows. Whether the
  link holds without a Wi-Fi in between is for R5 to show.
- An answer over the network takes 42 ms in the middle and 62 ms at the 95th percentile. That is why `ir_peer.py` waits 300 ms by default
  before it gives up; with the 100 ms of a real game the peer itself ended 65 connections in a test like the first one.

### Results of R3

On a New 3DS, 2 January 2027, with `tools/ir_probe`:

- Opened and closed 50 times without an error. ir:rst went on writing its samples (ZL, ZR, C-stick) beside the open port and after each closing.
  ZL, ZR and the C-stick, moved by hand while the port was open and listening, were all reported.
- Straight through the chip, 20 times each: 82 bytes left in 10 to 12 ms (7 ms on the air; the test reads what comes back meanwhile), and the
  port heard all of its own bytes right at 1, 4, 64, 65 and 82 bytes. At 128 and 181 bytes some were missed: the test was late reading
  while it also sent. The games never do both at once.
- `os_ir.c` sent 50 packets of 82 bytes and 80 calls with no error and no silence inside a packet.
- Black 2, Mystery Gift, GET VIA INFRARED: 123 calls sent through the port; the game at 57 to 61 frames per second meanwhile, as before; the
  port closed by itself when the search was over.
- Black 2 and Black, the exit keys pressed during the search, with the port open: both end as usual.

### Results of R4

On a New 3DS, 2 January 2027, `tools/ir_probe` listening and answering, a real DS searching by infrared:

- The DS was heard for 66 seconds without a pause: 220 calls (0xFC), about three a second. None of the 438 packets heard was damaged.
- The DS agreed with 0xF8 after 218 of the 220 calls. One of the other two was the very last call before the program ended. The test
  program answers a call with 0xFA and goes no further than the 0xF8.
- From the call heard to the 0xF8 heard: 29 to 52 ms, 34 ms in the middle, 38 ms at the 95th percentile.
- Not known: the DS model, the distance and the angle. Packets with the game's data were not tried. Those are for R5 and R6.

### Results of R5 so far

On a New 3DS in DS mode, 2 January 2027, Black with a copy of a test save, a DSi with a Japanese Black cartridge:

| | Friend code, before the change | Feeling Check, after it |
|---|---|---|
| Connections | 152; 148 ended right after the first data | 17; the longest 20.3 s, 626 packets |
| Packet heard to answer given, middle / 95th percentile | 40 / 47 ms (118 bytes each way) | 17 / 24 ms (50 bytes each way) |
| The end | both sides wait for the local wireless | the check ends with its result |

- The two columns are two features with packets of different lengths, so not all of the difference is the change's. For 118 bytes it was not measured
  again.
- From the 3DS's 0xF8 to its first data, before the change: 94, 96 and 103 ms in the three connections that went through, 94 to 131 ms (108 in
  the middle) in those that ended. The limit is 100 ms, so late answers are the likely reason; the two ranges overlap.
- Packets of 118 and 50 bytes from a DS came in whole: all 1327 packets heard in both tests have a length the protocol expects.
- The links of the Feeling Check still end now and then, and the games connect again by themselves.
- After the Feeling Check the exit keys once left a black screen and the console had to be restarted. The log was complete up to "exit 0", the
  port had closed seconds before, and soc:U was never opened. The cause is not proven: the same way out without a DS ended as usual. The log now has a
  line for each step of the exit, and these lines showed a fault that may be it: the exit often stopped the render thread while it
  held the GPU, and then left the graphics open. That is corrected (`os_event_wait_frame`).

R1 and R2 need no infrared device and no user; R3 needs the New 3DS only.

For R4 to R6: a DS, DS Lite, DSi or a second 3DS with an original Black, White, Black 2 or White 2 cartridge (the
infrared chip is in the cartridge, so a flash card does not do). The games ask to save before each of the
C-Gear's infrared features, on the DS too.

## Risks

| Risk | Answer |
|---|---|
| `ir:u` and the C-stick's service exclude each other | ir:rst went on writing its samples beside the open port and after it (R3); ZL, ZR and the C-stick were reported with the port open |
| the system call 0xB0 is Luma3DS's own | without it the port stays closed and the log says so; the game goes on as with no other DS around |
| the end of a packet is signalled too late or in the middle | cut by the length of the silence between bytes; none of the 438 packets of R4 was damaged, and the 1155 longer ones of R5 (50 and 118 bytes) came in whole |
| the game's update is late by several images (loading), and the DS ends the link after 100 ms | partly open. In R5 the answers themselves were slow (see Results) and are faster now; late images are not looked into. The games connect again by themselves |
| the signal is weak or disturbed | short distance; published projects advise running on battery, since a charger disturbed the receiver |
| the Pokewalker's times are stricter than a DS's | not known here: HeartGold's protocol layer above the chip has not been read yet; first step of P1 |
