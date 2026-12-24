## 1. Device target and drivers

- [x] 1.1 `rdn` device target: `src/rdn`, envs `esp32-s3_rdn_debug` / `_release`, `sdkconfig.defaults.rdn`, `partitions_rdn.csv`, `DeviceType::RDN`
- [x] 1.2 Driver interfaces in `lib/core`: `MeshInterface`, `UplinkInterface`, `MqttClientInterface`; driver kinds and names
- [x] 1.3 `Esp32S3TreeMeshDriver`: AP+STA on the peer channel, one-channel country lock, static child address, address translation
- [x] 1.4 `W5500EthernetDriver`: probe, DHCP, link and address state
- [x] 1.5 `EspMqttClientDriver`: session, Last Will, inbound queue drained on the main loop
- [x] 1.6 `EspNowDriver` shared-radio mode

## 2. Backhaul

- [x] 2.1 `MeshAdvert` codec, `NeighborTable`, `ParentSelector`
- [x] 2.2 `BackhaulApp`: boot, root, seek, join and child states; beat send and receive
- [x] 2.3 Freeze and pinned parent

## 3. Uplink

- [x] 3.1 `RdnTopics`
- [x] 3.2 `UplinkApp`: offline, connecting and online states; reopen on a new route
- [x] 3.3 Telemetry and the `freeze`, `pin` and `reboot` commands

## 4. Record forwarding

- [x] 4.1 `PdnRegistry` fed from `mc/rdn/desired`
- [x] 4.2 Take out record intake (signature check, record store, receipt key and signing, signature worker, `origin_check`) now that RDNs forward only
- [x] 4.3 `RecordForwarder`, provisional: frames from listed PDNs published unchanged, everything else dropped and counted

## 5. Tests

- [x] 5.1 Native: advert codec, parent choice, simulated multi-node tree (chain, orphan, root loss, second root, freeze, pin)
- [x] 5.2 Native: uplink session and topics
- [x] 5.3 Native: record forwarder (unknown sender, bytes intact, offline) and registry
- [x] 5.3a Native: forged beat, stranger beating first, fake roots, loop rule, unjoinable pin, doubling avoid, clock wrap
- [x] 5.4 Bench: Ethernet root, three wireless nodes, two wireless hops, failover
- [ ] 5.5 Bench: root loses its cable (simulated only so far)
- [ ] 5.6 Bench: the forwarder on a live node, with a real PDN build as the sender

## 6. Follow-up (explicitly not this change)

- [ ] `Device` takes an open list of drivers and optional managers; the RDN returns null for lights, jacks and the remote device coordinator
- [ ] Free heap and restart as drivers behind `lib/core` interfaces; today they reach the RDN as hooks in `RdnSettings`
- [ ] Authenticate beats, or bind node ids to a provisioned table of RDN radio addresses, so a sender forging a parent's address cannot move the tree
- [ ] WPA3-SAE on the access point and the station, so a recorded join cannot be attacked offline
- [ ] Derive the beaten advert in one function from the state, the parent and the flags; today each state rewrites it
- [ ] Registry kept across a reboot with no uplink (today it is rebuilt from retained topics)
- [ ] RDN hello for PDNs, PDN heartbeat, pull, blast, FDN push
- [ ] Record forwarding transport and the server's reply path (receipts and player data back to the PDN) — not specified yet; today's forwarder is provisional
- [ ] Display, buttons, Meshtastic serial link, microSD logging
- [ ] TLS and credentials on the broker session
- [ ] Mission Control side of `mc/rdn`
- [ ] Crash logger and firmware distribution for RDNs

## 7. Found on the bench, 2026-12-24 (three nodes: 05 wired root, 06 and 07 children)

