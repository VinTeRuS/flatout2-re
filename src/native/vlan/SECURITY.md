# vlan security review

Threat model: (a) anyone reading or writing the public MQTT topics, (b) a malicious room member,
(c) offline brute force of the room code from captured broker traffic, (d) replay and reordering,
(e) network attackers on the direct UDP path (spoofed sources).

Severity: C critical, H high, M medium, L low. Status: FIXED / MITIGATED / DECIDED / OPEN.

## Protocol as hardened (v2)

* Room code: 8 symbols from a 31 symbol alphabet (about 2^39.6). Stretched with Argon2id
  (16 MiB, 3 passes, 1 lane, fixed salt, about 50 ms on a desktop core, expected 100 to 200 ms on a
  phone) into a room key. The key only feeds BLAKE2b sub-keys (hello key, topic tag); the code
  never leaves the device. The broker topic is `fo2re/v2/<tag>/...` where tag = 8 bytes of a
  BLAKE2b sub-key.
* Key exchange: each member makes a fresh X25519 key pair per session. The id is
  `BLAKE2b(pk)[0..4] | 1`. Hello frames (join, wait, accept, deny, full) are sealed with the hello
  key (XChaCha20-Poly1305, random 24 byte nonce) and carry only public keys. Pairwise session keys:
  `BLAKE2b(key = roomKey, "fo2re/v2 session" | x25519 shared | pk_lo | pk_hi)`, 64 bytes split into
  two directional keys. The room key authenticates the exchange (only code holders can take part), the
  ephemeral secrets give forward secrecy.
* Session frames: `sender id(4) | counter(8) | XChaCha20-Poly1305(plain) | tag(16)`, header is AAD,
  nonce = counter, strictly increasing 64-bit send counter per direction, 64 packet replay window.
  Roster, candidates, pings, data and streams only ever travel inside session frames, so nothing
  about members is readable from recorded traffic, even after the code is later brute forced.
* Crypto is Monocypher 4.0.3 (third_party/monocypher, tarball hash verified against the published
  sha512 and blake2b). No hand written primitives remain.

## Findings

| # | Sev | Finding (original code) | Status |
|---|-----|-------------------------|--------|
| 1 | H | Room key derived with 4096 rounds of a bare ChaCha block: cheap offline brute force of a 40 bit code from any captured frame or the public topic tag. | FIXED Argon2id 16 MiB x 3. Cost per guess is about 50 ms desktop, so the full space is about 2^39.6 x 50 ms of single core time; GPUs are poor at the 16 MiB memory-hard step. Still a 40 bit secret: see "needs decision" / residual risks. |
| 2 | H | One shared key for the whole room: every recorded frame decryptable forever once the code is known (no forward secrecy); any member could forge frames "from" any other member and replay-window-poison them (counter jump). | FIXED per-session X25519, pairwise directional keys, sender authentication per member, windows live in each pairwise session. |
| 3 | H | Reflection: hole punching and pings were sent to any candidate endpoint taken from join/roster, including victims, loopback, link local, privileged ports; direct endpoint was learned from any authenticated packet (replay from spoofed source redirected our traffic). | FIXED candidates validated (no 0/8, 127/8, 169.254/16, multicast, ports under 1024), one endpoint belongs to one member, UDP only to IPs belonging to a current member (candidate or authenticated source with same IP), per-endpoint token bucket (4/s, burst 8) and global punch budget (300/s) for unverified endpoints, punching slows to every 10 s after 30 s. Pongs only go to the same IP. Packets are small and answered 1:1 (no amplification). |
| 4 | H | Join flood: unauthenticated or replayed JOINs consumed member slots (recorded JOIN replay needs no code). | FIXED a join only creates a pending entry (max 3 waiting), needs host approval, and the member slot is taken only after the applicant proves possession of its private key with a valid session frame. Replays of old hellos are harmless (ephemeral key, id-bound). New requests limited to 5 per 10 s, then 10 s back-off; hello processing limited to 100/s. |
| 5 | M | Unbounded or huge queues: MQTT inbox 3000 x 16 KiB, UDP socket queue by count only, stream ooo buffers, handles. | FIXED MQTT in 512 KiB / 512 msgs, out 1 MiB, payload cap 1500, topic cap; UDP socket queue 256 datagrams and 128 KiB; per-peer stream cap 12 (total 64), listener backlog 16, unaccepted passive streams die after 30 s; ooo 48 segments; per-peer rx token bucket 3000 pkt/s. Each overflow drops the new item. |
| 6 | M | CPU: AEAD attempted on every datagram from anyone. | FIXED unknown sender ids are dropped without crypto; datagrams from non-members share a 300 pkt/s budget; sources with 20 failures in 10 s are banned for 60 s (members are exempt, so spoofing a member IP cannot lock them out). |
| 7 | M | Signed/unsigned UB: `uint32_t(double)` of the uptime in milliseconds (UB after 49.7 days uptime), `nextHandle` int overflow, `nextEph` wrap handled but handle id reuse not checked. | FIXED 64-bit conversion, handle allocator that skips live ids and wraps. |
| 8 | M | Stream sequence compare `nxt < dataEnd` wrapped after 4 GiB per stream. | FIXED signed difference compare. |
| 9 | M | Concurrent `vlan_leave`/`vlan_host`/`vlan_join` from several threads could join the same std::thread twice and race resource teardown. | FIXED lifecycle recursive mutex; `vlan_leave` no longer unlocks a guard manually; resolver thread joined outside the state mutex. |
| 10 | M | MQTT client id was `fo2re-<member id>` and the id is visible in topic names: any stranger could connect with that client id and the broker kicks us off (targeted disconnect). | FIXED random client id unrelated to the member id. |
| 11 | M | MQTT messages from any topic were fed to the frame parser (a hostile broker could cross-feed). | FIXED only the own inbox (and for the host the join topic, hello frames only) are processed. |
| 12 | L | Silent fallback to zero bytes if getrandom/urandom failed (all-zero ids, nonces, stun txid). | FIXED random_bytes reports failure; start aborts. |
| 13 | L | STUN: any packet from a STUN IP with the right txid could overwrite our public endpoint at any time; accepted from any port. | FIXED accept only once (until a mapping is known), exact server ip:port, bounded retries (40), parser length-checked and fuzzed. |
| 14 | L | Secrets stayed in memory after leave. | FIXED sessions, secret key, room key wiped (Monocypher crypto_wipe) on reset and on peer destruction. |
| 15 | L | Roster parsing allowed duplicate endpoints / any ip 1..9; CPU: a hostile host could force repeated X25519. | FIXED ids must equal the hash of the key, unique ips and endpoints, roster rate limit 4/s. |
| 16 | I | Plain TCP MQTT (no TLS). A network observer sees the topic tag, member ids (hash of ephemeral keys), message sizes and timing, and the IPs of members connecting to the broker. A network attacker can drop or delay messages, not read or forge them. | OPEN residual: metadata only. TLS (8883) would need a TLS library on Android; not done. |
| 17 | I | Anyone holding the code is inside the trust boundary for the key exchange: a member who wins the race can answer a joiner as the "host" (the joiner has no host key to check), and a code holder can DoS joins by filling the pending slots. | MITIGATED joiner accepts only the first ACCEPT; host approval and the 4 character key fingerprint (shown on both sides, compare by voice) detect a man in the middle between joiner and real host only if the joiner sees the tag the host sees. OPEN: no host long-term key. |
| 18 | I | `vlan_leave` sleeps 150 ms to flush BYE; blocking call from UI thread. | OPEN (by design, short). |

