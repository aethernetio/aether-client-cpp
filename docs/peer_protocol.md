# Native peer transport

`Client::ConfigurePeer()` enables LAN discovery and authenticated direct IPv4
connections. Explicit endpoints race UDP and TCP when both are compiled. LAN
peers advertise which sockets they have opened. `P2pStream`, `P2pSafeStream`
and `P2pAdaptiveDatagramStream` share the native peer transport.

## Configuration and use

```cpp
ae::PeerSettings peers;
peers.app_id = app_id;                 // Shared by instances of this application.
peers.services = {{storage_service_id, 1}};
peers.discovery = true;
peers.discovery_port = 46000;          // Common discovery port for the application.
peers.listen_port = 0;                 // OS-selected port per local interface.
peers.direct_peers = {{remote_uid, {remote_ipv4, remote_port}}};
client->ConfigurePeer(peers);

ae::StreamDefinition control;
control.id = 10;                       // Same logical ID at both endpoints.
control.name = "control";
control.destination = remote_uid;
control.service = {storage_service_id, 1};
control.routing = ae::StreamRoutePolicy{true, true, true, true};
ae::StreamDefinition files;
files.id = 11;
files.name = "files";
files.delivery = ae::StreamDelivery::kReliable;
control.children.push_back(files);
client->ConfigureStreams({control});
client->streams().Find(11)->Write({1, 2, 3});
```

Subscribe to the normal stream data/update events and retain their `Subscription`
objects. An application can instead continue using the original flat stream API
(logical ID zero). Unknown incoming stream IDs use the existing manager's
`new_port_event()` acceptance path. A port binds `(remote UID, stream ID)` to a
service ID/version; a conflicting service is rejected. Discovery and service
advertisements describe capabilities, not authorization to read or write storage.
The application must enforce permissions for its service.

`StreamHierarchy` owns `HierarchicalStream` nodes. Each node delegates to an
existing base stream. Children inherit an omitted destination, routing policy and
service from their parent, but have independent logical IDs, delivery state and
traffic counters. The parent itself can carry data. IDs must be nonzero and unique
within a client's hierarchy; a hierarchy has at most 64 nodes and depth 16.
Explicit routing replaces the entire inherited routing policy. Reliability is
selected per node. Set `layers` in network-to-application order. Both
endpoints configure the same stack for a logical stream ID.

```cpp
using Layer = ae::StreamLayer;

ae::StreamDefinition commands;
commands.id = 13;
commands.layers = {Layer::kP2p, Layer::kAdaptive, Layer::kSafe};
commands.adaptive = ae::StreamAdaptivePolicy{};
commands.adaptive->latency_target = std::chrono::milliseconds{200};

auto urgent = commands;
urgent.id = 14;
urgent.layers = {Layer::kP2p, Layer::kAdaptive, Layer::kRepeated, Layer::kSafe};
urgent.repetition = ae::StreamRepeatPolicy{std::chrono::milliseconds{150}, 3};
control.children.push_back(commands);
control.children.push_back(urgent);
client->ConfigureStreams({control});
```

P2P is the base. Adaptive is optional and required for Repeated. SafeStream
is optional and sits at the application edge. Thus the same Repeated layer
can be used with or without ordered reliable delivery. The repetition budget
defaults to the node's effective Adaptive latency target. The attempt limit
includes the original send. Each node owns its own layer state.

An empty `layers` list uses the existing `delivery` value. Saved versions 0
and 1 load through this mapping. New stacks and repetition policies persist
in Client storage version 2.

An optional `adaptive` policy configures each adaptive node's loss/latency
targets, rate bounds, feedback timings and queue/in-flight limits. These are
adaptation goals, not network guarantees. Omitted policies inherit from the
parent, including through non-adaptive nodes. An explicit policy replaces the
whole inherited policy; it does not merge individual fields. A root without a
policy uses the normal `adaptive_datagram::Config` defaults.

