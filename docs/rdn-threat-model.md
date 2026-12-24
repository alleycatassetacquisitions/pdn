# RDN threat model

Scope: the `rdn` device target (`src/rdn`): the backhaul tree, the broker session and the provisional record forwarder. It is bench firmware and has not been flashed to event hardware. The RDN verifies, stores and receipts no record: the server does, and the PDN side and the record contract are in the [custody threat model](custody-threat-model.md) and [`match-collection`](../openspec/specs/match-collection/spec.md). The RDN's behaviour is specified in [`rdn-base-firmware`](../openspec/changes/rdn-base-firmware/design.md).

## Entry points and their gates

| Entry point | Who can reach it | Gate | Code |
| --- | --- | --- | --- |
| Beat (`kRdnBeat`), drives parent choice and the loop rule | Any radio in range on the peer channel | None on the frame. The joined parent's entry is locked to the radio address the node is associated with, which the mesh passphrase vouches for. One radio address holds one node id at a time. For other ids the latest beat wins, so a stranger can misdescribe a candidate or offer itself as one; that costs a failed join. The avoid time doubles per id with each failed join, a node that has just failed a join prefers a parent it has joined before, and each recent failed join doubles how long a joined node waits before trying a new parent. "Joined before" means the radio that was joined: while that radio keeps beating, no other address can speak for its id. A loop must show in consecutive beats. A sender that forges a parent's address is not stopped | [`neighbor-table.hpp`](../src/rdn/apps/backhaul/neighbor-table.hpp), [`child-state.cpp`](../src/rdn/apps/backhaul/states/child-state.cpp) |
| Record frame (`kMatchRecord`, `kCrashRecord`) | Any radio in range | The radio source address must be in the registry, and nothing else: the frame is not parsed or checked, and is published upstream as received while the broker session is up. Dropped frames are counted, not logged. No reply of any kind goes back over the radio | [`record-forwarder.cpp`](../src/rdn/records/record-forwarder.cpp) |
| Any other ESP-NOW frame | Any radio in range | Dropped by type. Unknown types are counted, not logged per frame. The signal table holds 2,048 addresses and is cleared when it fills, so a flood of addresses costs each live peer one frame's reading | [`esp-now-driver.hpp`](../lib/esp32-drivers/include/device/drivers/esp32-s3/esp-now-driver.hpp) |
| Access point, with address translation onto the parent or the wired network | Anyone holding the mesh passphrase | WPA2 with one passphrase shared by every RDN, compiled in from the ignored INI. The published placeholder and anything under 16 characters are refused at compile time. A recorded join can be attacked offline, so the passphrase must be long and random | [`esp32-s3-tree-mesh-driver.hpp`](../lib/esp32-drivers/include/device/drivers/esp32-s3/esp32-s3-tree-mesh-driver.hpp), [`main.cpp`](../src/rdn/main.cpp) |
| Broker messages: commands, the event, the registry | Anyone who can publish to the broker | None: no TLS and no credentials yet. Retained commands are ignored; the registry is bounded | [`rdn.cpp`](../src/rdn/device/rdn.cpp), [`pdn-registry.cpp`](../src/rdn/records/pdn-registry.cpp) |
| Root election | Whoever can give the board a wired DHCP lease | None beyond physical access to the cable | [`w5500-ethernet-driver.hpp`](../lib/esp32-drivers/include/device/drivers/esp32-s3/w5500-ethernet-driver.hpp) |

## Assets

| Asset / blast radius | Abuse and mitigation |
| --- | --- |
| Broker session / this node's telemetry and every record it forwards | The forwarder and telemetry share the MQTT client's request queue (48 waiting publishes and subscriptions). A sender using a listed address can fill it at radio rate; publishes past that are refused, so records are dropped and counted and telemetry can be crowded out while the flood lasts. Nothing is stored, so a flood leaves nothing behind. |
| Backhaul / every node below the affected one | One node id per radio address while heard; loop and silence rules; a frozen topology; an operator pin that cannot strand a node. Forwarded records travel up the same tree as everything else. |
| Mesh passphrase / the wired network behind the roots | One shared secret in every RDN image. Extracting it from any one node, or guessing it offline from one recorded join, admits a client to any node's access point. |

## Accepted risks

| Risk | Enables | Owner | Until |
| --- | --- | --- | --- |
| The broker session has no TLS and no credentials | Anyone on the broker's network can publish commands, the event and registry entries. A registry entry for any address gets that address's record frames forwarded. Any command, including `reboot` and `pin`, can be issued. | Event operations owner | TLS and broker credentials, before event use |
| Radio source addresses can be forged | A beat forged from a parent's address can evict that parent's children. A record frame forged from a listed PDN's address is forwarded like the real one's; the registry check keeps out casual noise and is not authentication. What the frame claims is for the server to check. | RDN integration owner | Frame authentication or a provisioned table of RDN addresses, 2028 event |
| The forwarder has no rate limit | One listed address, real or forged, can use the node's whole broker queue and a share of the tree's capacity, as described under Assets. | RDN integration owner | The record transport is specified (the forwarder is provisional) |
| Beats for nodes other than the parent are last-writer-wins | A stranger beating as fast as a real node can make that node look unusable, or present itself as one attractive candidate at a time under a rotating id. Each failed join costs up to the join timeout without a route. The intervals between a joined node's attempts double, so the simulated cost of fifty rotating ids with three-second failures is under 5% of route time over thirty minutes; this is not measured on radios. | RDN integration owner | As above |
| Jamming and channel saturation | Loss of beats and records for as long as it lasts. Records stay on the PDNs. | Not mitigated | n/a |

## Review triggers

Changes to the beat format or the loop, silence and binding rules; to which record frames are forwarded, what is added to them, or anything that would make the RDN store, answer or parse a record; to the command set or topic scheme; or to the mesh passphrase's injection need same-change review by the RDN integration owner, and by the `match-collection` owner where what reaches the server changes.
