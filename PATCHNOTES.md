# Notes de version (patch notes)

Chaque ajout ou changement s'écrit ici, dans la section « Pas encore publié », au moment où il est fait
(règle de `CLAUDE.md`). À la publication d'une version, la section prend son numéro et sa date.

## Pas encore publié

### Changements

- Runtime, 3DS port (work in progress, `3ds` branch): the runtime builds for the Nintendo 3DS with devkitARM
  (`os_3ds.c`, a 32-bit ARM context switch, a smaller memory profile under `__3DS__`). Super Mario 64 DS reaches its
  title screen on a New 3DS. On the 3DS the 3D is drawn by the GPU (PICA200 through citro3d, `gx3d_pica.c`; `--gpu 0`
  draws it in software, `--gpu-check N` compares both). On every platform the 2D lines are drawn in bands over the
  helper threads, with the backgrounds of a pixel sorted once per line and the text backgrounds read a tile at a time:
  the pixels are the same as before (compared on random screens). The helper threads take the lines and the rows of
  the composition by pieces of 8, so a slower core does less of them. The VBlank snapshot copies only the VRAM pages
  that a bank occupies (the others are zeros). `--profile N` logs the time of each drawing stage and the game's frame
  rate.
  On the 3DS the keys and the stylus of the console reach the game (the input thread runs one priority above the
  game, which the kernel does not time-slice against), the exit key combination returns to the Homebrew Launcher
  while the game is busy, and a watchdog logs where the game thread is when its frames stop for 3 seconds.
