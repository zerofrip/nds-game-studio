# Wi-Fi on the 3DS (plan and status)

Goal: the DS games' wireless features over the 3DS's own Wi-Fi connection. The 3DS joins the access point (WPA2 or
anything else the console supports); the runtime never drives the DS wireless hardware (which knows only WEP and
open networks), so this also works for games without a DSi mode.

## Layers

| DS layer | What the game does | Here |
|---|---|---|
| WM (local wireless) | parent/child, data sharing, MP | with `nds_wm_pxi` (HeartGold, Black, Black 2): the game's WM library stays, `wmsp.c` answers it as the ARM7 does and `lan.c` carries the radio frames over UDP in the format of melonDS's LAN games. Other games: `net.c`, WM_* replaced, the data go over TCP between two runtimes (`--net-port`, `--net-join`) |
| WM infrastructure (DCF) | scan for an access point, associate, send and receive data frames | `wfc.c`: one virtual access point; the game's frames go to a small NAT in the runtime |
| NWM (DSi mode) | the same, through the DSi's wireless library | `wfc.c`, `wfc_nwm_*`: the same access point and NAT (`DSI.md`) |
| WCM, SOC / CPS, SSL | association (WEP), DHCP, TCP/IP, DNS, SSL: all game code | unchanged: the game's own stack runs over the virtual access point |
| DWC (Nintendo Wi-Fi Connection) | login (HTTPS to nas), matchmaking (GameSpy), GTS | unchanged game code; the servers are chosen by a variable (below) |

Design choice (W3): the runtime replaces the link layer, not the game's sockets. Replacing SOC/CPS would also cut out
the game's SSL (it lives below the socket calls), and then the server would have to accept another TLS client. With
the link layer replaced, the game speaks to the server exactly as on a DS, which is what the replacement servers
support (melonDS does the same with libslirp). The NAT in the runtime answers DHCP and DNS (applying `--wfc-host`)
and carries the game's TCP and UDP over the platform's sockets.

## Stages

| Stage | Content | Status |
|---|---|---|
| W1 | `os_tcp_*` on the 3DS over soc:U (non-blocking, as `os_posix.c`); soc:U opened at the first use, closed by `os_exit` | done; checked on a New 3DS: connect, send and receive with a PC on the LAN |
| W2 | local wireless between the runtime and melonDS (or another runtime) over the LAN: `wmsp.c`, `lan.c` | HeartGold: a Colosseum single battle between a New 3DS and melonDS works, with the 3DS as LAN guest and as LAN host (below). Black and Black 2: a Union Room single battle to its end (below). Not tested: two consoles, more than two players, trades |
| W3 | WM infrastructure functions (scan, connect, DCF) located and replaced; the NAT over `os_tcp_*` and `os_udp_*`; first target: the game's Wi-Fi connection test against a test server on the LAN | Pokemon Black 2: done (ARP, DHCP, DNS, ICMP echo, TCP, UDP; checked on a New 3DS, below). HeartGold: done (its WM library is shared with the local wireless, below) |
| W4 | the servers: the owner chose Wiimmfi. Its DNS (`--wfc-dns`), and the game's host names and login URL rewritten in memory (`--wfc-text`) | Pokemon Black 2: login, GameSpy profile server and Mystery Gift work, from the menu to the gift and back to the title (below). HeartGold: login and Mystery Gift work the same way. Not tested yet: HeartGold's own online play, and play between two consoles (UDP between players) |

## Variables (W3/W4)

The servers are not built in: arguments in `args_<code>.txt` (one per line), so they can change without a new build.

