## Shape

The RDN is a `Device`. Each distinct capability is a driver registered by name; the logic above the drivers is state machines and managers built on `lib/core`, so it runs unchanged in the native tests.

| Driver name | Interface (`lib/core`) | ESP32-S3 driver | Owns |
| --- | --- | --- | --- |
| `mesh` | `MeshInterface` | `Esp32S3TreeMeshDriver` | The Wi-Fi interface: AP+STA, one-channel country lock, join and leave, static addressing, address translation |
| `uplink` | `UplinkInterface` | `W5500EthernetDriver` | The wired link and its address |
| `mqtt_client` | `MqttClientInterface` | `EspMqttClientDriver` | The broker session on a task of its own, the one wanted-session slot and the publish queue to it, the inbound queue, and delivery acknowledgements |
| `peer_comms` | `PeerCommsInterface` | `EspNowDriver` (shared-radio mode) | ESP-NOW only; it neither sets the Wi-Fi mode nor drops the association |
| `storage`, `logger`, `platform_clock` | existing | existing | unchanged |

Drivers hold mechanism and no policy. Parent choice, failover and loop prevention are in `src/rdn`, where the native tests reach them. Each of the two drivers that owns a network interface makes its own interface the default route when asked; neither knows the other's.

## State machines

- `BackhaulApp` (the mounted app): `BackhaulBootState` listens, then `BackhaulRootState` when the uplink driver holds a wired address, else `BackhaulSeekState` → `BackhaulJoinState` → `BackhaulChildState`. Child returns to Seek when the parent link drops, its beats go silent, its path names this node in `loopBeats` consecutive beats, or it has had no route for `routeGraceMs`; it moves straight to Join for a clearly better or a pinned parent. A root whose wired address goes moves to Seek; any state moves to Root when a wired address appears.
- `UplinkApp` (ticked beside the mounted app by `RDN::loop`, like `HelloLinkMachine`, not mounted through the `AppConfig`): `UplinkOfflineState` → `UplinkConnectingState` → `UplinkOnlineState`. It follows the backhaul: there is no route until the node is a root or a joined child.
- `RecordForwarder` is a manager, not a machine: it has one rule (listed sender and session up, then publish) and no modes.

Both apps follow the project's layout: `apps/<name>/<name>.hpp` and `.cpp` for the machine, `<name>-states.hpp` for the states and their ids, one `.cpp` per state under `states/`, and the app ids in `apps/rdn-app-ids.hpp`. The states are `TypedState<RDN>` but take everything from their app's context (`BackhaulContext`, `UplinkContext`), not from the device, so the native tests drive them over fake drivers with no `RDN` built.

## Tasks

| Task | Core, priority | Does |
| --- | --- | --- |
| Main loop | 1, 1 | Drivers' `exec()` (record frames reach `RecordForwarder` from the peer comms driver's), the backhaul app, the uplink session |
| `rdn_mqtt` | 0, 3 | Every call into esp-mqtt |
| Wi-Fi, event, esp-mqtt | IDF's | Callbacks that store to atomics or locked queues; the Wi-Fi event handler also turns on address translation when the access point starts |

The main loop makes no per-pass call that can wait on the network or on the Wi-Fi stack's lock. It calls the Wi-Fi and netif APIs only when the backhaul state changes (join, leave, default route). Both kinds of wait were found on the bench: a publish from the main loop waited on esp-mqtt's lock through a blocked write, and `esp_wifi_ap_get_sta_list` every pass waited on the Wi-Fi API lock; each stalled the loop for up to 3.3 s. The loop runs flat out at the main task's own priority, as the PDN and FDN loops do. Everything the RDN's own code does, the registry and the forwarder included, runs on it, so nothing of the RDN's own needs a lock.

Every RDN time value is a 32-bit millisecond count compared as an elapsed time (`now - then >= interval`), on the device and in the native tests alike, so the clock's wrap at 49.7 days is harmless and is tested.

## Backhaul