```cpp
ae::StreamDefinition video;
video.id = 12;
video.delivery = ae::StreamDelivery::kAdaptiveDatagram;
video.adaptive = ae::StreamAdaptivePolicy{};
video.adaptive->max_loss_per_mille = 100;  // 10% adaptation target.
video.adaptive->latency_target = std::chrono::milliseconds{200};
video.adaptive->initial_rate_bytes_per_second = 64000;
video.adaptive->max_rate_bytes_per_second = 2000000;
control.children.push_back(video);
client->ConfigureStreams({control});
auto const& effective = client->streams().Find(12)->adaptive_policy();
```

Sibling streams can have different policies while sharing a UDP route and the
client send queue. The parent does not impose a shared bandwidth quota. Invalid
policies are rejected before constructing any replacement nodes, so a failed
`ConfigureStreams()` retains the previous hierarchy. Builds excluding adaptive
datagrams reject explicit adaptive policies as well as adaptive delivery.

Version 0 stream definitions receive the default Adaptive policy. Adaptive measures the peer clock offset and
its uncertainty on the active route. Both peers need SDK support for this
exchange. The first payload can leave during calibration. A route change
triggers a fresh measurement. Applications can read `peer_clock_estimate()`
for the local-minus-peer offset, error bound and time of measurement.
These measurements and live controller state last for the session. Both
endpoints must agree on logical stream IDs and delivery protocol. Each
direction can use its own sending targets.

Native peer sessions require IPv4 UDP and a configured Sodium or Hydrogen
crypto profile on Windows, Linux (including Android), or macOS. Direct TCP
also requires `AE_SUPPORT_TCP`. Use the CMake `USER_CONFIG` header to configure
`AE_SUPPORT_P2P`, `AE_SUPPORT_LAN`, `AE_SUPPORT_DIRECT_IP`, and
`AE_SUPPORT_HOLE_PUNCH`. `AE_LAN_DISCOVERY_PORT` and `AE_LAN_LISTEN_PORT`
set the default ports.

## Discovery, routes and recovery

Discovery uses IPv4 multicast `239.255.46.1`, with TTL 1, every two seconds on
every active local IPv4 address. The shared discovery listener joins each local
interface. The announcement contains crypto profile, AppId, a
random runtime instance token, listening port and service ID/version list. It
contains no client UID or client signing key. Clients with a different AppId or
crypto profile are ignored. Both applications must support a common compiled
crypto profile; the transport does not negotiate between Sodium and Hydrogen.

The registry separates anonymous, untrusted `candidates()` from authenticated
`clients()`. An authenticated client's services are refreshed through encrypted
probes. `changed_event()` announces discovery, authentication, health and probe
updates. Candidate advertisements expire after eight seconds; the runtime registry
also retains a bounded history of disconnected authenticated paths for statistics.

Each explicit endpoint and observed LAN endpoint is tried from every
compatible (IPv4 address, interface index) pair. Loopback uses a loopback
source. TCP and UDP use the same numeric listen port on a given interface.
When two interfaces have the same address, the first uses the configured port
and the additional listener advertises a distinct port. Legacy peers still
receive the original discovery advertisement (method 3). The supplementary
advertisement (method 10) includes the remote interface index and whether a
TCP listener opened there. Both announcements contain the same runtime nonce.
TCP echoes the LAN nonce in its first frame (method 11). The signed handshake
transcript binds the TCP carrier and discovery scope. It uses the same identity
certificate, expected UID when specified, encryption and bidirectional key
confirmation as UDP. TCP wraps each peer record with the SDK's `PacketSize`
prefix and accepts split or coalesced frames up to 1400 bytes.

`listen_interfaces()` reports bound endpoints, OS interface indices and
whether the kernel accepted the interface selector for each carrier.
`PeerPath::local_interface_index` and `interface_pinned` identify the
selected local interface and pin status on an authenticated session.
`advertised_remote_interface_index` records a LAN peer's claim and stays zero
for explicit endpoints and rendezvous. Multicast joins and announcements use
the OS interface index.

