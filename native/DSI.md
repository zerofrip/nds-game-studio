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
- The system area the ARM9 shares with the ARM7 is at 0x02FFF000 only (`nds_sys`, `nitro.h`). 0x027FF000, its address in DS
  mode, is in the middle of the game's 16 MB heap: nothing may write there.
- `twl_settings` (`core.c`) puts what the DSi's system leaves in the shared memory: the system settings (wireless on, EULA
  agreed to, language and owner of the DS settings), the hardware information, a copy of SCFG_EXT. Without them the
  online menus say that the wireless is turned off (error 50699).
- The NVRAM (`arm7.c`) has version 0x20 in DSi mode: the game then looks for the DSi's three connections beside the DS's,
  finds them empty and writes them back as not set up.
- The wireless: in DSi mode the game's connection library (WCM) drives the DSi's wireless library, NWM, instead of WM. Its
  18 functions are `wfc_nwm_*` in `wfc.c`, over the same virtual access point as the DS mode (`WIFI.md`).
- The sound extension (SNDEX, `arm7.c`): each command of the ARM9 gets an answer saying it was done; nothing is changed.
  Without it Black's Mic Test waits for ever on a black screen.
- On the 3DS a DSi mode build reserves only what a DSi's memory map has (16 MB of main RAM, the WRAMs) instead of the
  whole 0x02000000-0x04000000: online, the heap ran out.

## Status

- TwlSDK games run in DS mode (`nds_twl_shared`: the TwlSDK system area mirror).
- D1, Pokemon Black 2 on a New 3DS: starts in DSi mode, passes the ROM hash check, and shows the opening and the title
  screen in a loop for several minutes. Buttons, touch, the menus, the field (58 to 60 fps), saving and loading the save
  again work; a wild battle, saving in the game and CONTINUE work.
- Pokemon Black 2 online in DSi mode, over Wiimmfi: login, gift list, a second connection after leaving, the gift, the
  Wonder Card and the restart to the title work (New 3DS, a copy of the save).
- Pokemon Black (IRBO) in DSi mode on a New 3DS: the opening, a new game, the first battles, the menus, saving and loading
  again, the Mic Test screen, and the Mystery Gift over Wiimmfi to the Wonder Card and the restart (test save). The field
  runs at 56 to 62 fps.
- Sound of Black and Black 2 in DSi mode: the opening and the title music, recorded on the console, match DS mode and
  melonDS (level within 1.5 dB; scene changes not compared); checked by measuring, not by ear.
- D2-D4 open: NDMA, the DSi WRAM's bank registers, IE2/IF2, the ARM7's DSi services (camera, FATFS, the rest of SNDEX), the DSP. WPA
  connections are accepted but nothing is encrypted: the 3DS's own Wi-Fi carries the traffic.
