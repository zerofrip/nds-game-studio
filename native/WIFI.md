# Wi-Fi on the 3DS (plan and status)

Goal: the DS games' wireless features over the 3DS's own Wi-Fi connection. The 3DS joins the access point (WPA2 or
anything else the console supports); the runtime never drives the DS wireless hardware (which knows only WEP and
open networks), so this also works for games without a DSi mode.

## Layers

| DS layer | What the game does | Here |
|---|---|---|
| WM (local wireless) | parent/child, data sharing, MP | `net.c`: WM_* replaced, the data go over TCP between two runtimes (`--net-port`, `--net-join`) |
| WCM (access point) | scan, associate (WEP), DHCP | to replace: "connected" at once, the 3DS is already on the network |
| SOC / CPS (TCP/IP in the game) | sockets, DNS | to replace: SOC_* on the platform's TCP/UDP (`os_tcp_*`, soc:U on the 3DS) |
| DWC (Nintendo Wi-Fi Connection) | login (HTTPS to nas), matchmaking (GameSpy), GTS | game code as it is, over the replaced sockets; the servers are chosen by a variable (below) |

## Stages

| Stage | Content | Status |
|---|---|---|
| W1 | `os_tcp_*` on the 3DS over soc:U (non-blocking, as `os_posix.c`); soc:U opened at the first use, closed by `os_exit` | done; checked on a New 3DS: connect, send and receive with a PC on the LAN |
| W2 | `net.c` (local wireless over TCP) usable on the 3DS: `--net-port` / `--net-join` in `args_<code>.txt` | code shared with the PC; a game-level test needs two runtimes (two consoles, or a console and the PC build): user operation |
| W3 | SOC_* / WCM_* of Pokemon Black 2 and HeartGold located and replaced (per game, `patches.json` "names") | next |
| W4 | the servers: host names the game asks for (nas.nintendowifi.net, the GameSpy hosts, GTS) are rewritten by a table the user sets; the certificate check the game makes on the server, per game hook when the chosen server needs it | after W3 |

## Variables (W3/W4)

The servers are not built in: arguments in `args_<code>.txt` (one per line), so they can change without a new build.

- `--wfc-host <name>=<host>`: connect to `<host>` when the game resolves `<name>` (repeatable). Without it the game's
  own names are used.
- `--wfc-dns <address>`: optional DNS server for those lookups (default: the 3DS's own).

## Findings

- Pokemon Black 2 (IREO) carries DWC 5.3 for TwlSDK (`TWLDWC_5_3_PATCH1_SSLGDB4`) and libVCT 1.4.1 (voice chat);
  its online code sits in overlays.
- The game's SSL may sit below the SOC calls (CPS). If so, replacing SOC_* also replaces the SSL layer, and the
  runtime must speak TLS itself (sslc on the 3DS) or reach a server that accepts plain HTTP. To be settled in W3.
- Official Nintendo Wi-Fi Connection servers are closed: W4 needs a replacement server, chosen by the user.
