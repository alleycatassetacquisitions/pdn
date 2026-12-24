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
