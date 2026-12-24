## Why

PDNs and FDNs reach the backend through relay data nodes (RDNs), and no RDN firmware exists. About 15 RDNs will cover the venue, most of them without Ethernet, so they also have to carry each other's traffic back to Mission Control. The design (dev handoff 2026-12-16, confirmed 2026-12-21) has RDNs forward records only: they do not verify signatures, store records or give receipts. The server does all three.

## What Changes

- New device target `rdn` beside `pdn` and `fdn`: `src/rdn`, envs `esp32-s3_rdn_*`, `DeviceType::RDN`.
- `rdn-backhaul`: a self-healing Wi-Fi tree on the PDN peer channel. An RDN with a live Ethernet link is a root; every other RDN joins the best parent it can hear and serves children of its own.
- `rdn-uplink`: one MQTT session per RDN to Mission Control's broker, on the `mc/rdn` topic namespace, carried over Ethernet or the tree.
- `rdn-record-forwarding`: a provisional forwarder. A match or crash record frame from a PDN the event registry lists is published upstream unchanged. Anything else, and anything that arrives while the session is down, is dropped and counted. The RDN parses, verifies, stores and answers nothing. The record transport and the server's reply path are not specified yet, so this is expected to be replaced.
- Three new driver kinds behind interfaces in `lib/core`: mesh, Ethernet uplink and MQTT client. The peer-to-peer driver gains a mode in which another driver owns the Wi-Fi interface, counts unknown-type frames instead of logging each one from the Wi-Fi task, and bounds its signal table.

## Non-goals

Display, buttons and status pages. The Meshtastic serial link. RDN hello, PDN heartbeat, pull, blast and FDN push messages. Receipts and player data from the server back to the PDN. Firmware distribution to RDNs. Any change to the PDN side of `match-collection`. TLS on the MQTT session.

## Roll-out gate

Bench only. Not flashed to event hardware. Lives in the owner's private copy of the repository until the owner says otherwise.

## Capabilities

New: `rdn-backhaul`, `rdn-uplink`, `rdn-record-forwarding`. Modified: none. Impact: `platformio.ini`, `src/CMakeLists.txt`, `lib/core` driver interfaces, `lib/esp32-drivers`, `src/rdn`, `test/test_core`.
