# DSi mode (plan and status)

Goal: DSi-enhanced and DSi-only games in DSi mode (TWL) in this runtime, with the 3DS features (wide picture,
upscaling). Reference game: Pokemon Black 2 (IREO), a DSi-enhanced game.

## Pokemon Black 2's header (checked)

- Unit code 0x02: NDS and DSi (enhanced).
- DSi code: arm9i (0x21C40 bytes, loaded at 0x02400000) and arm7i, at the ROM's DSi area.
- Header flags 0x03 at 0x1C: modcrypt. The first 16 KB of arm9i are encrypted (AES-CTR). The key material is not
  public data and is never committed: the user supplies it (a key file, or a ROM already decrypted by the user's
  tools). This is a user operation.

## Stages

| Stage | Content |
|---|---|
| D1 | the DSi code: recipe/lifter read arm9i/arm7i (decrypted with the user's key material, at build time on the PC) and translate them with the rest |
| D2 | DSi memory and registers: 16 MB main RAM, the DSi WRAM, SCFG (0x04004000), NDMA (0x04004100), IE2/IF2, the DSi touch screen mode |
| D3 | TwlSDK services: OS_IsRunOnTwl true, the system area (0x02FFFC00 and up), SD/NAND files on the 3DS SD card (DSiWare saves) |
| D4 | camera (3DS cam:u as the DSi camera), DSi sound rate (47.6 kHz); the DSP later |
| D5 | per game entries in `patches.json` |

## Status

- Today: TwlSDK games run in DS mode (`nds_twl_shared`: the TwlSDK system area mirror).
- D1 waits for the key material (user operation); D2-D3 can be written before and checked once D1 runs.
