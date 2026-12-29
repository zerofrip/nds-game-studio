# Infrared (plan and feasibility)

Goal: the infrared features of the Pokemon cartridges (HeartGold/SoulSilver: Pokewalker; Black/White and Black 2/
White 2: infrared exchanges) over the 3DS's infrared port (the transceiver used by the NFC reader accessory and the
Circle Pad Pro; present on every 3DS model).

## How the games use it (found in the translated code)

The cartridge has an infrared chip between the card SPI bus and the save memory. The game drives it itself through
the card SPI registers (AUXSPICNT 0x040001A0, AUXSPIDATA 0x040001A2), not through the SDK's CARD functions:

- Pokemon Black 2 (IREO): overlay 31. Receive: AUXSPICNT = 0xA042, command, then up to 0xB5 bytes, each XORed with
  0xAA (the encoding the Pokewalker uses).
- Pokemon HeartGold (IPKE): the same library in the main program (around 0x020DDD44-0x020DE0C8).

Chip commands (the 0x00 prefix passes a command on to the save memory): 0x00 save memory, 0x01 receive, 0x02 send,
0x08 chip identity.

## Plan

| Stage | Content |
|---|---|
| I0 | probe on the console: the 3DS infrared service (ir:u: bit rate 115200, send/receive) against a real Pokewalker or a DS with an infrared cartridge; find whether the physical layer and the framing match |
| I1 | card SPI emulation in `io.c` (writes and reads of 0x1A0/0x1A2): 0x00 to the save file, 0x01/0x02 to the infrared queue, 0x08 the chip's identity |
| I2 | a receive thread and queue over ir:u; the latency measured against the games' waits (the Pokewalker answers within milliseconds) |
| I3 | per game checks: Pokewalker (HeartGold), exchanges between two consoles (Black 2) |

## Feasibility

- Software side: feasible. The games' accesses are plain register accesses that `io.c` can see; the save memory
  part already exists (`arm7.c`).
- Hardware side: not known without a test. The 3DS port and the DS chip both use infrared at 115200 bit/s, but
  whether ir:u's framing reaches a Pokewalker or a DS unchanged needs I0, with a device on the other side: user
  operation. Two consoles running this runtime only need each other.
- Status: investigation only (owner's decision); I0-I3 come last, when a device is available.
