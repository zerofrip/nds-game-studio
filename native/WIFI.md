# Wi-Fi on the 3DS (plan and status)

Goal: the DS games' wireless features over the 3DS's own Wi-Fi connection. The 3DS joins the access point (WPA2 or
anything else the console supports); the runtime never drives the DS wireless hardware (which knows only WEP and
open networks), so this also works for games without a DSi mode.

## Layers

| DS layer | What the game does | Here |
|---|---|---|
| WM (local wireless) | parent/child, data sharing, MP | `net.c`: WM_* replaced, the data go over TCP between two runtimes (`--net-port`, `--net-join`) |
| WM infrastructure (DCF) | scan for an access point, associate, send and receive data frames | `wfc.c`: one virtual access point; the game's frames go to a small NAT in the runtime |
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
| W2 | `net.c` (local wireless over TCP) usable on the 3DS: `--net-port` / `--net-join` in `args_<code>.txt` | code shared with the PC; a game-level test needs two runtimes (two consoles, or a console and the PC build): user operation |
| W3 | WM infrastructure functions (scan, connect, DCF) located and replaced; the NAT over `os_tcp_*`; first target: the game's Wi-Fi connection test against a test server on the LAN | Pokemon Black 2: done (ARP, DHCP, DNS, ICMP echo, TCP; checked on a New 3DS, below). Still to do: UDP (GameSpy matchmaking), HeartGold |
| W4 | the servers: host names the game asks for (nas.nintendowifi.net, the GameSpy hosts, GTS) are rewritten by a table the user sets; the certificate check the game makes on the server, per game hook when the chosen server needs it | after W3 |

## Variables (W3/W4)

The servers are not built in: arguments in `args_<code>.txt` (one per line), so they can change without a new build.

- `--wfc-host <name>=<host>[:<port>]`: connect to `<host>` (and `<port>`, default the game's) when the game resolves
  `<name>` (repeatable; `*.<domain>` covers the domain's sub-domains). Without it the game's own names are used:
  the 3DS resolves them.
- `--wfc-log`: log the WM calls and the router's work (DHCP, DNS, connections) in `log.txt`.
- `--wfc-dns <address>` (planned, not in W3): a DNS server of its own for those lookups.

## Findings

- Pokemon Black 2 (IREO) carries DWC 5.3 for TwlSDK (`TWLDWC_5_3_PATCH1_SSLGDB4`) and libVCT 1.4.1 (voice chat);
  its online code sits in overlays.
- Pokemon Black 2's names listed "WM_Enable" at 0x0208714c, but that function is `strtod(s, NULL)` (atof), used by
  the online overlay 11: the wrong name is removed. Its WM library is Thumb code in the main program (API ids sent
  over PXI tag 10 from 0x020809a8), its WCM (scan, connect, DCF) is in overlay 11.
- The PC side of the local wireless tests (W2) is melonDS (owner's decision): W2 has to speak melonDS's local
  multiplayer protocol, not the runtime-to-runtime one of `net.c`.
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