- `--wfc-host <name>=<host>[:<port>]`: connect to `<host>` (and `<port>`, default the game's) when the game resolves
  `<name>` (repeatable; `*.<domain>` covers the domain's sub-domains). Without it the game's own names are used:
  the 3DS resolves them.
- `--wfc-log`: log the WM calls and the router's work (DHCP, DNS, connections) in `log.txt`.
- `--wfc-dns <a.b.c.d>[:<port>]`: the names `--wfc-host` does not cover are looked up at this DNS server (a
  replacement service's, as a DS user sets it in the connection settings), and the connections go to the address it
  gives. A name it does not know is resolved by the console's own DNS.
- `--wfc-text <from>=<to>` (repeatable, applied in order): in the game's strings in main memory, `<from>` becomes `<to>`
  (not longer than `<from>`). Applied when the wireless starts and at each name lookup, so overlays loaded later are
  covered.

Wiimmfi (owner's choice, values of 2026-12-30), in `args_IREO.txt` (Black 2), `args_IPKE.txt` (HeartGold) and
`args_IRBO.txt` (Black), the same values:

```
--wfc-dns
95.217.77.181
--wfc-text
https://nas.nintendowifi.net=http://nas.wiimmfi.de
--wfc-text
.gs.nintendowifi.net=.gs.wiimmfi.de
```

## Local wireless with melonDS (W2)

For a game with `nds_wm_pxi` in `patches.json`. Both sides run the same game on one LAN. Arguments in `args_<code>.txt`:

- `--wlan-join <a.b.c.d>[:<port>]`: join the LAN game hosted by melonDS at that address (melonDS: "Host LAN game").
- `--wlan-host [<port>]`: host the LAN game here (default port 7064). In melonDS join by address, with the 3DS's own: the 3DS
  does not announce its game, so it is not in melonDS's list.
- `--wlan-name <name>`: the player's name in melonDS's player list.
- `--wlan-mac <n>`: the last byte of the DS's MAC address, for two machines that would have the same one.
- `--wlan-log`: log the session, the WM commands, and every 10 seconds the radio's numbers.

Who hosts the LAN game and who is the parent in the game are independent. Without `--wlan-join` and `--wlan-host` nothing is
opened on the network, and the game finds nobody around it.

How it works:

- `wmsp.c` is the ARM7's wireless manager as the game's library sees it: commands and answers over PXI tag 10, the status
  block, scan, beacons, association, the MP exchange (poll, answers, acknowledgement) and its port queues. Data sharing and
  everything above is the game's own code. The access point of `wfc.c` is one more station in the scan, so the Nintendo Wi-Fi
  Connection works in the same build.
- `lan.c` is the network: the small part of ENet that a LAN game uses, melonDS's session messages, and the radio frames. It
  has its own thread, started when the game first switches the wireless on: melonDS waits at most 25 ms for a child's
  answer, so an answer cannot wait for the game.
- Times matter. An answer dated before the end of the poll on the air is dropped by melonDS, so it is dated with the poll's
  air time added. A poll that cannot be kept (the game is loading) gets an empty answer: the parent then sends its data again.
- When the game stands still (HeartGold does for about a second when the group's leader accepts a member), no radio frame
  leaves, where a DS's ARM7 goes on polling. A melonDS child then stands still too, waiting for its parent. That time is
  left out of the radio's clock (`radio_time`): otherwise the child is late by all of it afterwards and the link is lost.
- A melonDS child follows the parent's clock. When its emulation is slowed it falls behind for good, all of its answers come too
  late, and the game reports a communication error. So the parent's radio clock is held back to the child's
  (`clock_follow`).
- The answer to WM_MeasureChannel is the channel, then how busy it is. In the other order the game measured the first channel
  for ever.

Checked with HeartGold on a New 3DS and melonDS's core (its LAN code and a small front end without a window) on a PC, on
copies of a save, a Colosseum single battle:

| | New 3DS joins, melonDS leads | New 3DS hosts and leads, melonDS joins |
|---|---|---|
| Group, battle room, both players' movement | works | works |
| Battle | 2 turns, the same on both sides | 3 turns, the same on both sides |
| Speed of the game on the 3DS | 57 to 61 frames per second in most seconds | the same |
| Speed of melonDS | 45 to 59 frames per second | 50 to 56 frames per second |
| Polls the child did not answer in time | about 9 % | about 2 % |

Checked with Pokemon Black and Black 2 the same way (DS mode, on copies of a save), in the Union Room: both players see each
other, talk, one proposes a single battle, both choose their Pokemon, and the battle goes to its end with the same result on
both sides.

| | New 3DS joins the LAN game | New 3DS hosts the LAN game |
|---|---|---|
| Black | battle to the end; 10 minutes in the room before it without a loss | battle to the end |
| Black 2 | battle to the end | battle to the end |

Not checked: melonDS's own window (its "Host LAN game" and join dialogs), two consoles, more than two players, trades,
HeartGold's Union Room, the DSi mode builds' local wireless, Download Play.

When the 3DS loses its Wi-Fi during a game (tried by switching the wireless off for 30 seconds in Black's Union Room, then
on again):

- The game goes on; the other players are gone after a few seconds. Before, a call into the system's network services did not
  return, and the exit keys froze the console. `os_3ds.c` now reads the state of the connection from the page the system
  shares with every program, and makes no network call while it is not connected.
- Known limit: the connection did not come back while the game ran, also when asked for (ACU_ConnectAsync). After the exit
  the screen stayed black and the console had to be restarted; the log was complete by then (the runtime writes the save
  before it closes the log). Not known: whether a loss that is the access point's doing ends the same way.

## Findings

- Pokemon Black 2 (IREO) carries DWC 5.3 for TwlSDK (`TWLDWC_5_3_PATCH1_SSLGDB4`) and libVCT 1.4.1 (voice chat);
  its online code sits in overlays.
- Pokemon Black 2's names listed "WM_Enable" at 0x0208714c, but that function is `strtod(s, NULL)` (atof), used by
  the online overlay 11: the wrong name is removed. Its WM library is Thumb code in the main program (API ids sent
  over PXI tag 10 from 0x020809a8), its WCM (scan, connect, DCF) is in overlay 11.
- Official Nintendo Wi-Fi Connection servers are closed: W4 needs a replacement server, chosen by the user.
- Pokemon Black 2's NINTENDO WFC SETTINGS starts a separate program (`/dwc/utility.bin`, through a soft reset)
  that the runtime does not run. Instead `nds_wfc_profile` writes connection 1 into the emulated NVRAM (SSID
  `NDS-WFC`, open network, DHCP): the game's own connection list then accepts the virtual access point.
- The virtual access point (MAC 02:4E:32:43:00:01, router 10.0.77.1, the DS at 10.0.77.10, one fake address
  10.0.78.n per name the game resolves) answers every scan on the scanned channel. A scan answers after four
  images: answered at the next interrupt, the game started the next scan from the callback at every interrupt and
  its main thread no longer ran (the screen stopped at the first letter of "Connecting...").
- The game's network threads take their host stacks from a heap that is nearly full (`nds_thread_stack` 256 KB):
  `wfc.c` keeps its buffers small (6 connections, 4 KB each from the server, 16 received frames).
- Checked on a New 3DS (Pokemon Black 2, Mystery Gift, GET VIA NINTENDO WFC, on a copy of the save): the game
  associates, gets its address by DHCP, resolves `conntest.nintendowifi.net` and sends its HTTP request to the
  test server on the LAN (`--wfc-host *.nintendowifi.net=<PC>:8080`), then opens the HTTPS login to
  `nas.nintendowifi.net`; with no login server it disconnects cleanly and shows "Communication error.".
- Wiimmfi (W4): its HTTPS servers refuse the DS's SSL 3.0 and RC4 (handshake failure), so the login has to go over
  plain HTTP to `nas.wiimmfi.de`, which Wiimmfi serves too (checked). Its DNS (95.217.77.181) answers
  `conntest.nintendowifi.net` (there is no `conntest.wiimmfi.de`) but not `*.available.gs.nintendowifi.net`, hence the
  `.gs.` rewrite; the `*.gs.wiimmfi.de` names also resolve through the public DNS. For Pokemon Black 2's Mystery Gift,
  Wiimmfi's login answer points to another service's host, which only the public DNS knows: hence the fallback of
  `--wfc-dns`.
- Checked on a New 3DS (Pokemon Black 2, Mystery Gift, GET VIA NINTENDO WFC, on a copy of the save, Wiimmfi): login
  (`Wi-Fi User Information ... saved`), the availability check (UDP), the GameSpy profile server (TCP 29900), and the
  gifts themselves (Genesect, Keldeo and a third one, received and saved in the copy).
- The Wonder Card viewer (shown after a gift, and in the card album, offline too) has a bug of the game: at 0x021BCC24
  it passes a palette's colors where the palette's header is expected, and two colors become the source address of a
  DMA (0x14CE7ED9 for Genesect, another one for each Pokemon). The right colors are written just after, so a DS shows
  nothing; the runtime stopped there. `nds_dma_bus`: such a DMA reads zeros.
- After a gift the game restarts the console (OS_ResetSystem) to go back to its title. `nds_soft_reset`: on the 3DS the
  runtime writes the save and has the loader start the same 3dsx again (about 10 seconds); before, the screen stayed
  white. Not on the PC and the Mac.
- The game writes its Nintendo Wi-Fi Connection user ID into the NVRAM. With `nds_wfc_profile` the runtime keeps the
  NVRAM's Wi-Fi part (0x3F000-0x3FDFF) in `<save>.wfc` next to the save; without it each start was a new console and
  the game asked to replace the user information in its save (which would lose its friend list).
- Online, Pokemon Black 2 has about 15 threads; with 256 KB host stacks its heap ran out (`pile impossible`). The
  deepest of them used 5.6 KB (measured on the console), so `nds_thread_stack` was made
  128 KB. With its own WM library kept (`nds_wm_pxi`) the heap ran out again, at the second connection to the gift's server:
  64 KB for Black 2 now.

### HeartGold (IPKE)

- NitroSDK: one WM library (0x020de248-0x020e0e94) serves the local wireless and the infrastructure connection. It is not
  replaced any more: `nds_wm_pxi` answers it at the ARM7's side (`wmsp.c`), for both.
- The main menu itself listens for local gifts at each start, through the local wireless: without a complete
  answer (WM_Initialize, WM_SetPortCallback) it waited forever.
- Before going online the game asks the ARM7 for the wireless video memory (WVR, PXI tag 15) and waits:
  `nds_wvr` answers it.
- `nds_irq_mode`: OS_Sleep's alarm lives on the sleeping thread's stack. Without the processor's interrupt mode in the
  handler, the thread it wakes ran before the handler ended and reused that stack; the handler then put the dead alarm
  back in the alarm list, and the list's links overwrote the DHCP transaction number: every offer was refused.
- Its threads are created again for each connection: `nds_thread_stack` 128 KB and `nds_stack_reuse`
  (with 1 MB each the memory ran out just after DHCP).
- The WM association handler's switch checks its upper bound first (`cmp #N; bgt; cmp #0; addge pc`): `arm2c.py` reads it
  under `switch_more_bounds`.
- Checked on a New 3DS on a copy of the save, with Wiimmfi: login, gift list, the gift received and saved, the Wonder
  Card, the restart (`nds_soft_reset`) back to the title and the main menu. The gift's server is reached over the game's
  own SSL (port 443).
- Also checked: GET VIA WIRELESS (it searches, finds nothing and goes back to its menu), and the saved game in the field
  at full speed. Not checked: GET FROM A FRIEND and the game's own online play (trades, battles).