Windows selects IPv4 unicast egress with `IP_UNICAST_IF`. Apple uses
`IP_BOUND_IF`. Linux and Android try `SO_BINDTODEVICE` on the new socket.
Their unconnected UDP sockets can also use `IP_UNICAST_IF`. A unique local
address retains its explicit source bind when the OS rejects an interface
selector, and reports `interface_pinned=false`. An overlapping address requires
a successful selector for that carrier. The next interface scan retries failed
listeners. These operations run with the caller's existing privileges.
[Windows socket options](https://learn.microsoft.com/en-us/windows/win32/winsock/ipproto-ip-socket-options) ·
[Apple interface binding](https://github.com/apple-oss-distributions/mDNSResponder/blob/main/mDNSPosix/mDNSPosix.c) ·
[Linux socket device binding](https://github.com/torvalds/linux/blob/master/net/core/sock.c) ·
[Linux TCP route selection](https://github.com/torvalds/linux/blob/master/net/ipv4/tcp_ipv4.c).

Every path has an independent session, local/remote address and port, protocol
and health record in `PeerRegistry`. The first authenticated, usable carrier
can deliver. Once UDP has returned a valid probe it takes precedence within a
stream's allowed route set. With scheduled probes compiled out, both sides'
handshake confirmations provide the initial proof. UDP-only sends select a UDP
carrier. Among candidates with the same protocol, priority is LAN, explicit
direct IP, then rendezvous.

Reciprocal UDP dials can authenticate two sessions on the same socket pair.
Among sessions of the same route priority on that pair, the sender keeps its
active session while it is usable. If several are available at initial selection,
the lowest session ID breaks the tie. Each set of allowed routes selects its
own session. Both sessions can receive data and return receipts on ingress.
An unavailable session can be replaced immediately and the replacement earns
its own delivery receipts.

A stream permitting relay and direct transport starts relay lookup and direct
discovery concurrently. When the relay is writable and the frame fits, it
submits the relay copy first, then the direct copy with the same delivery ID.
A saturated relay mirror (three pending writes per stream), unavailable relay,
or oversized relay frame allows the direct write to proceed. The common receive
window delivers each ID once. The sender moves payload traffic to direct after
three distinct data receipts for its current authenticated direct session. It
ignores duplicate receipts, late receipts for replaced samples and receipts
from earlier sessions. Legacy peers can read the data frame and continue to
receive mirrored delivery while the relay is writable.

A change or hard failure of the direct path re-enables relay delivery and starts
proof for the new session. Temporary send backpressure on a confirmed direct
path waits for direct capacity. With `keep_backup_channels=true` the destination
relay stays connected and idle after promotion. With it disabled the stream
lets outstanding relay writes finish and releases that destination connection.
The client's own cloud listener and control connection have independent lifetimes.

Within a route class, measured RTT selects the path initially. After eight probe
outcomes the score is `RTT / max(0.05, 1 - recent loss)`, using the last 16 outcomes.
While an active UDP path is usable, a different socket pair of the same priority
must score over 10% better and retain that advantage through a fresh successful
probe on the challenger. Writes continue on the active path during comparison.
Probes use the existing `ae::Ping` lifecycle and user-configured RX timings.
Confirmed schedules and the user's offline timeout determine presence; there is
no independent one-second/four-second timer. See [client_presence.md](client_presence.md).
RTT and jitter use moving averages. An immediate UDP send failure tries another authenticated path in the
same write, then permits the cloud fallback. A silent blackout is detected by
probes; raw datagrams already accepted by the OS may be lost. Existing reliable
streams perform their own retransmission and can continue over the next route.
No successful OS send is presented as an end-to-end delivery acknowledgement.

Configured endpoints and endpoints passed to `PeerTransport::Connect` are
retried every two seconds. Interfaces are rescanned every ten seconds. Interface
removal retires its paths. Newly available addresses get bound listeners and UDP
multicast membership. A round admits up to 24 pending outgoing handshakes and
rotates through remaining address pairs as capacity becomes available. The peer
transport caps active paths at 64, LAN candidates at 128, and archived paths at
128. UDP handshake flights retry every 250 ms for up to five seconds. TCP
preserves its record order and drains a partially written frame before the next.
Configure a stable port for saved direct endpoints. LAN announcements carry the
current port when the OS assigns it.

UDP availability on another route can retire the peer's TCP session. Each side
checks that every active stream allowed to use that TCP route also has an
allowed UDP route. Both endpoints then send encrypted retirement consent on
the TCP session. After a 500 ms overlap each endpoint drains its accepted TCP
frame and sends FIN. A stream restricted to a route served only by TCP can
keep that session alive. Loss of UDP or a later restriction permits a fresh
TCP dial. `keep_backup_channels` controls the activity of alternative direct
paths and the destination cloud connection. It also shares demand among streams
to the same peer. The configured receive schedule governs detection of silent
UDP loss when probes are enabled.

UDP hole punching and the AeroAdmin-style dual-socket strategy are described in
[rendezvous.md](rendezvous.md). Their confirmed paths share this transport and have priority
after direct IP and before cloud delivery. Discoverable local endpoints and saved
reachable direct endpoints work without Internet after credential provisioning.

## Identity and trust

The signing key pair is generated on the client. The existing authenticated
`AuthorizedApi::RequestSignedUid(vector<Key>)` (ID 50) requests an attestation;
`ClientApiSafe::SendSignedUid(keys, signatures)` (ID 71) receives it. The server
selects UID from the authenticated session and signs the SDK serialization of
`UID || KeySignPublic` (16-byte UID, one key-type byte, 32 key bytes for both
currently supported profiles). The client does not send its private signing key
to the server. Root-signed server signing keys from registration/cloud resolution
are retained in `Server` and copied into the peer certificate.

Verification follows `trusted Ã†thernet root -> server signing public key ->
UID + client signing public key`. The root verifies the raw server public-key
bytes, matching the existing server format. The server key verifies the exact
serialized UID/key binding. The peer then proves possession of the corresponding
private key in the handshake. An attestation alone is insufficient to impersonate
that UID.

The server's method permits multiple signing keys for the same UID; there is no
global uniqueness, expiry or revocation claim. `RenewPeerIdentity()` creates a new
pair and requests another attestation; an old valid attestation remains valid.
Without an additional online revocation protocol an offline peer cannot learn
that a previously issued credential should be distrusted. Direct-IP configuration
also pins the expected UID. Discovery authenticates the UID that responds; an
application connecting to a particular service must apply its own UID/access rules.

## Handshake and records

All packets use the existing SDK API packer and binary serializer, with checked,
bounded parsing. The common header contains magic `AEPP`, AppId, a
random session token and crypto profile. The native wire uses the SDK's existing
little-endian representation. Header and all key-exchange packets are hashed into
the signed handshake transcript.

1. Initiator sends `Hello` (ID 4), containing its ephemeral key-exchange packet.
2. Responder sends `Reply` (5), containing its ephemeral key-exchange packet.
3. Initiator sends `Finish` (6), containing the final exchange packet and its
   encrypted certificate and proof of signing-key possession.
4. Responder verifies that proof and sends `Authenticate` (7), containing its
   encrypted certificate and possession proof.
5. Initiator verifies it and sends an encrypted `Confirm` record.
6. Responder verifies confirmation, sends its encrypted confirmation, and becomes
   ready. Initiator becomes ready after receiving this confirmation.

The proof signs a domain string, transcript hash, initiator/responder role and
the sender's full certificate. Confirmation hashes the transcript and both
certificates in initiator/responder order, binding both identities to this session.
Exact retransmitted handshake flights return cached identical responses.

Sodium uses `crypto_kx` with fresh ephemeral key pairs and directional session
keys, Ed25519 identity signatures and ChaCha20-Poly1305-IETF records. The nonce
contains a monotonically increasing 64-bit sequence followed by zero bytes; the
sequence is authenticated as associated data. Hydrogen uses `hydro_kx_XX`, with
fresh per-session key pairs for its static-key inputs, Hydrogen signatures and
`hydro_secretbox` records with the same sequence as message ID and context
`aepeer01`. No persistent identity key is used as a key-exchange secret. Both
profiles erase ephemeral exchange state after deriving session keys and erase
session cipher keys at destruction. Existing dependency pins are unchanged.

Record ID 8 carries encrypted `Confirm` (3), `Data` (4), `Ping` (5), `Pong`
(6), and TCP retirement consent (7). Each direction has its own key and sequence. The
64-record receive window permits out-of-order traffic and rejects replay.
Authentication failure never advances that window. Logical delivery uses a
separate 256-message window per sender/runtime epoch across all routes.
The route manager associates sampled delivery receipts with the exact session.

UIDs, identity signing public keys, certificates and payloads are encrypted on
native peer links. AppId, service advertisements, IP addresses, timing and lengths
are observable. This is passive UID privacy: an active peer can initiate a
handshake and learn the other peer's identity. An active intermediary can also
learn the initiator's identity before being rejected, but cannot complete a
session as a different certified UID without its private key. There is no claim
of resistance to LAN traffic analysis or resource-exhaustion attacks. Mutual
authentication is required before application payloads are accepted.

The primitives follow the existing libraries' APIs:
[libsodium key exchange](https://doc.libsodium.org/key_exchange),
[libhydrogen key exchange](https://github.com/jedisct1/libhydrogen/wiki/Key-exchange).
Protocol tests are not an independent cryptographic audit.

## Persistence and statistics

`Client` persists peer settings, signing identity/certificate and stream
definitions through its normal domain save path. `Server` persists root-signed
signing keys. The application must save after credential issuance or configuration
changes, as with other SDK state. On load, runtime peer transport and configured
stream hierarchy are rebuilt automatically. No migration reader for older state
is provided, as agreed for this unused library.

Sockets, sessions, discovery candidates, connections, replay windows, pending
writes, reliable-stream runtime state and statistics are runtime only. Loading
recreates those resources and establishes fresh sessions. Persisted credentials
allow verification without calling Ã†thernet again; an uncertified client still
needs an online provisioning step. Existing prepared packet blocks also include
a random delivery epoch and counter. `EncodePacket` remains an explicitly
server-bound packet encoder; callers using it directly choose the UDP endpoint.
Normal stream users receive automatic route selection.

The desktop default event pool is 1024 events, allowing cloud connections and
stream hierarchies to coexist. Other platforms retain 256; an application can
override the existing `AE_EVENTS_MAX_COUNT` setting for its resource budget.

`HierarchicalStream::statistics()` and `P2pStream::statistics()` return entries
indexed by `PeerRoute`: cloud, direct IP, LAN, hole punching. Message and byte counts are payload
handoffs at the base stream, and accepted incoming messages after common
deduplication. Reliable/adaptive protocol data and retransmissions at that base
layer therefore count as traffic; these are not application transaction counts.
Wire counters and probe statistics on direct entries describe the shared peer
paths, including record framing, crypto and control traffic. IP, TCP and UDP
headers are outside the wire counters.
They must not be added across sibling streams. Direct RTT measures a peer round
trip; cloud RTT measures the connected server, not an end-to-end peer round trip.
Cloud wire/chunk counters by actual server endpoint are exposed separately by
`ServerConnection::transport_statistics()`. Statistics are runtime snapshots,
not a durable accounting ledger. `BestPath()` identifies the active direct path.

`OfflineStorageSettings` reserves provider UID, service and
`fetch_pending_on_client_load` (default true) as persistent stream intent. Storage
is an explicit stream option, never an automatic network fallback. Live stream
creation with a storage option fails explicitly until a provider is implemented.
The existing load-to-hierarchy restoration point is where that future provider
must automatically request pending data. This change does not fetch or store data.

`peer-lan` is a runnable provisioning/LAN example. Run it once online in a fresh
working directory, then rerun `peer-lan --offline` with the saved `state` directory.
It exchanges reliable data in both directions and checks zero cloud payloads.
Build this persistence example with `-DAE_FILTRATION=ON` (or production loading
after provisioning). Pure `AE_DISTILLATION=ON, AE_FILTRATION=OFF` deliberately
erases state at startup throughout the existing SDK and cannot run offline after
a restart.