- [ ] Two siblings that lose the same parent at once join each other. Each still holds the other's last beat, which claims a route, so both pass the selector; the loop rule misses it because neither path names the other yet. Seen when node 05 restarted: 06 and 07 joined each other within the same few milliseconds, sat with no route for the 3 s route grace, then went back to seeking. About 11 s without a route, of which the root's own restart is about 5 s. Wanted: a node that has just lost its parent does not join a neighbour whose path ran through that same parent, or whose route claim is older than the loss
- [ ] After that, both children took about 7.5 s more to rejoin the root. Find out how much is the root still booting and how much is avoid time or the reconsider interval
- [x] `MAX_CHILDREN` in `Esp32S3TreeMeshDriver` is 8; the design says a node takes up to 4 children. Settled 12-24: the selector default is 4 (was 6) and settable by config; 8 stays as the access point cap
- [ ] Traffic load figures for physical rebalancing (devices heard, field and relay bytes). The `RdnStatus.load` block drafted for them was removed 12-24 because nothing counts field traffic yet; add it back with the counters
- [ ] Relayed-traffic counters (`relay_bytes_up`, `relay_bytes_down`). The stack has no exact one: NAPT statistics hold only connection counts, and the per-interface byte counters are off in Espressif's lwIP build and never updated by their Wi-Fi glue. `esp_netif_tx_rx_event_enable()` on the access-point interface gives length and direction per packet with the current sdkconfig, at the cost of one event per packet on the 32-entry system event queue and silent undercounting when it is full. Good enough for a bench; not a number to budget against
- [ ] The status report's topic, `mc/rdn/status/{id}/pb`, has not been agreed with Mission Control
- [ ] Broker login is carried inside `BROKER_URI`. A password with `@ : / # ? % ; $`, a quote or a space will not survive the URI or the ini file. Separate user and password settings would
- [ ] The status screen's layout (four rows in the repo's text font) has been checked by eye on one panel only; counts past five digits may crowd their labels
- [ ] The W5500 driver logs three IDF error lines at boot on a board with no Ethernet chip, before its own "no wired uplink" warning. Harmless, noisy
- [ ] Bench note: opening the USB serial port of a DevKitC-1 resets it, so reading a node's log restarts that node

## 8. Node config, 2026-12-24

- [x] 8.1 `RdnConfig` received on `mc/rdn/desired/device/{id}/config`, applied live, kept in NVS, version reported in `RdnStatus.config_version`
- [x] 8.2 The event topic and the `freeze` and `pin` commands removed; the config is their only source
- [x] 8.3 Cut back the same day to five settings (version, event, time server, freeze, pin) and one rule: the message is the whole truth, nothing carries over. The child limit (4), depth limit (3) and status interval (5 s) are firmware constants. Removed from the config: game rules version, hello interval, status interval, child limit, depth limit, record rate limit, log level. Removed from `RdnStatus`: the load block and the time fields, which nothing filled
- [x] 8.4 Depth limit of 3 hops enforced in parent choice (was only the beat's path length, 7 hops)
- [ ] 8.5 A node already seated deeper than 3 hops stays where it is until it next chooses a parent
- [x] 8.6 `time_server` drives the time client (section 9)
- [ ] 8.7 Command topics differ from Mission Control's fabric: the firmware subscribes to `mc/rdn/cmd/{id}/#`, Mission Control publishes on `mc/rdn/cmd/device/{id}/…` (retained group membership). One side has to move
- [ ] 8.8 A field goes into `RdnConfig` or `RdnStatus` only when both ends use it

## 9. Time, 2026-12-24

- [x] 9.1 SNTP client (`Esp32S3SntpDriver`, lwIP's) asking the config's `time_server`, or the build's `RDN_TIME_SERVER` when the config names none
- [x] 9.2 `time_synced`, `time_sync_age_s` and `utc_ms` back in `RdnStatus` (80 to 82) and filled; UTC time of day on the screen
- [x] 9.3 Bench: root 05 set its clock 3 s after its route came up; child 06, through 05's NAT, 5 s after joining
- [ ] 9.4 Accuracy is not measured: how far apart two nodes' clocks are, and how far a node drifts in the 64 s between answers
- [ ] 9.5 A node with no stored config and no built-in server has no clock until its first broker session
- [ ] 9.6 The clock is not yet handed to PDNs and FDNs; that is the hello
- [ ] 9.7 Sync at 3 hops is untried
