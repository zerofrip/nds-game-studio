# DSi mode (plan and status)

Goal: DSi-enhanced and DSi-only games in DSi mode (TWL) in this runtime, with the 3DS features (wide picture,
upscaling). Reference game: Pokemon Black 2 (IREO), a DSi-enhanced game.

## Pokemon Black 2's header (checked)

- Unit code 0x02: NDS and DSi (enhanced).
- DSi code: arm9i (0x21C40 bytes, loaded at 0x02400000) and arm7i, at the ROM's DSi area.
- Header flags 0x03 at 0x1C: modcrypt. The first 16 KB of arm9i are encrypted (AES-CTR). The key material is
  never committed: the user supplies a ROM already decrypted by the user's tools. This is a user operation.

## Stages

| Stage | Content |
|---|---|
| D1 | the DSi code: recipe/lifter read arm9i/arm7i (from a ROM the user has decrypted) and translate them with the rest |
| D2 | DSi memory and registers: 16 MB main RAM, the DSi WRAM, SCFG (0x04004000), NDMA (0x04004100), IE2/IF2, the DSi touch screen mode |
| D3 | TwlSDK services: OS_IsRunOnTwl true, the system area (0x02FFFC00 and up), SD/NAND files on the 3DS SD card (DSiWare saves) |
| D4 | camera (3DS cam:u as the DSi camera), DSi sound rate (47.6 kHz); the DSP later |
| D5 | per game entries in `patches.json` |

## How a DSi mode build works (D1)

- The user gives the builder a ROM already decrypted (the modcrypt area in clear). Its SHA-1 is in the recipe's `twl`
  part, so the same recipe makes both builds: the original ROM gives the DS mode build, exactly as before, and the
  decrypted one gives the DSi mode build. No key material is in the repository.
- `tools/twl_recipe.py` adds the `twl` part to a recipe, from a decompilation's configuration (`ltd_autoload_0`): the
  functions of the DSi module (arm9i, at 0x02700000), its function pointers and the calls into it.
- At the start `load_twl` (`core.c`) puts the DSi header at 0x02FFE000 and arm9i at its RAM address, and sets the SCFG
  registers. The game's own start code then sees a DSi, uncompresses the module and copies its parts.
- The DSi's BIOS calls 0x24-0x28 (SHA-1) are in `nds_swi`. The game checks parts of its ROM against the header's
  HMAC-SHA-1 digests with them. The check is not bypassed: a decrypted ROM passes it.
- The `twl` part of a game in `patches.json` holds names and values for the DSi mode build only. Black 2 names
  CARDi_ReadRomWithCPU there, because the hash check reads its table through the card's registers.

## Status

- TwlSDK games run in DS mode (`nds_twl_shared`: the TwlSDK system area mirror).
- D1, Pokemon Black 2 on a New 3DS: starts in DSi mode, passes the ROM hash check, and shows the opening and the title
  screen in a loop for several minutes. Not checked yet in DSi mode: input, the field, the save, sound.
- D2-D4 open: NDMA, the DSi WRAM, IE2/IF2, the ARM7's DSi services (SNDEX, camera, NWM, FATFS), the DSP.
