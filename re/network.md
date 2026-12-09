# FlatOut 2 LAN multiplayer: network usage

Measured on the native host (two instances on one machine, host + client, 2 players, lobby and a race) plus static
analysis of FlatOut2.exe (image base 0x400000). Trace: run with `FO2RE_TRACE_NET=1` (log lines `net: ...` in
fo2-native.log). 3+ players were not tested.

## Summary

- LAN play is UDP only. No TCP, no multicast. Two UDP sockets, both bound to 0.0.0.0.
- Ports come from `Savegame/options.cfg`: `Settings.Network.Port = 23756` (game traffic, unicast) and
  `Settings.Network.BroadcastPort = 23757` (discovery, the only socket with SO_BROADCAST). Both are configurable.
- Discovery uses limited broadcast `255.255.255.255:BroadcastPort`, not the subnet-directed broadcast.
- All sends/receives go through overlapped `WSASendTo` / `WSARecvFrom` + event waits (ws2_32 IAT 0x65238c/0x652390),
  not plain sendto/recvfrom. The plain `sendto` (0x5037b3) and `recvfrom` (0x5033f6) wrappers belong to the GameSpy
  online code and are never used in LAN mode.

## Winsock calls in LAN mode (host and client are identical until a session is picked)

1. `GetAdaptersInfo` (via thunk 0x64a210, callers 0x502940 / 0x5029a0). Only the MAC of the first type-6 adapter is
   read; it becomes the machine/player id (see "Things that break"). No IP is taken from it. `GetIpAddrTable` unused.
2. Own address list, function 0x502640 area: for up to 4 entries `gethostname()` + `gethostbyname(name)`; every
   returned IPv4 address except `127.0.0.1` is kept (with the configured Port, `[0x69c310]`). The command line can
   override this: `-private_addr` and `-public_addr` (strings at 0x676474 and just after, parsed with
   `WSAStringToAddressA` as `a.b.c.d[:port]`). Untested whether the exe actually receives them in our host.
3. Menu "LAN > Join / Host" (`StartNetwork` 0x4e2162, `StartSearchLanSessions`, `CreateLanSession`): creates
   `socket(AF_INET, SOCK_DGRAM, 0)` twice, sets `SO_BROADCAST` (opt 0x20, level 0xffff) on the second one only
   (code at 0x4e4277), `ioctlsocket(FIONBIO)` on both, `bind(0.0.0.0:Port)` and `bind(0.0.0.0:BroadcastPort)`.
   Observed: `bind(0.0.0.0:23756)`, `bind(0.0.0.0:23757)`. Nothing else (no connect/listen/accept, no getsockname).
4. Both sockets get one outstanding `WSARecvFrom` each (2048-byte buffer, OVERLAPPED with its own event). A worker
   thread calls `WSAWaitForMultipleEvents` (timeout 20 ms or 0, plus a wake-up event) and `WSAGetOverlappedResult`,
   then re-posts the receive. A send is `WSASendTo` with one WSABUF; it completes synchronously.
5. Not used in LAN mode: GameSpy natneg (strings `natneg1/2.gamespy.com`), QR/master server (`...available.gamespy.com`
   is resolved only from the "Online" menu entry), TCP client at 0x4dcf80.

Socket layer in the host (src/native/winext.cpp): WSASendTo = immediate sendto; WSARecvFrom = non-blocking
recvfrom, parked as pending when empty; WSAWaitForMultipleEvents polls pending sockets and signals their events.
GetAdaptersInfo (misc.cpp) returns one Ethernet adapter, MAC from `FO2RE_MAC=aa:bb:..` or derived from the host name.
Test aid: `FO2RE_NET_REUSE=1` sets SO_REUSEADDR on UDP sockets (two instances on one machine need different `Port`
values in their own Savegame/options.cfg; keep the same BroadcastPort).

## Discovery flow

- Client (Join Game) broadcasts a 36-byte query from the BroadcastPort socket to `255.255.255.255:BroadcastPort`,
  repeated about every 1-2 s while the "Found games" screen is open (5 queries seen in ~10 s).
- Host answers with a 93-byte datagram, also as a **broadcast** `255.255.255.255:BroadcastPort` (not unicast to the
  asker), from its BroadcastPort socket. It contains the session data shown in the browser (name, track, players
  1/8, car/damage settings) and, judging by what follows, the host address and Port.
- The client then sends its unicast traffic to `hostIP:Port` (it used 23756 although its own Port was 23758, so the
  host Port is advertised in the reply). Replies come from the host's Port socket back to the client's source
  IP:port, so the client's own Port socket address is learned from the UDP source.
- Hosts also receive their own broadcast replies on loopback-capable stacks; harmless.