- Beat: every `beatIntervalMs` (300 ms) each RDN broadcasts its `MeshAdvert` by ESP-NOW (`kRdnBeat`, 26): protocol version, node id, depth, child count, flags (`ROUTE_TO_ROOT`, `FROZEN`), and the path of node ids from this node up to its root. Beats are both neighbour discovery and the parent heartbeat, so the radio never scans.
- A beat is unauthenticated, so the neighbour table limits what a stranger's radio can do with one short of forging another node's address. The joined parent's entry is locked to the radio address the node is associated with: the mesh passphrase vouches for that association, so only the real parent can change what its child believes about it. One radio address holds one node id at a time, the joined parent's locked entry excepted. For any other id the latest beat wins, so a stranger can make a candidate look better or worse than it is, or offer itself as one; that costs a failed join. Three things bound the cost: the avoid time for an id doubles with each failed join in a row, up to 64 times; a node that has failed a join in the last ten minutes prefers a parent it has joined before; and each such failure doubles how long a joined node waits before it looks for a better parent. A parent counts as joined before by its radio address, and while that radio keeps beating no other address can speak for its id, so a stranger cannot take over a trusted id the moment a node lets go of it. A join names the parent's radio address, so an access point that only carries the parent's name is not joined.
- A parent is gone after `parentSilenceMs` (1,500 ms, five beats). With broadcast loss near 10% (bench, 2026-12-11) five in a row is about one in 100,000 per window.
- Parent score: among parents above the signal floor (-82 dBm), those at good signal (-72 dBm or better) first; among good parents the lowest depth, then the strongest signal; among the rest the strongest signal, then the lowest depth. Leaving a working parent needs a clear gain (`ParentSelector::shouldSwitch`). A candidate whose path contains this node's id is never chosen; that is the loop rule.
- A lost parent is not chosen again for `avoidMs` (5 s), and one that failed a join for twice that, doubling with each failure in a row. A parent left for a loop is not avoided: it is healthy, and its next beat without this node in its path makes it a fair choice again.
- Addressing: node id `N` (2 to 99) serves children on `10.77.N.0/24` and translates their traffic at each hop. A child takes `10.77.P.N` on parent `P`, static, so joining needs no DHCP exchange.
- The country lock (`schan` = the peer channel, `nchan = 1`, manual policy) keeps the station's own connect-time scan on the peer channel.
- `routeEpoch` counts each time a node's route becomes a different path. The uplink session compares it to tell "same path, broker dropped" from "new path".
- A pinned parent (`pinned_parent` in the node's config) outranks the selector and the freeze. A pinned parent that is silent is waited for, for `pinFallbackMs` measured from the node's last route. One that refuses a join is not waited for: the node chooses freely at once and goes back to the pinned parent when its doubling avoid time allows, so it neither strands the node nor costs it its route every few seconds.

## Uplink topics

Mission Control's `mc/{kind}/…` scheme (`Docs/MQTT Communication Principles.md` in MissionControl-Recoded) with kind `rdn`. `{id}` is the RDN's two-digit node id.

| Topic | Direction | Retained | Payload |
| --- | --- | --- | --- |
| `mc/rdn/status/{id}` | RDN → broker | yes | `online`; Last Will `offline` |
| `mc/rdn/status/{id}/pb` | RDN → broker | yes | Status report, an `alleycat.rdn.RdnStatus` protobuf message: role, parent, depth, children, signal, loss causes, uptime, boot count, heap, commit, MAC, registry size, record forwarding counters |
| `mc/rdn/cmd/{id}/#`, `mc/rdn/cmd/all/#` | broker → RDN | must not be | Commands: `reboot` |
| `mc/rdn/desired/device/{id}/config` | broker → RDN | yes | Node config, an `alleycat.rdn.RdnConfig` protobuf message, complete per node: event, freeze, pin, child and depth limits, status interval, and settings held for later (time server, hello interval, record rate limit, log level). Applied live, kept in NVS |
| `mc/rdn/desired/registry/{pdn_mac}` | broker → RDN | yes | One PDN's registry entry: inventory UUID, label, public key. Empty payload removes it |
| `mc/rdn/record/{id}/{kind}` | RDN → broker | no, QoS 1 | Provisional. One record frame as received, `kind` `match` or `crash` by packet type: JSON with `node`, the sender `mac`, the packet `type` and the `frame` bytes in hex |

Home Assistant stays the only command publisher. The RDN publishes presence, telemetry and forwarded record frames, never commands. A command delivered as a retained message is ignored: a retained `reboot` would otherwise restart every node on every connect. `cmd/broadcast/{group}` is not subscribed until Broadcast Group Controller assignment is designed for RDNs.

## Record forwarding

Provisional. The design has RDNs forward records and nothing more (dev handoff 2026-12-16, confirmed 2026-12-21); how records travel and how the server's receipts and player data get back to the PDN are not specified yet. `RecordForwarder` keeps records moving on the bench until they are.

- It hears `kMatchRecord` and `kCrashRecord`. A frame whose ESP-NOW source address the registry does not list is dropped first.
- A frame from a listed PDN is published to `mc/rdn/record/{id}/{kind}` at QoS 1 when the broker session is online, with the frame bytes exactly as received, the sender MAC, the packet type and this node's id. Nothing in the frame is parsed or checked: its length, kind, signature and origin are the server's business.
- When the session is not online, or refuses the publish, the frame is dropped. Nothing is stored, nothing is published later, and nothing goes back to the sender: the PDN keeps its record and offers it again.
- Each outcome is a counter in telemetry (`forwarded`, `dropped_unknown_sender`, `dropped_offline`). A dropped frame costs no log line and no publish; anyone in radio range can send one.
- The registry is kept as Mission Control publishes it, public keys included, though the RDN checks no signature with them. Only its list of MACs is used.

## Bench results (2026-12-11, four boards on one desk)

- Waveshare ESP32-S3-ETH as root on Ethernet, ESP32-S3 dev boards as wireless nodes. All formed a tree and reached the broker on first boot.
- Two wireless hops (node 4 pinned under node 3 under the root): broker session and telemetry through both.
- Failover: with the tree frozen and node 4 under node 3, node 3 was stopped. Node 4 had a new broker connection through the root 1.1 to 2.2 s later (the stop command itself takes about a second).
- The root's Ethernet link flapped for minutes at a time (see below). Each child lost and regained its route about 20 times and recovered every time; every loss was by the route rule, none by silence or link.
- A W5500 wired straight to a 2.5 Gbit/s desktop port renegotiates every 2.6 s for minutes after each reset. `RDN_ETHERNET_FIXED_100M` fixes the board's link speed and helps without curing it. The same board on a switch was stable for hours earlier the same day.
- One dev board has no PSRAM. The shared ESP-NOW driver allocates every send from PSRAM, so that board cannot beat. Every RDN board needs PSRAM.
- Two battery PDNs left running an unrelated test firmware sent about 19 frames a second of a packet type this build does not know. A log line for each, written from the Wi-Fi task, blocked the radio on the console; unknown-type frames are counted there and reported once a second from the main loop.