- Super Mario 64 DS (ASMP): the sound commands use the numbering of the launch SDK (`nds_snd_launch_ids`: from 21 up,
  4 apart from today's numbers). Before, its SHARED_WORK command was not recognised, the replies to its command lists
  never came and the game stopped for good once 8 lists were waiting, at the title screen. The PC build likely had
  the same stop (it had only been run without input).
- Super Mario 64 DS (ASMP): a new game no longer stops after the file select. The game's interrupt handler re-enables
  interrupts and, still inside it, waits for the previous 3D command DMA to end (0x0205a358, a flag cleared by the DMA
  interrupt). The runtime did not nest interrupts, so the flag never cleared. A hook at 0x0205a358 and the value
  `nds_irq_nest` (the flag's address) deliver the waiting interrupts there, until the flag is 0. Checked on a New 3DS:
  the opening plays and Yoshi can be moved.
- Super Mario 64 DS (ASMP), 3DS: the GPU puts the two screens together (`nds_gpu_compose`, off for the other games).
  Before, the 3D picture was read back from the GPU, mixed with the 2D by the CPU and copied to the screens by the
  CPU. Now each 2D line goes to a GPU texture as it is drawn, and the GPU draws each screen from it and from the 3D
  target in up to four passes (the 2D behind the 3D, the 3D, the 2D over it, MASTER_BRIGHT), straight into the
  framebuffers (`gx3d_pica.c` `pica_present`). Lines without windows, second blend targets or a brightness change
  are painted layer by layer from the back instead of searching each pixel's two top layers (no pixel differed from
  the search on 852 464 checked lines). New 3DS, Yoshi in front of the castle: 146 to 166 frames shown in 5 seconds,
  95 to 104 before. With `--profile`, "flip" is now the GPU composition and "2D lines" include the texture writes.
- Runtime, 3DS: games bigger than Super Mario 64 DS fit. The runtime's large drawing buffers (about 18 MB) are
  allocated on the heap instead of sitting in the program image, which must end below the DS memory at 0x01FF0000
  (`BIG` in `nitro.h`; unchanged on the PC). A ROM above 32 MB is read from the SD card when the game asks for it
  instead of being loaded whole (`nds_rom_read`; Pokemon Black 2's ROM is 512 MB); smaller ROMs load as before. The
  application heap is capped at libctru's 96 MB heap area: the installed libctru asked for more once the image got
  small and stopped at start. Pokemon Black 2 (IREO) now plays its opening on a New 3DS. The ROM is read with
  `FSFILE_Read` through a 512 KB block cache: through stdio each of the title music's small reads took about 13 ms,
  its stream thread took nearly all the game's time and the title's fade-in never ran. The title (logo, PRESS START)
  now shows.
- Pokemon HeartGold (IPKE), 3DS: the 2D is composed by the GPU (`nds_gpu_compose`, as for Super Mario 64 DS).
  Opening to the first menu: 137 to 287 frames shown in 5 seconds, 139 to 151 before; the screens look the same.
- Pokemon Black 2 (IREO): the title's bottom screen (3D Kyurem) is a motion blur made with the display capture
  (the engine's image blended with the previous capture, 12/16 and 4/16, into the bank the screen shows).
  `nds_capture_blend` (IREO only, with `nds_capture_3d`) draws it on the PC-resolution image: the new image times
  EVA plus the previous one times EVB. A capture asked on a frame the runtime does not draw goes to the next drawn
  one (the game asks every few frames, about every other frame is drawn). Before, the bank's raw content showed.
- Pokemon Black 2 (IREO): the clock is read. Its RTC functions (TwlSDK, Thumb) were translated as they are and asked
  the ARM7 through PXI, which the runtime only acknowledges: the game read 0/0/2000 00:00 (always night). They are
  now named in `names` (`RTC_Init`, `RTC_GetDate`, `RTC_GetTime`, `RTC_GetDateTime`, `RTC_GetDateTimeAsync`), so the
  runtime's versions answer with the host's local time, as for the other games. The save screen shows the date and
  time of the 3DS.
- 3DS: the save file (`--save`) is written once the game has not written its save for a second, and at exit,
  instead of at every write: writing the whole 1 MB file to the SD card takes a good part of a second, and Pokemon
  Black 2 writes its save a page at a time (on NEW GAME it ran at 2 frames per second for minutes). The PC writes at
  once, as before. Checked with Pokemon Black 2: saved in game, the game left and started again, CONTINUE goes on
  from the save.
- Pokemon Black 2 (IREO), 3DS: the 2D is composed by the GPU (`nds_gpu_compose`) on the frames without a display
  capture. `nds_compose_switch` (IREO only) chooses per frame: a frame with the capture on (DISPCAPCNT bit 31) or
  with engine A showing a VRAM bank goes through the CPU composition, which keeps the captures (`nds_capture_3d`,
  `nds_capture_blend`: the title's motion blur); the game uses the capture only on the title. Town: 170 frames shown
  in 5 seconds instead of 116; opening 300.
- Pokemon Black 2 (IREO), 3DS: with `nds_compose_switch`, a GPU-composed frame leaves the 3D picture on the GPU (no
  read-back), and the 3D renderer returned its last read-back picture when the game had sent no new list. The first
  CPU-composed frame after GPU-composed ones could thus show an older 3D picture. That frame now draws the current list
  again and reads it back (one more 3D drawing per switch, none on the other frames).
- Pokemon Black 2 (IREO), 3DS: the field's edge marking (the dark outlines of the characters and of the paths) is drawn
  by the GPU path. `nds_gpu_edge` (IREO; IPKE since) writes each polygon's ID to the stencil buffer while the 3D is drawn;
  afterwards the CPU applies the software renderer's rule (a pixel next to a farther pixel of another polygon ID takes
  the edge colour of its ID, its alpha stays) to the tiled depth/stencil buffer and writes the edge colours into the
  3D picture, before the read-back or the GPU composition. It needs 24 KB of heap: the game's heap is nearly full,
  and a first try with 300 KB made a thread stack fail. Each copy waits for citro3d's queue, because
  `C3D_SyncTextureCopy` can return on the completion event of an earlier transfer (an unfinished copy gave a band of
  false outlines). The outlines match the software renderer's; 235 frames shown in 5 seconds on the field.
- 3DS: the 3D read-back of the CPU-composed frames (all games) waits for its transfer to end. Like the edge marking's
  copies, `C3D_SyncDisplayTransfer` could return on the completion event of an earlier transfer (the screens of the
  last frame) while the copy still ran, so part of the picture could come from the previous read-back. A 16-byte copy
  after it waits for citro3d's queue. Checked on the console with Pokemon Black 2, HeartGold and Super Mario 64 DS.
- Translation (arm2c), all games: a long-branch veneer (`ldr pc, [pc, #-4]` and its target word) called address 0.
  The generated C read the target into `_t` and passed `_t` to `CALLF`, which declares its own `_t`: the call used the
  macro's uninitialised variable (gcc gave 0). Renamed; new case `t_veneer` in `arm2c_test.py`. Of the games built
  on the 3DS only Pokemon Black 2 has such veneers (71); Super Mario 64 DS and HeartGold translate as before.
- Pokemon Black 2 (IREO): the first battle starts. The battle's overlay 169 (field effect handlers) is loaded by the
  game into VRAM bank H (LCDC, 0x06898020) and was missing from the recipe, made from an older state of the decomp:
  it is added from the current one (the rest of the recipe is unchanged). With the larger program, the 3DS heap had
  no room left for a fourth 1 MB thread stack: `nds_thread_stack` (KB, IREO only: 256) sets the size of the game's
  thread stacks; measured on the console, its threads use at most 2 KB. Checked on the console: Hugh's battle,
  send-out, commands and a turn; about 138 frames shown in 5 seconds.
- Pokemon Black 2 (IREO): the battle background no longer has a black wedge in front. The ground plane reaches behind
  the camera (a vertex with w < 0), and the default front/back test, which corrects the sign for such a polygon,
  dropped it as a back face. IREO now uses the DS's own test (`nds_cull_det`, already used by Super Mario 64 DS).
  Checked on the console: the battle ground is whole and the field is unchanged.
- Pokemon Black 2 (IREO), 3DS: battles are drawn faster (about 150 frames shown in 5 seconds instead of 138). The
  battle screen blends one layer over the others, which sent every pixel of the top screen through the
  search for its two top layers. Without a window, every layer shows everywhere, so `nds_blend_paint` (IREO only)
  paints the two top layers layer by layer instead; checked on the console against the search: the same layers for
  84 million pixels.
- Pokemon Black 2 (IREO), 3DS: both screens' 2D lines are drawn at the same time. With the GPU composition, the
  render thread (core 2) drew engine A and then engine B while the helper thread (core 1) waited.
  `nds_engine_split` (IREO; IPKE since) gives engine B to the helper thread when both engines draw lines (display mode 1);
  any other frame is drawn as before. Checked on the console: about 193 frames shown in 5 seconds in battle
  (150 before) and about 228 on the field (207 before), both screens drawn as before.
- Pokemon Black 2 (IREO), 3DS: with `nds_engine_split`, both screens' 2D lines are now drawn before the 3D. The 3D
  stage waited about 4 ms for the GPU to end the last frame; the lines of engine A fill that time. Checked on the
  console: about 208 frames shown in 5 seconds in battle (193 before) and about 235 on the field (228 before).
- Pokemon Black 2 (IREO): the clouds reflected on the water no longer race. With the texture matrix applied to the
  texture coordinates (TEXCOORD, mode 1), the runtime added the matrix's translation 16 times; the DS adds it once
  ((S T 1/16 1/16) with S, T in 1/16 texel, as NooDS and melonDS do), so a scrolling texture moved 16 times too fast.
  `nds_texmtx_trans` (IREO; IPKE since) adds it once; the other games are unchanged.
- Pokemon Black 2 (IREO): the black Kyurem on the title screen is in the middle of the screen again, as on the console
  (it was turned and stood on the right). Two translation errors in the game's float routines, which the title camera
  uses: `_fsub` started in the code of `__fadd_start` placed above it, so every float subtraction gave a wrong value
  (game key `entry_first`: a function whose body goes on below its entry starts with a jump to its entry); and the
  float compares (`_fls`, `_fgr`...) return their result in the flags with `msr cpsr_f`, which the disassembler
  writes `apsr_nzcvq` and the translator took for a write of the mode bits, so the flags were lost and `y < 0` was
  never true (game key `msr_apsr`). Both keys are set for IREO only; Super Mario 64 DS and HeartGold have the same
  code and keep the old translation until they are tested.
- Translator test on a real game: `native/tests/lift_diff.py --recipe ... --rom ...` runs each function of the main
  module on random arguments twice, as the original ARM code under Unicorn and as the lifted C, from the same memory,
  and lists the functions whose result, flags or written memory differ (needs `pip install unicorn`; its output comes
  from the rom and stays out of the repository). On Pokemon Black 2 it found the error below.
- Pokemon Black 2 (IREO): a routine without a name that the translator finds through a call was translated in its
  caller's instruction set. Reached from Thumb code by `blx`, the ARM body of the 64-bit division (`_ll_sdiv`,
  `_ull_mod`) was read as Thumb in overlays 12, 182, 186, 204 and 268, and three SDK routines near the microphone
  and cartridge code were read in the wrong set the other way round. Game key `sub_modes` (IREO only): the routine takes the instruction set its call
  gives.
- Translator test: `lift_diff.py` also tests the overlays (`--overlays all`), each with only its own code in memory,
  lifted as the real build does it; a call is skipped only when it really reaches a function the runtime replaces,
  so the callers of such functions are tested too. Pokemon Black 2: about 11,000 functions run.
- Pokemon Black 2 (IREO): copies and moves of 8 bytes or less (`MI_CpuCopy`, `MI_CpuMove` of its SDK) jump into a list
  of 8-byte instruction pairs (`add pc, pc, r3, lsl #3`); the translator took every entry for 4 bytes, so these copies
  wrote one byte too many or began with a wrong byte. Game key `jump_shift` (IREO only; Super Mario 64 DS and
  HeartGold have no such jump).
- Translator test without a rom: `native/tests/insn_fuzz.py --out DIR` lifts thousands of random single ARM and
  Thumb instructions and runs each one, with random registers and flags, both as lifted C and under Unicorn, then
  lists the instructions whose registers, flags or memory differ (`--off KEY` leaves a game key off). Instructions
  whose result ARMv5 leaves unpredictable, or that Unicorn runs as a later ARM, are left out.
- Pokemon Black 2 (IREO): three instruction forms the fuzz test found were translated wrongly. An immediate written
  with its own rotation (`ands r5, r10, #imm, #rot`) lost its rotation and its register, so the
  static data of overlay 165 and five functions of overlay 337 computed `r5 & r10` instead; an `rrx` operand of an
  instruction that does not set the flags changed the carry; `ldrt`/`strt` were not translated. Game key
  `insn_exact` (IREO only). The translator also no longer stops on a post-indexed load or store with an `rrx`
  offset.
- Translator test: `insn_fuzz.py --oracle interp --oracle-core DIR` checks the lifted instructions against the
  ARMv5TE reference interpreter of arm-recomp-core (https://github.com/mstan/arm-recomp-core, MIT; given as a
  path, nothing of it is copied) instead of Unicorn. It also tests misaligned word loads and stores, which Unicorn
  runs as a later ARM, so about 11% more cases are compared. Both references now leave out the forms ARMv5 leaves
  unpredictable (pc in a register shift, a multiply, `swp` or as an index register; `ldm`/`stm` writeback with the
  base in the list).
- Pokemon Black 2 (IREO), game key `insn_exact`: the saturation flag Q is kept (set by `qadd`, `qsub`, `qdadd`,
  `qdsub` and by an overflowing `smla`/`smlaw`, read by `mrs`, written by `msr`; it was always 0), and an ARM
  `ldr rX, [pc, #n]` that reads a misaligned word gets the aligned word rotated, as the ARM9 does. An `ldm`/`stm`
  with writeback on a misaligned base keeps the low bits of the base (it wrote back the aligned address).
- Translator test on a real game: `lift_diff.py --state <NooDS save state>` runs the functions on the memory the game
  had when the state was saved, with real pointers of that memory as arguments, and retries with real pointers a
  function whose calls all faulted. Pokemon Black 2 main module: 5,199 functions run instead of 3,348 on random
  memory (18,237 calls compared instead of 11,529); with the overlays about 19,600 functions instead of 10,982, with no
  new difference. The report now lists why calls were skipped. The VRAM banks and the shared WRAM are mapped where
  the game's VRAMCNT and WRAMCNT put them for the ARM9.
- Translator test: `lift_diff.py` shows the first differing word of a memory difference, and a return address the
  game stores in memory (`lr_stored`: a real address under Unicorn, a marker in the lifted code) is listed but not
  counted as an error.
- Pokemon HeartGold (IPKE): a new game now reaches the field (the player's room, the house, New Bark Town) on the
  3DS; it stopped right after the name was chosen ("instruction non traduite"). The recipe lacked nine functions at
  the end of overlay 2, which the project's dsd stored as data (the build from the project already added them with
  `ov_missing_calls`, the recipe did not have them); a call into one became a routine of the calling overlay at an
  address outside it. They are now in the recipe. New game key `switch_more_bounds` (HeartGold only): two more ways
  mwcc bounds a Thumb switch (the upper bound a copy of the lower one minus a constant, or both bounds from the
  literal pool) are translated; two such switches were left untranslated (one in overlay 2, one in overlay 70).
  Translator tests: `t_swcb`, `t_swlit`.
- Pokemon HeartGold (IPKE), 3DS: the field uses the partial texture update of Pokemon Black 2 (`nds_tex_partial`,
  now set for IPKE too). New Bark Town while walking: 148-150 frames shown in 5 seconds instead of 110-117 (3D about
  7 ms a frame); in the house 210 (3D 5.4 ms a frame instead of 9-10). Screens checked on the console
  (room, house, town): unchanged.
- Pokemon HeartGold (IPKE), 3DS: both screens' 2D lines are drawn at the same time (`nds_engine_split`, as for
  Pokemon Black 2, now set for IPKE too). New Bark Town: 188-191 frames shown in 5 seconds while walking (148-150
  before) and about 290 standing (about 210 before). Screens checked on the console (room, house, town): unchanged.
- Pokemon HeartGold (IPKE): the scrolling textures of the field (water waves and others) no longer move 16 times too
  fast. The same texture matrix fix as Pokemon Black 2 (`nds_texmtx_trans`, now set for IPKE too): the matrix's
  translation is added once, as on the DS. Checked on the console: the field (room, house, New Bark Town) shows as
  before.
- Pokemon HeartGold (IPKE), 3DS: the bottom screen is drawn faster while the game greys out its menu (events,
  dialogue). The game then sets second blend targets but no first target, so only its semi-transparent objects can
  blend; that kept every pixel of the screen in the search for its two top layers (24 ms a frame instead of 12).
  `nds_semi_paint` (IPKE only) paints the layers as usual and blends a semi-transparent object pixel with the layer
  painted under it when that layer is a second target. Checked on the console against the search: 841,344 lines,
  no differing pixel. New Bark Town's first event: about 290 frames shown in 5 seconds instead of about 192.
- Pokemon HeartGold (IPKE), 3DS: the outlines of the 3D field (furniture, houses, the windmill) are drawn. The game
  turns on edge marking, which the GPU path left out; `nds_gpu_edge` (as for Pokemon Black 2, now set for IPKE too)
  applies the DS rule after the 3D is drawn. Checked on the console (room, house, New Bark Town). It costs about 4 ms
  a frame: New Bark Town shows about 235 frames in 5 seconds instead of about 290.
- Pokemon HeartGold (IPKE), 3DS: the outlines cost less. With `nds_gpu_edge` 2 (new value, IPKE only; Pokemon Black 2
  keeps 1) the CPU still finds the edge pixels, but writes them into a texture in normal memory that the GPU draws over
  the 3D picture; the colour buffer is no longer copied out and back. Checked on the console against the old way:
  4,200 frames, no differing pixel. New Bark Town: about 255 frames shown in 5 seconds instead of about 235.
  Then the depth buffer is untiled by the GPU before the test, which reads it in order and skips a pixel whose four
  neighbours share its polygon ID: checked on the console against the tiled test (4,440 frames, no differing mark);
  New Bark Town about 265 frames in 5 seconds.
- Pokemon HeartGold (IPKE), 3DS: the 2D backgrounds are read faster. With `nds_bg_fast` (new value, IPKE only) a
  text background reads the 8 pixels of a tile row in one load and fills an empty row at once. Checked on the console
  against the old reading: 15,149,588 background lines, none different. New Bark Town: about 280 frames shown in
  5 seconds instead of about 265 (top screen backgrounds 2.4 ms a frame instead of 4.6).
- Pokemon HeartGold (IPKE), 3DS: a background line that is empty is no longer painted. With `nds_paint_skip` (new
  value, IPKE only) `bg_text` notes when every tile row of a line was empty, and the painting of the line passes over
  that background. Checked on the console: 9,905,471 lines passed over, every one of them really empty. New Bark Town:
  painting the top screen's lines takes about 0.7 ms a frame instead of about 2.0.
- Pokemon HeartGold (IPKE), 3DS: the picture of engine B (usually the bottom screen) goes to the GPU in 16-bit colour (RGBA 5551). With
  `nds_layer16` (new value, IPKE only) engine B, which never shows 3D, writes half the bytes and converts each
  colour with a few shifts instead of tables. The DS colours have 5 bits per channel, so no colour is lost; the
  GPU widens them to 8 bits itself, at most 1 in 255 away from the old table. New Bark Town: the 2D of engine B
  takes about 10.5 ms a frame instead of 11.8 (on the slower core), 287-291 frames shown in 5 seconds.
- Pokemon HeartGold (IPKE), 3DS: the sprites are drawn faster. With `nds_obj_fast` (new value, IPKE only) a sprite
  that is not rotated and not a bitmap reads a tile row in one load and skips an empty row at once. Checked on the
  console against the old drawing: 20,900,000 lines (2,589,141 with sprites), none different. New Bark Town:
  engine B about 3.3 ms a frame instead of 3.9.
- Pokemon HeartGold (IPKE), Pokemon Black 2 (IREO), Super Mario 64 DS (ASMP), 3DS and PC: the music no longer sounds
  doubled, as if it had an echo, and sound effects no longer sound wrong. Every volume difference was played at a
  tenth of its size (one step of the volume table was 0.01 dB instead of 0.1 dB): the quiet echo tracks the songs
  carry (New Bark Town: the melody again, 12 ticks later, 18 dB lower) were almost as loud as the melody, notes faded
  ten times too slowly after their end, and quiet sounds came out loud. With `nds_snd_db` (new value, these three games
  only) the volumes follow the console, and the mix is brought to the console's level. Checked against an emulator
  running the real sound driver: the New Bark Town music now matches it (correlation 0.97 instead of 0.79, same level
  and peaks).
- Same three games: the music no longer takes the channels of the sound effects. A song reserves its tracks when it
  is prepared, and the game then tells each track which channels it may use; the runtime only made the tracks when
  they started, so they could use every channel. With `nds_snd_alloc` (new value, these three games only) the tracks
  are reserved as on the console.
- Same three games: the sequencer's timing now follows the console. A track waited one tick too many after every
  rest and note, so the music ran slightly slow; with `nds_snd_tick` (new value, these three games only) it goes on in
  the tick its wait ends, and a note's length counts from the next tick.
- Same three games: notes are at the right pitch. A pitch bend went twice as far as it should, the vibrato was twice
  as deep and half as fast and ran on from note to note instead of starting with each note after its delay, a pitch
  sweep stayed on for the whole note instead of sliding back, glides between notes (portamento) were not played, and
  square-wave notes sounded three octaves too high; a note that had ended kept following later changes of volume,
  pitch and pan, where the console freezes them. With `nds_snd_pitch` (new value, these three games only) they follow
  the console. Route 29 against an emulator running the real sound driver: the pitch of every note agrees within
  0.06 semitones, and the music recorded on the 3DS was checked by ear against a DS playing the same place.
- Same three games: sound effects that were cut out play again. A note's priority now adds its sound's priority and
  its track's, a note that has ended gives up its channel to any new sound, and it stops as soon as it can no longer
  be heard instead of fading on for seconds; square waves and noise only use the channels the console gives them.
  With `nds_snd_prio` (new value, these three games only).
- Same three games: Pokemon cries play, at their own pitch, and footsteps sound as on the console. A cry is one note
  that its sequence must wait for before it ends; the runtime did not wait, so every cry was cut off at once (silent).
  The pitch, pan, volume, priority and transpose the game gives a sound (each cry and footstep has its own) were
  dropped or overwrote the sound's own, the game's sound variables never reached the sounds, a weakly locked channel
  was closed to every sound, and the square-wave and noise channels the game starts itself and the master volume did
  nothing. With `nds_snd_cmds` (new value, these three games only). Checked with a cry played alone: silent before,
  0.8 s of sound now.
- Pokemon HeartGold (IPKE), 3DS: the wind blowing through New Bark Town is white again instead of black, and the
  outlines of the 3D field are no longer drawn thick and dark. A translucent polygon such as a wind streak took part in
  the edge marking, so it was painted in the edge colour; on the DS it leaves the polygon under it in charge. With
  `nds_edge_opaque` (new value, this game only). With the anti-aliasing on, the DS blends each outline pixel about half
  and half with what lies behind it; the runtime drew it in the full edge colour. With `nds_edge_aa` (new value, this
  game only; 3D drawn by the GPU), checked against an emulator: across the roof of a house it gives the same colour.
- 3DS: each game reads its own arguments, `sdmc:/nds2cia/args_<game code>.txt` (for example `args_IPKE.txt`), so
  several games can sit on one SD card without editing a file between them; `args.txt` is still read when a game has
  no file of its own.
- 3DS: leaving a game with the key combination no longer stops the console on an exception screen now and then. The
  exit waited 0.5 s for the 3D frame being drawn and then closed the GPU service anyway; a render thread still in
  that frame then sent a command to the closed service (a data abort in gspSubmitGxCommand). The exit now waits up
  to 2 s and, if the frame is still not done, leaves the GPU service to the end of the process.
- Super Mario 64 DS (ASMP): the bottom screen of the menu with Mario's face no longer flickers (the whole screen
  turning white for a frame, parts of Mario's cap missing). On the DS the 3D engine takes no command after
  SWAP_BUFFERS until the VBlank that hands the list over; the runtime put the commands the game sent meanwhile into
  the list being finished, which then held 600 to 1500 polygons instead of about 1000. With `nds_swap_wait` (this
  game only) those commands are kept, in a buffer of up to 256 KB, and run after the hand-over.
- Pokemon HeartGold (IPKE): battles show 57 frames per second on the 3DS instead of 37. The bottom screen of a
  battle blends its layers, so each pixel looked for its two top layers one by one (`nds_blend_paint`, already
  used by Black 2, now paints them from the back: the same pixels, checked on 150 million). Engine B was then
  drawn by the helper thread alone in 23 ms while the render thread waited 12 ms after engine A and the 3D; with
  `nds_engine_share` (this game only) the render thread draws the pieces of engine B still left.
- Pokemon Black 2 (IREO), Pokemon HeartGold (IPKE): `nds_blend_paint` keeps the two top layers of a pixel as one
  value (colour and layer) and blends the three colour channels with two products instead of six: the same
  pixels (80 million picks and 4.5 million blends checked on the console). Black 2 battle: engine A 16.6 -> 15.1
  ms, 220 -> 236 frames shown per 5 s; HeartGold battle: 286 -> 294.
- Pokemon Black 2 (IREO): `nds_engine_share` 2 shares the other way too: in a battle engine B is done first (13 ms
  on the helper thread), and the helper then draws the pieces of engine A still left instead of waiting. Engine A
  15.1 -> 14.6 ms, 236 -> 241 frames shown per 5 s.
- Pokemon Black 2 (IREO): the fast 2D paths made for HeartGold now serve Black 2 too: `nds_bg_fast`, `nds_obj_fast`,
  `nds_paint_skip` and `nds_layer16`. The same pixels (on the console, 18 million background lines and 9 million
  object lines drawn both ways, none different; bottom-screen captures equal). Battle: engine A 14.6 -> 11.0 ms,
  241 -> 290 frames shown per 5 s.
- Super Mario 64 DS (ASMP): the intro and the castle grounds show 56 to 59 frames per second on the 3DS instead of
  23 to 30. The two screens were drawn one after the other on the render thread (the bottom screen's map with its
  clouds blends its layers: 13 to 20 ms); now as in HeartGold and Black 2: `nds_engine_split`, `nds_engine_share`
  2, `nds_blend_paint`, `nds_bg_fast`, `nds_obj_fast`, `nds_paint_skip` and `nds_layer16`. The same pixels (on the
  console, 214 million blended-layer picks, 3 million background lines and 2 million object lines drawn both ways).
- Super Mario 64 DS (ASMP): the music of the title menu (the 3D heads on the bottom screen) plays on; it went silent
  after about 11 seconds. A track that reached its end left the sequence, but its player kept the
  track's number; the music then took that free track, and when the game stopped the first sound, the track went with
  it. As in the firmware, an ended track now leaves its player (`nds_snd_close`, new value, this game only). Checked on
  a New 3DS against an emulator: the music goes on for the 55 seconds recorded, same envelope (correlation 0.94).
- Pokemon HeartGold (IPKE), Pokemon Black 2 (IREO), Super Mario 64 DS (ASMP): the sound is 4.5 dB quieter, at the
  console's level, and loud passages almost no longer clip. The mix level of `nds_snd_db` (2.8) had been measured once
  against an emulator; after the later sound fixes the music came out 4.5 dB above melonDS (HeartGold's New Bark
  Town, Super Mario 64 DS's title menu), and the loudest notes were cut at the top (474 and 1355 clipped samples in
  the recordings). The level is now that of the console's own output: a channel at full volume on one side comes out
  at its sample's size. Checked on a New 3DS: +0.1 dB and 0.0 dB from melonDS, 5 and 0 clipped samples.
- Pokemon Black 2 (IREO), 3DS: the title screen (Kyurem in its blue flames) shows 280 to 285 frames per 5 seconds instead of
  191 to 198. It captures the screen every frame for its trail effect, and such frames were composed by the CPU: engine B
  and engine A one after the other, about 19 ms. Now only engine A's picture is made by the CPU (the capture needs it),
  by the render thread alone, while the helper thread draws engine B as on the other frames, and the GPU puts both on
  the screens (`nds_cap_gpu`, new value, this game only). The capture's blending sums two colour channels at a time
  (the same results: 86,700 cases checked).
- Pokemon Black 2 (IREO), 3DS: the short slowdown when a battle starts is smaller: the two worst 5-second windows show
  265 and 275 frames instead of 229 and 262 (about 290 otherwise). Its flash, fade and window frames drew engine A's
  lines in 13 to 14 ms, by the search of each pixel through the windows; now the layers are painted only where the
  window shows them and each pixel is finished by a loop of its own (blending choices taken once per line, brightness
  changes with the three channels at once, empty background rows skipped): about 10 ms, with the same colours (1,024,000
  random pixels compared, with and without windows) (`nds_blend_fast`, new value, this game only).
- Super Mario 64 DS (ASMP), 3DS: the screen where you play with Mario's face ("TOUCH THE PICTURE!") runs at 59 frames per
  second (291 to 296 per 5 seconds instead of 246 to 253). Its bottom screen sets a second blending target but no first
  one, which sent every line to the slower two-layer path (9.7 ms); with no first target only a semi-transparent object
  could blend, so a line without one is now painted layer by layer like the plain lines (5.2 ms), with the same colours
  (1,024,000 random pixels compared) (`nds_paint_second`, new value, this game only).
- Pokemon Black 2 (IREO): the title music (Kyurem on the bottom screen) no longer skips. It is a PCM stream that the
  game refills at each sound alarm, every 0x1000 timer ticks; the runtime rounded that to 256 samples instead of 256.31,
  so the alarms ran 0.12 % ahead of the stream's channel and the game's writes overtook the playback: a lap of the
  stream buffer (31 ms) was skipped every few seconds. The alarm times now keep their fraction of a sample
  (`nds_snd_alarm_frac`, new value, this game only): the recorded title music matches melonDS sample for sample, except
  one 7.8 ms gap in a minute (a block the game fills with silence, also there before).
- Pokemon Black 2 (IREO), 3DS: the title music no longer has short gaps (7.8 ms of silence, from once to 50 times a
  minute). The ROM stays on the SD card, where a 32 KB block takes 7 to 15 ms to read (up to 30), and the whole game
  waited for it; the title music is a stream read 0x200 bytes at a time, and during such a wait the game missed a block
  of it. Now the next block is read ahead by a thread of its own while the game goes on (`nds_rom_prefetch`), and the
  sound alarms reach the game at every poll instead of once a frame (`nds_snd_alarm_poll`); new values, this game
  only. Two recordings of the title music: no gap, sample for sample as melonDS.
- 3DS, Pokemon Black 2, Pokemon HeartGold, Super Mario 64 DS: the DS picture is shown 1.25 times as large, 320x240,
  the full height of both screens (the bottom screen exactly, a 40-pixel border left and right on the top screen),
  instead of 256x192 in the middle. 1.25 is the largest size that fits: twice the size would need 512x384. To keep
  every DS pixel the same width, the GPU copies each composed screen at exactly twice the DS size, then filters it down
  to the screen, so only the edges of a DS pixel blend. The touch screen follows the larger picture. New value
  `nds_3ds_scale` (0: as before, 1: 1.25 times by the nearest pixel, 2: 1.25 times sharp), 2 for these three games;
  `--scale` and a number on the next line of the arguments file choose another one.
- 3DS, Pokemon Black 2: the top screen in widescreen. Where the 3D fills the top screen (the field, the battles), it
  is drawn 320 DS pixels wide instead of 256 and fills the 400 pixels of the top screen: the middle is the picture
  the DS shows, at the same size, and on each side 32 more DS pixels of the scene appear. The 2D (text boxes, menus,
  the battle gauges) stays in the middle, unstretched; where its edge is one colour (a text box, a bar, the veil of
  the menu) that colour goes on to the sides. Frames that cannot be widened (a captured frame, a background behind
  the 3D, screens without 3D) are shown 4:3 as before. New value `nds_wide`, this game only; `--wide 0` in the
  arguments file turns it off. Cost: the field about 3 % of its frames, a battle with outlined Pokemon about 7 %
  (about 265 frames in 5 s instead of 287), the rest of a battle almost nothing.
- 3DS, Pokemon HeartGold: the top screen in widescreen, as Pokemon Black 2 above. The town and route maps fill the
  400 pixels, and the bar under the field menu goes on to the sides. HeartGold keeps backgrounds behind its 3D map,
  which the Black 2 rule refused, so the game has `nds_wide` 2: a background behind the 3D is allowed, and the frame
  stays 4:3 only where such a background shows at the left or right edge (a battle and its 2D scenery, the intro).
  The sides of a dithered bar (two colours by turns) take the mean of the two colours. `--wide 0|1|2` in the
  arguments file chooses the mode. Black 2 (mode 1) is unchanged. Cost on the field: about 260 frames in 5 s instead
  of 287 (the 3D about 0.8 ms more, the picture about 1.8 ms more); the game itself stays at 60 frames per second.
- 3DS, Super Mario 64 DS: the top screen in widescreen, as Pokemon HeartGold above (`nds_wide` 2): the castle
  grounds, the intro, the letter from Peach and the pause screen fill the 400 pixels. The game turns on
  the display capture on every frame without showing what it captures, which the rule for captured frames refused;
  the new per-game value `nds_wide_cap` (1: a captured frame may be widened, 0 by default) lets it through. Screens
  whose 3D is on the lower screen (the title with Mario and Luigi) are not changed. No cost seen: 295 to 298 frames
  in 5 s, as before.
- 3DS, Super Mario 64 DS: the 3D is drawn at the 3DS screens' own resolution, 400x240 on the wide top screen and
  320x240 on a 4:3 frame or the lower screen, instead of at the DS size and then enlarged: each pixel of the 3D is
  a pixel of the screen, and edges and textures are sharper. The 2D (text boxes, menus) stays enlarged 1.25 times
  sharp, as before: pixel art cannot be shown pixel for pixel at that size. New mode 3 of `nds_3ds_scale` (as 2,
  with the 3D at the screens' size), this game only; `--scale 2` in the arguments file goes back. Cost: about
  0.5 ms more a frame for the picture; the game still shows 295 to 297 frames in 5 s.
- 3DS, Pokemon HeartGold: the 3D is drawn at the 3DS screens' own resolution, as Super Mario 64 DS above
  (`nds_3ds_scale` 3): the town, the routes and the battles are sharper, the outlines of the edge marking are one
  pixel of the screen thick, and the 2D (menus, text boxes) is unchanged. The thin wind streaks that the game draws
  over New Bark Town, which mostly fell between the DS pixels, now show as fine lines. Cost: on the field about 244
  frames shown in 5 s instead of 258 (the 3D about 0.5 ms more, the picture about 1 ms more); the game itself stays
  at 60 frames per second, and battles still show about 290 frames in 5 s. `--scale 2` in the arguments file goes
  back.
- 3DS, Pokemon Black 2: the 3D is drawn at the 3DS screens' own resolution, as Super Mario 64 DS and Pokemon
  HeartGold above (`nds_3ds_scale` 3): the routes, the battles and the title are sharper, the outlines one pixel of
  the screen thick; the 2D is unchanged. No cost seen: the field and the battles still show about 293 to 296 frames
  in 5 s. `--scale 2` in the arguments file goes back.
- 3DS, Pokemon Black 2: Kyurem on the title screen moves again. With `nds_cap_gpu` (the frames with a display
  capture composed partly by the GPU) the game itself sent a new 3D picture only every 5 to 50 frames, so Kyurem
  stood still and only jumped now and then; the value is now off for this game (the code stays). The title shows
  about 170 to 230 frames in 5 s instead of 295, the rest of the game is unchanged.
- 3DS, Pokemon HeartGold and Pokemon Black 2: the bottom screen's 2D (menus, text, buttons) is smoothed: each DS
  pixel is enlarged with Scale2x, which turns the stair steps of round shapes and diagonal lines into smooth edges
  without blurring them, before the picture is filtered down to the screen as before. New per-game value
  `nds_smooth_2d` (1: the bottom screen when it shows no 3D; 0 by default, other games unchanged). Only the rows of
  the screen that changed are redone, shared between the render thread and the helper thread. Cost: on the field
  about 2 % fewer frames shown (HeartGold 234 to 237 in 5 s instead of 240 to 243, Black 2 about 246 instead of
  250); a bottom screen that changes everywhere every frame (HeartGold's CONTINUE menu) is redone in about 3 ms and
  still shows 292 frames in 5 s. With `--profile` the log gives the time it takes.
- 3DS, Pokemon Black 2: the title screen's Kyurem scenes look sharper. Their frames (a display capture blended into
  the picture) are still composed by the CPU, but the finished picture now goes to the screen through the GPU with
  the filter of the other frames (and, on the bottom screen, the Scale2x smoothing above), instead of the
  nearest-pixel 1.25x enlargement that showed every fourth row and column twice. New per-game value `nds_cap_sharp`
  (1 for this game; 0 by default, other games unchanged). Kyurem keeps moving; the title still shows about 217 to
  225 frames in 5 s, the field and the battles are unchanged.
- 3DS, Super Mario 64 DS: the axle under the seesaw bridge in Bob-omb Battlefield no longer shows through the
  planks. The game draws with the w-buffer (depth from the distance w); the GPU spreads a depth linearly over the
  screen, and w is not linear there, so inside a large polygon the depth came out farther than it is and what lay
  just behind it showed through. The depth is now 1 - wnear / w (wnear: the frame's smallest w), linear on the
  screen and in the same order as w. New per-game value `nds_wdepth` (1 for this game; 0 by default, other games
  unchanged).
- 3DS, Super Mario 64 DS: less stutter in the levels. The game makes a new picture at 30 frames per second only
  while its work for a frame stays short enough, else at 20 or 15; here the 3D commands, which the DS's geometry
  engine runs beside the CPU, run on the game's own thread, and the castle grounds took about 25 ms a frame (20
  frames per second). Faster paths for this game, new per-game value `nds_gx_fast` (1 for this game; 0 by default,
  other games unchanged): the vertices with a clip matrix in floats, no clipping work for a polygon inside the
  screen, the 3D command words of a DMA read in one loop, and the textures no longer copied again at each frame
  while no VRAM bank has changed its use (the DS cannot write them meanwhile). The castle grounds now take about
  20 ms and run at 30 frames per second part of the time; in a 16-minute play about a third of the time ran at 28
  to 30, a third at 19 to 20, the heaviest scenes with many enemies at 14 to 18. The buffer for the 3D commands
  sent after SWAP_BUFFERS (`nds_swap_wait`) now takes at most what the menu needs (129 KB): when it took 256 KB the
  game sometimes stopped at the start ("pile impossible"). `--profile` (all games) also gives the game's 3D frames
  per second.
- Pokemon Black 2 (IREO), 3DS: walking through a door showed a blue, then a white screen with a few stray lines for
  some seconds instead of the door wipe. The game captures the screen once into a VRAM bank (display capture, not
  shown), then maps that bank for its background and zooms the picture while the next room fades in; the runtime
  kept captures only for display mode 2 and never wrote them into VRAM, so the background showed the bank's old
  contents. New per-game value `nds_capture_vram` (1 for this game; 0 by default, other games unchanged): a capture
  that is not shown is written into its bank at the DS's size (engine A's picture with the 3D, before the master
  brightness, as on the DS), by the render thread, from a frame composed by the CPU; copies of the VRAM taken
  before it was written get it too. Sources B and A+B (blended with VRAM) are not drawn yet; the log says so once.
- Pokemon Black 2 (IREO), Pokemon HeartGold (IPKE), 3DS: the title and the field a little smoother. Measured on the
  game's thread: on Black 2's title (Kyurem) the 3D commands took about 40 % of it and the game made 15 new 3D
  pictures a second; on the field each read of the interrupt registers (IME, IE, IF: tens of thousands a second)
  polls the hardware state; a poll took 4.6 us and makes up to three 64-bit divisions (a library call on the 3DS;
  two took 2.15 us in a benchmark on the console).
  New per-game value `nds_poll_fast` (1 for these games; 0 by default, other games unchanged): those sums in 32
  bits, with the same results; and `nds_gx_fast` (the Super Mario 64 DS paths above) for these games too. Black
  2's title now makes 19 to 20 pictures a second; its field stays at 15. HeartGold's field (New Bark Town) goes
  from about 17 to 18-19. A faster VRAM bank switch for Black 2 (on the field the game maps a texture bank to LCDC
  and back several times a frame, 0.8 ms each) reached 19 on the field but was left out: the game also writes the
  LCDC addresses of banks that are not mapped there, which the DS ignores, and the room textures broke.
- Pokemon Black 2 (IREO), 3DS: the touch screen works (the menu's buttons, the party screen), and leaving the
  party screen no longer stops the game (Luma3DS exception, a read at 0x1c281c48, at the first B). Touch: the runtime
  answers TP_RequestAutoSamplingStartAsync itself, so the game's own readers of the automatic samples (the latest
  raw point and its index, and the wait for a raw sample) read a buffer pointer it never stored; they are now named
  for this game and answered by the runtime, as for HeartGold. Party screen: it ends through a DS Protect function
  that, once its check passes, calls a function of the game (free the screen's heap, return "finished"); the gate
  that skips DS Protect skipped that call too, and the screen kept running on its freed memory. New gate kind
  `nds_gate_ret_` (arm2c.py: the gate gets r0-r3 and supplies the result) and `nds_gate_ret_dsprot_call`, used only
  for this function of this game; other games' gates are emitted as before. Checked on the console: opening the
  party screen by touch and by the buttons, and B back to the menu and the field.
- Games with `nds_gx_fast` (Super Mario 64 DS, Pokemon Black 2, Pokemon HeartGold), 3DS: less game-thread time
  for the 3D commands and the texture copies, with the same pictures. Measured per command on the console: on
  Black 2's title (Kyurem) the 3D commands took about 24 ms per 3D frame with the timing (about 0.4 us a command;
  21 ms without it), much of it the vertices (about 1.1 us each); a matrix command (MTX_SCALE: 3.6 us, MTX_RESTORE: 2.1 us) recomputed the clip matrix (64 products) each
  time. Now: inside a DMA block to the FIFO the clip matrix is computed once after a run of matrix commands, before
  the next command that needs it or at the block's end (the game cannot read the registers in between);
  MTX_SCALE and MTX_TRANS change only the rows they change (same integer results); a polygon inside all six clip
  planes goes straight into the list; at SWAP_BUFFERS only the texture and palette slots whose VRAM bank changed
  (or got a capture) are copied again. For all games, the clipping loop no longer makes a library division per
  edge (same results). Game-thread 3D time: Black 2's title 21 -> 19 ms per 3D frame, HeartGold's field (New Bark
  Town) about 4 % less, Black 2's field unchanged; the frame rates stay as they were (Black 2 title 19-20, field
  14-15, HeartGold field 18-19: the rest of the game's frame decides them). Pictures checked on the console: Black
  2's title, field, door wipe and Pokemon Center, HeartGold's title and field.
- Super Mario 64 DS (ASMP), 3DS wide picture: the objects at the sides of the wide 3D picture are drawn. The game
  leaves out the objects outside its own 4:3 view before it draws them, so the sides showed the level without them.
  New per-game value `nds_wide_aspect` (0x1aab for this game: 5:3 in 4.12 fixed point; 0 by default, other games
  unchanged) and the patches.json hook `nds_hook_wide_aspect` at the start of the game's projection: when the wide
  picture is on (GPU, `--wide` / `nds_wide`), a camera with the 4:3 aspect (0x1555) takes 5:3 instead, so the game
  keeps the objects of the 320 pixels; a projection with that aspect (x scale = y scale / aspect, within 2 %) is then
  drawn as it is instead of narrowed. Checked on the console: title, file select (the castle at the 320 pixels' proportions);
  the save was not written.
- 3DS, all games: TCP over the 3DS's own Wi-Fi connection (soc:U), as on the PC: what the runtime's network code
  needs (`os_tcp_*`: the local wireless of `net.c` with `--net-port` / `--net-join`, and the online stages planned in
  `native/WIFI.md`). The service opens at the first use only and closes at exit. Checked on a New 3DS: connect, send
  and receive with a PC on the LAN. New plans: `native/WIFI.md`, `native/DSI.md`, `native/IR.md`.
- Pokemon Black 2 (IREO): the game's string-to-number function (0x0208714c, `strtod(s, NULL)`) runs again. Its
  entry in the names list called it `WM_Enable`, so the runtime put its wireless stand-in in its place; the
  online code (overlay 11) reads numbers with it. Checked on the console: title, field, party screen.
- Pokemon Black 2 (IREO), Nintendo Wi-Fi Connection (first stage): the game connects through the console's own Wi-Fi.
  The runtime replaces its wireless functions with one virtual access point and a small router (`wfc.c`: DHCP, DNS,
  TCP), and its NVRAM holds a ready connection 1 (`nds_wfc_profile`), since the game's settings screen is a separate
  program the runtime does not run. Server names are redirected by `--wfc-host name=host[:port]` in
  `args_IREO.txt` (`*.domain` covers its sub-domains). Checked on a New 3DS with a test server on the LAN: Mystery
  Gift, GET VIA NINTENDO WFC, the game's connection test reaches the server, then the login to Nintendo's (closed)
  server fails and the game shows "Communication error." and goes on. A replacement server is the next stage.
- Pokemon Black 2 (IREO), Nintendo Wi-Fi Connection with Wiimmfi: the game logs in to Wiimmfi and receives Mystery
  Gifts. Three settings in `args_IREO.txt` choose the service (`--wfc-dns`, and `--wfc-text`, which rewrites the
  game's server names and login address in memory: Wiimmfi's secure login refuses the DS's old SSL, its plain one works);
  the router now also carries UDP (GameSpy). The game's Wi-Fi user ID is kept next to the save (`<save>.wfc`), so it no
  longer asks to replace its Wi-Fi user information at each start. Its thread stacks are 128 KB instead of 256 KB (the
  deepest used 5.6 KB): with about 15 threads online the memory ran out. Windows: `os_tcp_send` used undefined error
  names, which stopped the build.
- Pokemon Black 2 (IREO): the Wonder Card (after a Mystery Gift, and in the card album) no longer stops the game on the
  3DS (`nds_dma_bus`: a copy from an address that is not DS memory reads zeros, as on the console), and the game goes
  back to its title after a gift instead of a white screen (`nds_soft_reset`: the runtime writes the save and starts
  the game again; 3DS only for now).
- Pokemon HeartGold (IPKE), Nintendo Wi-Fi Connection with Wiimmfi: the game logs in and receives Mystery Gifts, then
  goes back to its title. The settings are those of Pokemon Black 2, in `args_IPKE.txt` (native/WIFI.md). Its thread
  stacks are 128 KB instead of 1 MB and used again by later threads: online, the memory ran out.
- Pokemon Black 2 (IREO), DSi mode (work in progress, `native/DSI.md`): a build from a ROM the user has decrypted
  translates the game's DSi module too and starts the game as on a DSi. The BIOS SHA-1 calls are added, and a `twl` part
  in `patches.json` holds what only this build needs. On a New 3DS the game plays (menus, field, touch, save), and its
  Mystery Gift works over Wiimmfi through the DSi's own wireless library, to the Wonder Card and back to the title.
  The build from the original ROM is translated as before.
- Pokemon Black (IRBO), DSi mode: translated with Black 2's settings, with the battle code (overlay 95) that the recipe
  lacked: the first battle ended the game. On a New 3DS a new game, battles, the save, the Mic Test screen and the Mystery
  Gift over Wiimmfi work. The recipe accepts a second dump of the game (`sha1_also`). Its local wireless now goes through
  the same names as HeartGold's, `wcm_*` (not checked between two consoles). The build from the original ROM gets the same settings,
  and its Mystery Gift over Wiimmfi works too (New 3DS, a test save); it needs `switch_more_bounds`, as HeartGold does.
- Pokemon HeartGold (IPKE): local wireless with melonDS on the same network. The 3DS joins a melonDS LAN game
  (`--wlan-join <address>` in `args_IPKE.txt`) or hosts one (`--wlan-host`); a Colosseum battle works both ways on a New 3DS
  (`native/WIFI.md`). The game keeps its own wireless library now, and the runtime answers it as the DS's second processor does
  (`nds_wm_pxi`); the Nintendo Wi-Fi Connection goes the same way. Other games are unchanged.
- DSi mode (Pokemon Black, Black 2): the runtime no longer writes into the game's memory. It kept the DS's system area
  (the keys and the stylus, the frame counter) at 0x027FF000 as in DS mode; with the DSi's 16 MB that address is in the
  game's heap, so four words of it changed at every image. Pokemon Black stopped for good at the start of the first
  battle, its sound commands overwritten, and a gym was drawn with holes and stretched triangles. In DSi mode that area is
  at 0x02FFF000 only (`nds_sys`, `nitro.h`). DS mode builds are not changed.
- Pokemon Black 2 and HeartGold, 3DS: the water, a bridge or the stairs of the field no longer turn into plain coloured
  shapes for one image every few seconds. The table of the GPU's textures never used the place of a deleted texture
  again; the field changes a few textures all the time (`nds_tex_partial`), so the table filled up (29 textures in use, 959
  deleted) and the image where that happened was drawn without the missing textures. Counted on a New 3DS with Black 2, two
  similar sessions with a battle: 15 times before, none now.
- Pokemon Black and Black 2, 3DS: the Union Room works with melonDS over the LAN (`--wlan-join`, `--wlan-host`), to the end of a
  single battle (`native/WIFI.md`). Both games keep their own wireless library now (`nds_wm_pxi`), as HeartGold does; the
  Nintendo Wi-Fi Connection goes the same way. The wireless manager starts after the system area is copied for the TwlSDK
  games: the allowed channels were lost before, and the Union Room ended in a communication error.
- 3DS, all games: when the console loses its Wi-Fi during a game, the game no longer waits for the system's network services,
  and the exit keys no longer freeze it before the log and the save are written. Known limit: after that the console has
  to be restarted (`native/WIFI.md`).
- Pokemon Black and Black 2: the infrared chip of the cartridge answers, and on the 3DS its packets go through the console's own infrared port.
  Black's Feeling Check works with a real DSi, after the game's answers were made faster (before that, a friend code exchange lost nearly every
  link right after the first data; late answers are the likely reason). Friend codes, battles and trades with a real DS cannot work: they go on
  over the DS's own wireless (`native/IR.md`).
- 3DS, all games: the log says how far the exit came after `exit 0`.
- 3DS, all games: the exit keys close the graphics every time. Before, the exit often stopped the drawing in the middle of a frame and left the
  graphics open (9 of 12 exits from Black 2's title); this may be why the screen once stayed black after an exit.
- 3DS, all games: the exit keys (START + SELECT + L + R) no longer sometimes end on a Luma3DS exception screen.
  libctru's exit() frees the heaps and goes back to the Homebrew Launcher in the same process while the runtime's
  threads still ran: the game thread and the render thread wrote into the freed memory (seen twice on Super Mario 64
  DS: the 3D polygon list, a 128 KB copy into the linear heap). Every thread now stops at its next wait before
  exit(), which waits for them (at most about 1.5 s). Checked on a New 3DS: 12 exits in a row (Super Mario 64 DS 6,
  HeartGold 3, Black 2 3), all back to the launcher.
- Super Mario 64 DS (ASMP): the game no longer stops the console when it pauses its music. Its sound command 2 is
  PAUSE_SEQ in the launch SDK; the runtime took it for PREPARE_SEQ (with `nds_snd_launch_ids`, this game only), so
  a pause asked for a sequence at address 1, which the sound code then read. A sequence is now read at its start
  only when it lies in main memory (all games).
- Pokemon Black 2 (IREO), 3DS: the outlines of the 3D field are no longer thick and dark. Its field turns the
  anti-aliasing on with the edge marking, as HeartGold does; `nds_edge_aa` and the edge marking drawn by the GPU
  (`nds_gpu_edge` 2) now apply to it too. Checked on a New 3DS against an emulator: the same outlines.
- Super Mario 64 DS (ASMP): Mario's eyes in the menu are drawn again (they were white), with `nds_texmtx_trans`,
  the texture matrix of Pokemon Black 2 and HeartGold. Princess Peach after the file select is drawn as on the DS:
  she is translucent (alpha 28) without depth writes, and the back of her crown covered her face while her
  earrings were hidden. On the DS a translucent pixel is not drawn over a translucent pixel with the same polygon
  ID, and the translucent polygons are drawn sorted by their lowest, then highest screen row. With `nds_trans_id`
  (new value, this game only; both 3D renderers; the GPU tests per polygon, so a translucent texture at full
  polygon alpha neither tests nor marks). Checked on a New 3DS against an emulator.
- Super Mario 64 DS (ASMP): the sparkle of the title screen sounds as on the DS. Its sequence draws its pitch, volume
  and rests at random (command 0xA0); the runtime skipped that command, so the same note came back at a fixed
  pace. With `nds_snd_random` (new value, this game only). The sound is still about 3 to 8 dB louder than in an
  emulator.
- Translator test: `lift_diff.py` no longer reports differences that come from the test itself. On the first save
  states of Pokemon HeartGold (field and battle) it reported 15 and 81 differing functions, and none of them was a
  translation error. Calls are now skipped when they read stack bytes not written since their frame was made, read a
  saved return address with a load that is not a pop, or run code they wrote over. After a call writes over code,
  Unicorn's translated blocks are flushed, so they no longer leak into later calls (this was 77 of the 81). The return
  page faults when read, as in the lifted code. sp is set after cpsr, so the first call of each batch is no longer
  always skipped. `--args a,b,c,d` with `--only` replays one call of a report. HeartGold: 0 differences on both
  states (about 15,700 functions); Pokemon Black 2 and Super Mario 64 DS: 0 (their remaining artifact is gone). With
  the HeartGold keys off it still finds the same 17 functions.
- Translator test: with a save state, `lift_diff.py` makes each call that faulted again with mostly real pointers
  (before, only the calls of a function none of whose calls ran): about 40% more calls compared (HeartGold field
  67,465 instead of 48,966, Pokemon Black 2 86,726 instead of 61,143), still with no difference.
- Translator test: with a save state, `lift_diff.py` also runs the overlays the game had loaded (their code is in the
  state's memory) when a tested function calls into them, instead of skipping the call; such an overlay is entered
  only at a function start or a return address (a stale pointer into the middle of one has no function in the lifted
  code). Pokemon Black 2: calls that left the tested code 36,315 -> 6,523, 20,152 functions run; HeartGold battle
  7,617 -> 3,697; no difference.
- Super Mario 64 DS (ASMP): the save-state test found three translation errors, now fixed for this game (game keys
  `entry_first`, `msr_apsr`, `sub_modes`, `jump_shift`, `insn_exact`, as Pokemon Black 2, and the new `bx_local`).
  Two floating-point routines of its ITCM (the ones the SDK enters below their start) ran from the wrong
  instruction and, with an `rrx` that changed the carry, returned wrong sums; and the SDK routines that turn the IRQ
  and FIQ bits on or off (`ldr r1, =<own second half>; bx r1`) jumped to an address without a function, which stops
  the game (`nds_fatal`) when they are reached. `bx_local` turns such a jump into a jump inside the function.
- Pokemon HeartGold (IPKE): the same game keys. On random memory 17 of its functions gave other results than the
  ARM code (the ITCM floating-point routines, a dropped rotated immediate in overlay 123, sub-routines entered below
  their start); with the keys none does (9,363 functions run).
- Pokemon Black 2 (IREO), 3DS: on the field the game rewrites a little texture memory almost every frame, and each
  change made the 3D renderer forget and decode again every texture (about 78,000 texels, 52 ms a frame on the
  3DS). `nds_tex_partial` (IREO; IPKE since) compares the texture memory in 2 KB blocks and the palettes in 256-byte blocks
  and decodes again only the textures that read a changed block (texels, 4x4 indices, palette); their GPU copies are
  deleted at the next frame. When the decoded-texture arena is half full the old full reset runs. Town at night:
  3D 5.7 ms a frame, 116 frames shown in 5 seconds instead of 56; the pictures are unchanged.
- Pokemon Black 2 (IREO), 3DS: the intro's Professor Juniper and Minccino (MCSS sprites) now show. The game loads a
  sprite's texture in a VBlank task that only runs when VCOUNT is on lines 192-200; the runtime's line comes from the
  clock, and on the 3DS the VBlank work done before the interrupt (snapshot, presentation) takes long enough that the
  handler always read a later line, so the sprite was never loaded and never drawn. `nds_vblank_line` (IREO only)
  counts the VBlank lines from the moment the interrupt is raised; the line is never later than the clock's and the
  visible lines are unchanged. Before, the professor showed only when a slower frame happened to move the timing.
- arm2c: an LDM/STM with base register pc and writeback (data decoded as code) no longer writes back to a constant;
  the Pokemon Black 2 lift failed to compile on it.
- Super Mario 64 DS (ASMP): two 3D fixes found by walking Yoshi to the castle door and comparing with an emulator
  (NooDS), each off for the other games:
  - `nds_cull_det`: the front/back test of a polygon is the sign of the determinant of its first three vertices'
    (x, y, w), as on the DS. The old test corrected the sign by the product of the w values; for a polygon that
    reaches behind the camera (some w < 0) it then came out the wrong way, and the ground in front of the camera
    was dropped: the moat's water, drawn under it, showed at Yoshi's feet at the start.
  - `nds_3d_bright`: a brightness change (BLDCNT modes 2 and 3) with the 3D as first target is drawn as white or
    black over the 3D by BLDY/16 (the colour over the 3D of the composition). The game darkens the 3D inside a window
    behind its message text ("You need a key to open this door."); the box was missing.
- Super Mario 64 DS (ASMP), 3DS: about 60 frames shown per second
 in gameplay (295 to 298 in 5 seconds, 146 to 166
  before). With `nds_gpu_compose`:
  - the game takes a snapshot at each VBlank into a second buffer while the render thread draws the first, and the
    render thread goes on at once with the newest one. The game's VBlanks come 12 to 20 ms apart, so a frame drawn in
    14 ms missed the next one about half of the time and waited for the one after;
  - the render thread draws the lines alone: the helper thread on core 1 was held up for up to 20 ms now and then
    (core 1 is shared with the system), and the render thread waited for it;
  - the texture is written a row of tiles at a time, in memory order, from 8 line buffers that stay in the cache (no
    screen-sized buffer); a 16-bit-map affine background of up to 256x256 pixels is drawn once per frame and then
    read once per pixel (the bottom screen's map).

  For all games, with the same pixels: the line code keeps the engine's values in locals (with `-fno-strict-aliasing`
  each store made the compiler load them again), objects whose lines are all below the screen are skipped once per
  frame, and the object buffers are cleared a word at a time. On the console every texel of 737 280 lines matched the
  code before these changes.
- Runtime, 3DS GPU (e37ac8e): textures were sampled upside down in t, which swapped and flipped the Super Mario 64 DS
  title and file select labels; the rows are now uploaded bottom first.
- CI du SDK des mods : le modèle se compile de nouveau sous Windows. Le runner Windows de GitHub n'a plus
  `unzip` ; l'archive du SDK s'ouvre avec Python. Rien ne change pour les créateurs de mods.

## 0.4.0 (19 décembre 2026)

### Ajouts

- **Assets (F6) : les formats maison de 10 jeux se regardent** (avant : octets bruts, bruit ou image vide). Chaque
  lecteur ne sert qu'à son jeu, reconnu par le code de la rom ; les autres jeux ne changent pas.
  - Harvest Moon DS : sprites des personnages et animaux animés, visages, images des paquets `cons_obj` /
    `sconmap`, listes de sons et textes d'objets. Le joueur (`boy.bin`), les bâtiments de la ferme (`farm_build`) et
    les fonds photo de `cons_bg` sont en couleur. Les 78 cartes de `map.bin` se dessinent (couleurs de la saison) ;
    rivières, chemins d'hiver, herbe et sols intérieurs ont leurs vraies couleurs. Écrans titre (logos, panneaux de langue), les
    20 chaînes de `television.bin`, polices de `font.bin`, `mapextra.bin` (clôtures, outils, couleurs des
    arbres), bandeaux « You win! » / « Bust! » de `cons_bg` et palettes de `farm_build` se regardent aussi.
  - Castlevania: Order of Ecclesia : pages graphiques (`sc`, `sc2`, `bc`), sprites animés (`so`), squelettes des
    boss (`.jnt`, articulations seules). Les palettes des menus, portraits, cartes, écrans-titre, objets et
    cinématiques sont retrouvées dans les tables du jeu (liste d'ennemis et icônes d'objets avec leur bonne
    couleur, nuages animés, salles de test) : 54 pages sur 2 154 restent grises (avant : 432), surtout les
    vignettes d'ennemis `f_rire` : ce sont des restes de Portrait of Ruin que le jeu ne charge jamais et dont les
    palettes ne sont pas dans la rom. Dracula n'a plus de zones magenta et 14 sprites d'ennemis qui sortaient vides
    se dessinent. Les pages en lignes (menus, boutique, carte) ne
    sortent plus en rayures.
  - Children of Mana : textures `.ntft` / `.nst`, effets `.npap`, et animations `.nsbtp`, `.nsbma`, `.nsbva` jouées
    sur leur modèle.
  - Dementium II : textures `.tex` (aussi celles des mini-roms de langue `.srl`), modèles `.msh`, niveaux `.scn`,
    collisions `.col`, animations `.anm` jouées sur leur modèle, animations 2D `.msa`, défilements `.uva` en texte.
  - Disgaea DS : archives `.dat` découpées en leurs fichiers (avec leurs noms), images `.imy`, décors `.mpb`,
    personnages `.amd` + `.amt` animés, tables de sons `.tbl`, tables du jeu et textes, palettes `chclut.bin`.
    Les personnages tiennent leurs armes (`chtex.bin`) et montrent leurs effets ; on ouvre sur la première
    animation qui dessine quelque chose au lieu de « NO DATA ».
  - Ratatouille : textures `.tex` et leurs palettes `.pal`, modèles `.hsg` (aussi ceux à squelette, en pose de
    repos : 168 sur 168), écrans `.brs` (cinématiques, crédits, menus, portraits, astuces, logos : 417 sur 421, dont
    52 animés) et leurs pinceaux `.bts` (134 sur 134), animations 2D `.ani` (54 sur 54 : personnages, boutons,
    logos ; les yeux de Rémy servent aussi de texture à son modèle), animations de squelette `.hsa` jouées sur
    leur modèle (170 sur 170 : Rémy qui marche, portes, pièges, caisses) avec leurs tables `.hat`, polices `.fnt`
    et leurs tuiles `.sts` (4 sur 4), écrans de cuisine et du menu principal remis dans le bon ordre, textes
    `.ass` / `.bin`, tables `.tc`.
  - Fairy Tail : Gekitotsu! Kardia Daiseidou : archives `arcNNdat.bin` découpées (membres déballés et nommés
    `.plt`, `.img`, `.scr`, `.pat`, `.tim`, `.ton`, `.attr`), fonds, images, sprites animés, animations de
    palette, grilles d'attributs, polices 12x12 et 16x16.
  - Etrian Odyssey III : `Target.bin` découpé en ses 7 644 fichiers avec leurs vrais noms et dossiers (lus dans
    `Target.ndx` et `Target.idx`, qui se lisent aussi en texte) ; les paquets `.nsdat` donnent leurs modèles 3D et
    animations.
  - Call of Duty: Modern Warfare 3 - Defiance (et les autres jeux) : les cellules `.nce` sans en-tête Nitro se
    dessinent avec leurs tuiles `.ncg` et leur palette `.ncl`.
  - Une mini-rom `.srl` sans icône montre son nom, son code et la liste de ses fichiers au lieu d'une image vide.
  - Les messages `.bmg` en coréen s'affichent avec une police coréenne (Malgun Gothic) au lieu de carrés.
  - Les sons `.strm` dont la dernière voix finit au ras du fichier (Harvest Moon : `GC_MINKA2.strm`) ne durent
    plus « 0,0 s ».
- **Bouton Formats** : nouvelle colonne « dessinés » (fichiers vraiment montrés en image, son, 3D ou texte) et
  marque **[r]** pour un format qui ne donne qu'un résumé (tables, données) ; une légende explique les deux.
- **Runtime natif : plus de jeux qui démarrent** (essais sans fenêtre, pas encore à l'écran par un joueur, ni
  sauvegarde ni son) : Pokémon Diamant USA et HeartGold USA (intro jusqu'aux scènes de la ville), Pokémon Noir et
  Noir 2 (intro), Advance Wars: Days of Ruin USA (écran-titre puis intro), Dragon Quest Monsters Joker 2
  Professional (menu-titre), WarioWare D.I.Y. (intro), Tomodachi Collection (premier écran), Cooking Mama (menus au stylet), Castlevania: Dawn of
  Sorrow, Les Sims 2 : Animaux, Brain Training, Resident Evil DS, Zoo Keeper, Zoo Tycoon DS, Sudokumaniacs,
  Powerpuff Girls Z (premiers écrans). Nouvel outil `native/tools/sdk_port.py` : trouve les fonctions du SDK que le
  runtime remplace par comparaison avec les jeux déjà jouables (`--extra` : noms tirés d'une décompilation de la
  même rom) ; il reconnaît aussi les lectures d'horloge, l'attente des listes 3D, les jeux du TwlSDK et les fonctions
  chiffrées de DS Protect (sautées). Le traducteur lit maintenant les fonctions DS Protect de symbols.txt, qu'il
  ignorait. Nouveaux réglages par jeu, désactivés par défaut : `nds_nvram` (mémoire flash du firmware),
  `nds_twl_shared` (jeux du TwlSDK : zone système à 0x02FFF000, changement de fil en mode IRQ), `nds_gxfifo_irq`
  (interruption de la FIFO 3D), `stubs` (code que le jeu copie lui-même en mémoire), `mwcc_thumb_switch`
  (aiguillages Thumb de mwcc). Les jeux déjà jouables ne changent pas.
- **Runtime natif : corrections après le premier essai à l'écran** (essais sans fenêtre avec Start, A et des
  appuis au stylet) :
  - Le stylet levé est maintenant « invalide », comme sur la console (`nds_tp_validity`). Des jeux croyaient le
    stylet toujours posé et ne voyaient jamais un appui : Advance Wars: Days of Ruin passe l'écran-titre.
  - Trois lectures du stylet attendaient l'ARM7 pour rien et sont maintenant remplacées : `TP_WaitRawResult`,
    `TP_GetLatestRawPointInAuto`, et `TP_WaitCalibratedResult` en deux temps. `sdk_port.py` les reconnaît ; 35 jeux
    de la session les gagnent, dont Pokémon Noir, Platine et SoulSilver, Les Sims 2 : Animaux et Code Lyoko.
  - Le traducteur reconnaît deux formes d'aiguillage Thumb de plus (`mwcc_thumb_switch` : borne en registre, borne
    basse `adds rI, rS, #k`). Pokémon Diamant et HeartGold ne plantent plus après l'écran-titre.
  - Les overlays qui partagent une adresse sont traduits chacun à part (`"overlays": "multi"`, posé par
    `sdk_port.py`) dans 52 jeux de la session. Castlevania: Dawn of Sorrow lance une partie.
  - L'attente de la fin d'une liste 3D est accrochée dans 53 jeux de plus, y compris sous sa forme Thumb.
    Pokémon Noir et Noir 2 dépassent l'écran-titre.
  - Les accroches `nds_hook_spin` se posent aussi à l'intérieur d'une fonction, sur une boucle d'attente.
    Brain Training passe le choix de la langue.
  - Une liste de commandes du son hors de la mémoire est ignorée au lieu de planter : Dragon Quest Monsters Joker 2
    Professional lance une partie.
  - Nouveau réglage `nds_snd_old_ids` : numéros du son des premiers SDK dans un jeu au SDK récent. Zoo Keeper et
    Zoo Tycoon DS lancent une partie.
  - Nouveau réglage `nds_capture_3d` : capture de l'image du moteur principal vers la banque qu'il affiche
    (DISPCAPCNT), montrée directement à la résolution du PC. L'écran du haut de Zoo Tycoon DS s'affiche.
  - Nouveau réglage `nds_vblank_count` : le compteur d'images de la zone système (`OS_GetVBlankCount`) avance à
    chaque image. Pokémon Noir 2 ne tourne plus sans fin après l'écran-titre.
  - Nouveau réglage `nds_irq_mode` : pendant une interruption, le processeur est en mode IRQ, comme sur la console. Le
    changement de fil attend donc la fin du gestionnaire. Brain Training ne se fige plus après le menu : un fil réveillé
    par une alarme écrasait cette alarme, posée sur sa pile, avant que le gestionnaire ne la relise.
  - Traducteur : une écriture dans `pc` par un chargement ou une écriture avec réécriture de l'adresse, venue de données
    lues comme du code, devient « instruction non traduite » au lieu d'empêcher la compilation (les deux Fairy Tail).
  - Launcher : la page d'un jeu et la page « Jeux compatibles » disent où le jeu s'arrête quand un essai l'a noté
    (« Où ça s'arrête : plante après l'intro du professeur… »). La valeur vient de l'index (`stops`, tenu dans
    `export_recipes.py`).
  - Jouables après l'essai à l'écran : Tomodachi Collection, Cooking Mama, Powerpuff Girls Z, DQM Joker 2 Pro,
    WarioWare D.I.Y., Advance Wars: Days of Ruin, Les Sims 2 : Animaux, Zoo Keeper, Zoo Tycoon DS.
  - Nouveau réglage `nds_snd_src_check` (les quatre Pokémon) : une séquence, une banque ou une onde placée hors de la
    mémoire (adresse jamais initialisée, 0xAAAA…) est ignorée au lieu de faire planter le son. Pokémon Noir ne plante
    plus à la fin de l'intro de la professeure.
  - DS Protect dans les overlays : `sdk_port.py` pose aussi des portes (`nds_gate_skip`) sur les fonctions chiffrées
    des overlays, et sur les points d'entrée d'un overlay qui n'est que la bibliothèque anti-copie. Une porte peut
    viser un seul overlay (`"ovNNN:0x…"` dans `gates`) quand un autre overlay a une fonction à la même adresse. Le
    nouveau `overlay_fallback` fait prendre cet overlay par l'aiguillage quand la mémoire ne ressemble à aucun
    candidat : son code est déchiffré pendant le jeu. Concerne Pokémon Noir, Noir 2, HeartGold, SoulSilver,
    Blue Dragon, Crafting Mama, les deux Fairy Tail, Professeur Layton et le Spectre, Radiant Historia, SaGa 3 et
    Toy Story 3. Pokémon Noir 2 et HeartGold plantaient au passage en jeu, dans cette bibliothèque.
  - Overlays : nouvelle clé `ov_missing_calls` (Pokémon HeartGold, SoulSilver). Un appel que dsd n'a rattaché à aucun
    module, qui tombe pile à la fin d'une fonction d'un overlay et sur un `push`, devient une fonction de cet overlay.
    HeartGold s'arrêtait pendant l'intro du professeur : dsd range la fin du code d'ov002 en `.rodata`, et 9 fonctions
    y manquaient (recherche jusqu'au début de `.data`).
  - Jouables après le troisième essai : Pokémon Noir, Pokémon Noir 2.
  - Journal : quand aucun overlay chargé ne correspond à une adresse appelée, `runtime.log` donne les mots en mémoire à
    cette adresse, pour retrouver l'overlay vraiment chargé.
  - Essais : `--keys @fichier` lit le script des touches dans un fichier (la ligne de commande est coupée à 2047
    caractères sous Windows : les longs essais perdaient leurs appuis).
  - Essais : `--snd-log` (commandes du son) et `--spin-log` (état des interruptions dans une boucle d'attente).
  Les jeux qui ne prennent pas ces réglages ne changent pas.
- **Jeux compatibles : 43 jeux de plus dans la liste** (111 au lieu de 68), en expérimental : ceux portés ci-dessus
  et ceux qui se construisent mais ne vont pas encore loin. Les 50 qui y étaient déjà ont leur recette refaite avec
  leurs réglages. `build_all.py` et `export_recipes.py` lisent les jeux rangés par lettre (All-nds-decomp-games) et
  prennent `--only` sans toucher aux autres ; un jeu qui ne se construit pas n'entre plus dans la liste.
- **Versions d'autres pays jouables en natif** : Lego Star Wars II Europe (AL7P) et Japon (AL7J), Les Sims 2
  USA (ASJE), Pokémon Dash Japon (APDJ), Europe (APDP) et Corée (APDK). Chaque version prend le runtime du dépôt
  de son jeu (une seule archive pour toutes les versions d'un jeu) ; les versions déjà jouables gardent le leur.
  Essayées sans fenêtre : Lego jusqu'à la cantina, Les Sims 2 jusqu'à Create-a-Sim, Pokémon Dash jusqu'à
  l'entraînement. Pas encore essayées à l'écran par un joueur, ni la sauvegarde, ni le son. Pour Pokémon Dash
  Corée seulement, le runtime sait lire la carte avec le pilote propre au jeu sans le reste du vieux SDK
  (`nds_card_bus`, `nds_dma_edge`).
- **Jukebox** (bouton de la barre de gauche) : les musiques des jeux de votre bibliothèque jouent en fond pendant
  que vous êtes dans le launcher, et s'arrêtent quand un jeu démarre. Lecture, pause, précédent, suivant, arrêter,
  ordre aléatoire, volume ; une étoile met un morceau en favori, et « Favoris seulement » ne joue que la playlist
  des favoris. Chaque jeu a son interrupteur (Oui / Non) pour choisir de quels jeux viennent les musiques, avec
  « Tous les jeux » et « Aucun jeu » ; recherche par jeu ou par morceau. Un petit lecteur reste sous le bouton
  Jukebox. Les musiques sont lues dans les roms comme dans la fenêtre Assets (séquences SSEQ avec leurs
  instruments, flux STRM, ADX...), les bruitages laissés de côté ; une rom n'est lue qu'à l'ouverture du jukebox,
  et sa liste est gardée (`jukebox/<code>.json`). Choix gardés dans `jukebox.json`. Pas encore de musique pour
  les jeux du moteur Amaze (Lego Star Wars II, Les Sims 2, Spyro) : leur format de musique n'est pas encore lu.
- **Jukebox façon lecteur de musique** : la page se range comme Spotify. À gauche, votre bibliothèque : le
  **Mix** (les albums choisis), les **Titres favoris**, vos **playlists perso** (« + Playlist », renommer,
  supprimer) et un **album par jeu, avec sa jaquette** comme pochette (une mosaïque de 4 jaquettes pour le mix
  et les playlists). Au milieu, l'album ou la playlist choisi : grande pochette, Lecture, Aléatoire, « Dans le
  mix », et ses morceaux (étoile pour les favoris, « + » pour ajouter à une ou plusieurs playlists, « x » pour
  retirer d'une playlist). Cliquer un morceau joue l'album ou la playlist à partir de lui. En bas, le lecteur :
  pochette et nom du morceau joué, commandes, avancement (temps écoulé / durée), barre de volume (cliquer le pourcentage coupe le son).
  Un album ouvert hors du mix est lu tout de suite. Le petit lecteur de la barre de gauche montre la jaquette.
- **Égaliseur de volume** (bouton « Volume égal » du lecteur, actif par défaut) : chaque morceau est mesuré au
  décodage (puissance moyenne, silences exclus) et ramené au même niveau ; un limiteur doux empêche les morceaux
  remontés de saturer. Le gain appliqué s'affiche sous le morceau. Changer le réglage reprend le morceau joué au
  même endroit. Les choix « Favoris seulement » d'avant deviennent la lecture des Titres favoris.
- **Liste de tous les jeux DS** (bouton « Jeux compatibles » de la vue des jeux) : les 4937 jeux DS et leurs
  6683 versions (zones, révisions, démos). Chaque version est une pastille : verte si elle est jouable, orange si
  elle est expérimentale, grise sinon ; bord doré si elle a des mods ; une version de votre bibliothèque s'ouvre
  d'un clic. Sous chaque jeu, les versions qui tournent disent avec quel runtime (le sien, avec son dépôt et sa
  version, ou le runtime commun de la boîte à outils) et quels mods vont avec. Filtres : jouables, jouables +
  expérimentaux, avec mods, dans ma bibliothèque, tous ; recherche par nom, code du jeu, zone ou numéro de sortie.
  Les mods viennent du dépôt de base (lu seulement quand la page s'ouvre, et seulement si l'option est active)
  et des mods installés. Un jeu qui devient jouable apparaît par l'index téléchargé, sans nouveau launcher.
- **Les Sims 2 (ASJP) jouable en natif**, sans émulateur : intro, Create-a-Sim, puis Strangetown. Le jeu prend son
  runtime dans son propre dépôt (liolu/sims-2-the-decomp, runtime-v1). Pour ce jeu seulement, le traducteur sait
  maintenant fusionner un assembleur écrit à la main que la décompilation avait coupé (`merge`), déclarer une
  fonction collée à la précédente (`entries`), lire les tables de sauts Thumb et les fins de fonction partagées du
  compilateur armcc (`armcc_thumb`), et garder les numéros de commandes de son récents avec un vieux SDK
  (`nds_snd_new_ids`). Pas encore essayés : la sauvegarde, le son ; un écran bleu vu une fois, pas reproduit.
- **Réglages des jeux, généraux et par jeu** : touches, vitesse, son et langue. Les réglages généraux sont dans
  Options > Jeux (l'ancienne page Clavier). Chaque jeu a les siens dans son onglet Paramètres : une valeur choisie
  pour un jeu passe avant la générale, « Comme le général » la retire, et une ligne dit d'où vient chaque valeur
  (ce jeu, général, par défaut). Tout est gardé dans `game_options.toml`.
- **Touches modifiables** : cliquer la touche d'un bouton DS, puis appuyer sur la nouvelle (Échap annule).
  Par position : pareil en AZERTY et en QWERTY. Un bouton changé pour un jeu garde les autres boutons généraux.
  Les touches s'affichent avec la lettre du clavier de l'ordinateur (A, Z, Q, W sur un AZERTY), et non plus avec
  les noms QWERTY.
- **Vitesse du jeu** : interrupteur du launcher, actif par défaut, qui ne joue qu'en jouant avec des mods
  (rien à installer, ce n'est pas un mod). En jeu : Tab passe de la vitesse normale à la vitesse rapide
  (x2 par défaut, x1,5 à x8 au choix) ; Page haut accélère, Page bas ralentit (x0,25 à x8). Les trois touches
  se changent comme les autres. L'interrupteur est aussi dans l'onglet Jouer des jeux qui ont des mods.
- **Volume** général et par jeu, de 0 (coupé) à 200 %.
- **Langue de la console** vue par le jeu, générale et par jeu : celle du jeu (comme avant), anglais,
  français, allemand, italien, espagnol, japonais. Un jeu ne propose que les langues qu'il contient.
- **Interrupteurs pour les mods** : chaque mod installé a un interrupteur Actif / Inactif.
- **Jeux à plusieurs versions ou zones** (comme les Nintendogs) : une seule carte dans la grille, avec les
  jaquettes des autres versions empilées derrière, sans changer la taille de la carte. Sur la page du jeu,
  des onglets Version et Zone passent de l'une à l'autre et changent la jaquette ; la dernière ouverte est
  celle de la grille. Sans autre version ou zone, les onglets ne s'affichent pas mais leur place reste :
  la page a la même mise en page pour tous les jeux. Le nom d'une version vient du titre de la rom, ou de son nom
  de fichier quand le titre n'en dit rien (roms japonaises).
- **Caméra libre sur les modèles 3D** (fenêtre Assets, F6) : bouton « Caméra libre » sous l'aperçu.
  ZQSD (WASD en QWERTY) pour se déplacer, A / E (Q / E en QWERTY) pour monter et descendre, Maj pour aller
  4 fois plus vite, glisser pour regarder autour, molette pour la vitesse, Échap pour revenir à l'orbite.

### Runtime natif (source commune, `TOOLCHAIN` 19)

- Traducteur : les jeux à vraies exceptions C++ (Pokémon Dash, Les Sims 2) ne compilaient plus avec la source
  commune (`\&\&` écrit à la place de `&&`). Le code traduit des autres jeux ne change pas.
- Débogage, dans les modules instrumentés seulement : `--ringat <image>` donne les derniers appels à cette image,
  avec l'endroit d'où chacun vient ; `--watch` ne note plus que les valeurs non nulles.

- Le paquet des touches porte la vitesse (mot 14) et le volume (mot 15), et `--ds-lang` donne la langue de la
  console. Sans ces valeurs, le runtime fait exactement comme avant. Un jeu les reçoit quand son runtime suit
  la source commune (`runtime_sync.py`) ; avant, le launcher dit que la vitesse n'est pas encore gérée.
- À vitesse rapide, la musique garde son tempo : le son peut se décaler ou grésiller.
- Les six jeux natifs suivent cette source : Harvest Moon DS, Heroes of Mana, Tom et Jerry, Lego Star Wars II
  et Rayman passent à leur runtime v3, Pokémon Dash à son runtime v2. Vitesse, volume et langue y marchent donc
  en jeu.
- **Runtimes venus d'un dépôt de plusieurs jeux** : une entrée de l'index peut donner l'étiquette de sa release
  (`"tag": "heroes-of-mana/runtime-v4"`). Harvest Moon, Heroes of Mana, Pokémon Dash, Rayman et Tom et Jerry
  vivent maintenant dans liolu/All-nds-decomp-games, qui publie `<jeu>/runtime-v<n>` : leurs prochaines versions
  arriveront ainsi, sans autre mise à jour du launcher. Sans `"tag"`, rien ne change : les versions déjà
  installées et les anciens dépôts restent comme avant. `runtime_sync.py` accepte le dossier d'un jeu dans
  ce dépôt (`games/<L>/<jeu>`) et affiche l'étiquette et l'entrée de l'index à écrire.
- Une mise à jour du runtime se télécharge depuis le dépôt de l'index qui l'annonce, et non plus depuis celui
  de la version d'avant (un jeu qui change de dépôt).

### Changements

- Page GitHub : README en anglais (`README.md`) et en français (`README.fr.md`), avec un lien pour passer de l'un à
  l'autre en haut de chaque page.

- Page GitHub : nouveau README, avec des GIF du studio (dix jeux DS en natif, la bibliothèque, le jukebox, les
  modèles 3D de la fenêtre Assets) ; la documentation détaillée est rangée en sections repliables.

- Jeux natifs : la boîte à outils publiée contient le SDK des mods (`native/sdk`), dont le runtime a besoin. Sans lui,
  la boîte 22 téléchargée ne compilait aucun jeu (« nds_mod.h: No such file or directory »). Boîte 23.

- Jeux natifs : une boîte à outils `native-toolchain` posée à côté du launcher sans `index.json` (vieux paquets) n'est
  plus prise pour la bonne version. Elle compilait les recettes du jour avec le runtime de novembre : des jeux restaient
  figés au démarrage. Le launcher télécharge maintenant la boîte qu'attend l'index.

- Runtimes : les versions d'autres pays de Lego Star Wars II (Europe, Japon), Pokémon Dash (Europe, Japon, Corée) et
  Les Sims 2 (USA) prennent leur runtime dans leur dossier de liolu/All-nds-decomp-games (`<jeu>/runtime-v1`). Les
  releases attendues dans les dépôts de ces jeux n'avaient jamais été publiées : ces versions ne se téléchargeaient pas.

- La page de la zone du bas d'un jeu garde sa position quand elle se refait (réglages changés un par un).