Packet format common to all datagrams (little endian): `u16 len` (= datagram size - 2), `u32 sender id`,
`u32 receiver id` (0 in broadcasts), magic `"FO14"` (46 4f 31 34), `u32 timestamp (ms)`, `u8 0`, `u8 flags/seq`...
Unicast packets carry a sequence byte that the peer echoes (reliable layer with acks).
The join request (109 bytes) contains the client's own IPv4 address (`c0a8016b` = 192.168.1.107 in the test),
i.e. the address list from `gethostbyname(gethostname())`, as a private address.

## In-game traffic (2 players, race at the start grid and driving)

- UDP only, unicast between the two Port sockets (`hostIP:Port` <-> `clientIP:clientPort`). No broadcast after
  discovery. The BroadcastPort socket stays idle.
- About 33 datagrams per second per direction (a ~30 Hz tick; the lobby shows the same rate, mostly 42-byte
  packets). Race: sizes 22 (ack), 42, 78, 98 (most common), 101-123, max seen 156 bytes. Average ~94 bytes,
  roughly 3 KB/s per direction. Receive buffer is 2048 bytes, so anything up to 2 KB must be carried intact
  (no fragmentation expected; keep MTU >= 1500 on the tunnel).
- Topology with 2 players is direct host <-> client. Packets carry both sender and receiver id, so more than two
  players are expected to be routable as a mesh (client-to-client), but this was not tested; the tunnel must
  allow any peer to reach any other peer's Port unicast.

## Things that break behind a virtual 10.77.x.y LAN

1. **Own IP**: the game learns its own IP only from `gethostbyname(gethostname())`. On the host that call is a
   plain getaddrinfo(hostname) returning the first IPv4. On Android the host name resolves to 127.0.0.1 or nothing,
   which the game discards (`127.0.0.1` filtered), so the address the game advertises (join request, probably the
   session reply) would be empty/wrong. The host layer should answer `gethostbyname(<own hostname>)` with the vlan
   address (10.77.x.y), and ideally return the full list. `-private_addr` / `-public_addr` are another route.
2. **Broadcast**: sends go to `255.255.255.255`; the host's `sendto` must be intercepted (or the socket bound to the
   vlan interface) and carried to every peer's BroadcastPort. Both the query and the reply are broadcasts, so
   the host side must also receive broadcasts from peers. Source IPs of received packets must be the peer's
   10.77.x.y address: the client keeps the UDP source address for replies.
3. **Machine id = MAC**: the packet header ids derive from the first adapter's MAC. With `GetAdaptersInfo` returning
   no adapter (old stub) or identical MACs (two copies of the same install/MAC), host and client ignore each other
   (join request got no answer, "game session is no longer available"). Each device needs a distinct MAC;
   now generated per host name or from `FO2RE_MAC`. On Android derive it from a persistent random id or the vlan
   address (e.g. `02:4f:0a:4d:x:y` from 10.77.x.y).
4. No `192.168` or netmask checks, no GetAdaptersInfo IP use, no subnet-directed broadcast calculation were found.
   GameSpy natneg is not involved in LAN mode. Ports 23756/23757 are not hard-coded; they are read from options.cfg
   (defaults as shown), so a tunnel may remap them per player if needed (both ends must agree on BroadcastPort).
5. Timing: the receive worker wakes every <= 20 ms; the tunnel's added latency/jitter directly shows up in the
   ~30 Hz stream.

## Online rooms (virtual LAN) in the host

While a room is connected (vlan state CONNECTED, src/native/vlan) the game's UDP sockets go through the vlan
(winext.cpp). The decision is lazy and per operation: `bind` on a UDP socket records the port; if the room is up it
becomes a `vlan_udp_bind` handle (the real port is not taken), if not it is a real bind and the socket switches to
the vlan on its next send/receive once a room comes up. So the order "open room / enter the game's LAN menu" does
not matter. Without a room everything stays on real sockets. Sends to 10.77.x.y or 255.255.255.255 use
`vlan_udp_sendto` (anything else: WSAENETUNREACH); receives come from `vlan_udp_recvfrom` with the real 10.77.x.y
source. Waiting: overlapped receives and `select` check `vlan_ready` and block in `vlan_wait` in <= 5 ms slices
(no spin; the slice keeps events set by other threads responsive). `gethostname` returns "fo2re-room" and
`gethostbyname` of it (or the real own name) returns the vlan address while a room is up. The MAC for GetAdaptersInfo
is random, made once and kept in `fo2re.mac` next to fo2re.ini (FO2RE_MAC overrides). Desktop test hooks:
FO2RE_ROOM_HOST=1 (+ FO2RE_ROOM_AUTOAPPROVE=1), FO2RE_ROOM_JOIN=CODE; second instance: `INST=2 tools/dbg.sh ...`
(native_run2 + a game2 tree, see tools/dbg.sh).
