# Wi-Fi on the 3DS (plan and status)

Goal: the DS games' wireless features over the 3DS's own Wi-Fi connection. The 3DS joins the access point (WPA2 or
anything else the console supports); the runtime never drives the DS wireless hardware (which knows only WEP and
open networks), so this also works for games without a DSi mode.

## Layers

| DS layer | What the game does | Here |
|---|---|---|
| WM (local wireless) | parent/child, data sharing, MP | `net.c`: WM_* replaced, the data go over TCP between two runtimes (`--net-port`, `--net-join`) |
| WM infrastructure (DCF) | scan for an access point, associate, send and receive data frames | to replace: one virtual access point; the game's frames go to a small NAT in the runtime |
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
| W3 | WM infrastructure functions (scan, connect, DCF) of Pokemon Black 2 and HeartGold located and replaced; the NAT (DHCP, DNS, TCP, UDP) over `os_tcp_*` and a new UDP pair; first target: the game's Wi-Fi connection test against a test server on the LAN | in progress |
| W4 | the servers: host names the game asks for (nas.nintendowifi.net, the GameSpy hosts, GTS) are rewritten by a table the user sets; the certificate check the game makes on the server, per game hook when the chosen server needs it | after W3 |

## Variables (W3/W4)

The servers are not built in: arguments in `args_<code>.txt` (one per line), so they can change without a new build.

- `--wfc-host <name>=<host>`: connect to `<host>` when the game resolves `<name>` (repeatable). Without it the game's
  own names are used.
- `--wfc-dns <address>`: optional DNS server for those lookups (default: the 3DS's own).

## Findings

- Pokemon Black 2 (IREO) carries DWC 5.3 for TwlSDK (`TWLDWC_5_3_PATCH1_SSLGDB4`) and libVCT 1.4.1 (voice chat);
  its online code sits in overlays.
- Pokemon Black 2's names listed "WM_Enable" at 0x0208714c, but that function is `strtod(s, NULL)` (atof), used by
  the online overlay 11: the wrong name is removed. Its WM library is Thumb code in the main program (API ids sent
  over PXI tag 10 from 0x020809a8), its WCM (scan, connect, DCF) is in overlay 11.
- The PC side of the local wireless tests (W2) is melonDS (owner's decision): W2 has to speak melonDS's local
  multiplayer protocol, not the runtime-to-runtime one of `net.c`.
- Official Nintendo Wi-Fi Connection servers are closed: W4 needs a replacement server, chosen by the user.
