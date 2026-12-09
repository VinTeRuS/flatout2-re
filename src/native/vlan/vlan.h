// vlan: accountless virtual LAN. Players meet by a short room code (public MQTT broker
// for signalling), connect peer to peer (STUN + UDP hole punching, fallback relay through
// the broker) and get virtual IPv4 addresses 10.77.0.x (host = 10.77.0.1).
// All calls are thread-safe and never throw. Return value conventions for I/O calls:
// >=0 success, VLAN_WOULDBLOCK (-1) nothing to do now, VLAN_ERROR (-2) failure/closed.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

enum { VLAN_WOULDBLOCK = -1, VLAN_ERROR = -2 };
enum { VLAN_MAX_MEMBERS = 8, VLAN_MAX_UDP = 1200 };
enum VlanState { VLAN_IDLE = 0, VLAN_CONNECTING, VLAN_CONNECTED, VLAN_FAILED, VLAN_KICKED };
enum VlanPath { VLAN_PATH_NONE = 0, VLAN_PATH_DIRECT, VLAN_PATH_RELAY };
enum { VLAN_READ = 1, VLAN_WRITE = 2, VLAN_ERR = 4 };
enum VlanStreamState { VLAN_S_CONNECTING = 0, VLAN_S_OPEN, VLAN_S_CLOSED };

struct VlanMember { uint32_t ip; int is_self; int path; int rtt_ms; };   // ip: host order
// tag: our own 4 character key fingerprint; the host sees the same tag next to a join request, so the
// two players can compare it out of band. waiting: joiner is waiting for the host to approve.
struct VlanStatus { VlanState state; int members; uint32_t self_ip; int is_host; char info[96]; char tag[8]; int waiting; };
struct VlanPendingJoin { uint32_t id; char tag[8]; };

// Room lifecycle. host: returns at once with a code ("XXXX-XXXX"); state turns CONNECTED
// when the broker is reachable. join: state turns CONNECTED when the host accepted us.
// force_relay (test aid): never use direct UDP, everything goes through the broker.
void vlan_set_force_relay(bool on);
bool vlan_host(std::string* code_out);
bool vlan_join(const std::string& code);
void vlan_leave();
VlanStatus vlan_status();

// Host moderation. A join does not admit anyone until the host app approves it (60 s timeout =
// rejected, at most 3 requests wait at the same time). A kicked member is banned for the lifetime of
// the room and its side turns VLAN_KICKED.
int vlan_pending_joins(VlanPendingJoin* out, int cap);   // returns count (host only)
bool vlan_approve(uint32_t id, bool accept);
bool vlan_kick(uint32_t member_ip);                      // member virtual ip (host order)
uint32_t vlan_self_ip();                              // 0 when not connected
int vlan_members(VlanMember* out, int cap);           // returns count (self included)
bool vlan_wait(int timeout_ms);                       // blocks until any event (rx, state change); false on timeout
uint32_t vlan_ready(int handle);                      // VLAN_READ | VLAN_WRITE | VLAN_ERR bit mask
void vlan_close(int handle);                          // udp socket, listener or stream

// UDP. dst 10.77.255.255 or 255.255.255.255 = broadcast to every other member.
int vlan_udp_bind(uint16_t port);                     // handle or VLAN_ERROR (port 0 = ephemeral)
int vlan_udp_sendto(int h, uint32_t dst_ip, uint16_t dst_port, const void* data, size_t len);
int vlan_udp_recvfrom(int h, void* buf, size_t cap, uint32_t* src_ip, uint16_t* src_port);

// Reliable streams (TCP-like). Handles come from the same space as UDP handles.
int vlan_tcp_listen(uint16_t port);
int vlan_tcp_accept(int listener, uint32_t* src_ip, uint16_t* src_port);   // handle or WOULDBLOCK
int vlan_tcp_connect(uint32_t dst_ip, uint16_t dst_port);                  // non-blocking; poll vlan_stream_state
VlanStreamState vlan_stream_state(int h);
int vlan_tcp_send(int h, const void* data, size_t len);                    // bytes accepted
int vlan_tcp_recv(int h, void* buf, size_t cap);                           // bytes, 0 = EOF
int vlan_stream_peer(int h, uint32_t* ip, uint16_t* port);

// Built-in self test of the crypto primitives (RFC 8439 vectors). 0 = ok.
int vlan_selftest();
