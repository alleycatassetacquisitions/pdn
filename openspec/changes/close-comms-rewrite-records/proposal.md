## Why

Keep match and crash records on the device without depending on a radio peer or server. A firmware update must not erase those records, and tests need a player identity without a server.

## What Changes

- Store PDN match records with player UUIDs in a dedicated local ring. A full ring refuses new records without blocking gameplay.
- Capture crash records locally on both PDNs and FDNs and keep the USB crash dump. Remove automatic crash transmission; no FDN beacon, custody store, or record uploader is part of this change.
- Preserve older-firmware matches unchanged in NVS and preserve NVS during firmware updates.
- Provide test-only registration in a test build and the simulator.

## Non-goals

Record tags or keys (record authentication, #486), band or PIN-via-FDN registration (#485), PDN swaps (#487), transport refactors, storage partitions (#485). The FDN credential lookup and profile delivery text in `player-provisioning` and `fdn-apps` is not implemented and stays for the registration project (#485).

## Roll-out gate

This change is test-only and is not flashed to event devices until the registration project (#485) lands. Event devices stay on tag `event-firmware-2026-11b` (`main` @ `2f7d3957`). This replaces the retired "server verifies tags" gate. Lifting the gate requires, in the registration project: real registration, and the storage partitions (#463 FDN `fdn_store`, #472 PDN match ring) so new matches survive a full NVS.

## Capabilities

Modified: `match-collection`, `crash-reporting`, `fdn-apps`, `player-provisioning`, `firmware-distribution`, `quickdraw-match`.