Fuzzing: see the end of this file.

## Decisions taken (implemented)

1. Host approval of joins: `vlan_pending_joins()` / `vlan_approve(id, accept)`. A join request waits
   up to 60 s (then it is rejected), at most 3 wait at once. The joiner sees `waiting` in
   VlanStatus. Both sides show a 4 character fingerprint of the joiner's ephemeral key
   (`VlanStatus.tag` for the joiner, `VlanPendingJoin.tag` for the host).
2. The code stays 8 characters, backed by Argon2id, per-session X25519 and the join limits.
3. Kick: `vlan_kick(member_ip)`. The member is removed, its key is banned for the room's lifetime, the
   roster is re-sent, the kicked side gets `VLAN_KICKED` (best effort, three copies over relay and
   direct; if it never arrives the member times out). A re-key of the remaining members is not needed
   with pairwise keys: the kicked member only ever knew the keys of its own pairs, which are discarded
   with the peer entry, and cannot derive keys between other members (needs their private keys). A
   kicked player may try to join again with a new key pair; the request then needs host approval again
   (the host sees a new fingerprint), the ban cannot recognise a fresh key.

## Remaining risks / things to know

* A 40 bit code is the only secret that gates the key exchange. After approval is switched off or a
  careless approval, a code holder is a full member. Approval plus the fingerprint is the real gate.
* A malicious member can still flood (within its per-peer bucket) and fill streams (12 per peer).
* The host is trusted for the roster; a malicious host can put arbitrary endpoints (not
  loopback/multicast/low ports) into rosters; the damage is bounded by the punch rate limits above.
* Game protocols spoken over the virtual LAN (the game's own parsers) are outside this library.
* Timing: the AEAD and X25519 implementations are constant time (Monocypher); Argon2 is data
  independent (Argon2id is hybrid, first half data independent).

## Fuzzing

`make -C src/native/vlan fuzz` builds two libFuzzer targets (clang, address + undefined, no
recover): `fuzz_parse` (STUN, candidate lists, roster, MQTT framing) and `fuzz_frame` (the whole
receive path including hello, roster, streams, UDP delivery and timers; the AEAD tag check is
compiled out with `VLAN_FUZZ_NOAUTH` so inputs reach the parsers). `make asan` builds `vlan-test`
under address and undefined sanitizers. 
Run on 2026-12-09: fuzz_parse 59.1 M execs (180 s), fuzz_frame 163 k + 179 k execs (2 x 240 s,
coverage 846 edges / 2968 features), zero crashes, zero sanitizer reports. `vlan-test host` + `join`
(direct, `--relay`, kick, deny) pass under address + undefined sanitizers with no reports.
