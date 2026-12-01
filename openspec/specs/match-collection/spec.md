# match-collection Specification

## Purpose

This specification defines the PDN side and the external Network Data Node (NDN) contract. PDNs play without an NDN or FDN. An FDN is an optional ordinary gameplay peer, not a record, login, or clock authority. The authorized NDN must verify and durably save the exact PDN-signed object before signing a saved receipt. The PDN verifies that receipt and commits its own saved mark before reusing a match slot. The receipt neither waits for nor proves onward delivery over Wi-Fi, LoRa or any other backhaul.

## Requirements

- New standalone matches with two distinct registered player UUIDs and a real match UUID enter the independent 32-slot `ndn_matches` queue. An unassigned team is nil and unavailable UTC is zero; neither is inferred. Shootout bouts do not enter the queue.
- Keep old JSON and new records lacking representable identity (including Demo) in the existing local-only `matches` queue; never reinterpret or retire them as NDN records. `match_ring` and `fdn_records` from experimental firmware are not read, migrated or erased; the latter may hold the only copy of a record.
- A detected custody error is not an empty index, slot or offer. A refused append does not displace an unconfirmed match or block play. The queue and custody marks use isolated flash space so unrelated NVS writes cannot consume drain headroom. Numbers do not wrap. Crash capture retains at most its newest ten records regardless of receipt, separately from its NDN saved mark and legacy `sentSeq`.
- Only one object of each kind is pending at a time. No new relay record dispatch or software retry occurs during a match or shootout; an attempt already handed to the radio can finish. Receipt verification starts within 1,500 ms of the local offer attempt, at most once per lane per idle tick. If no mark commits, a later attempt is eligible after 12 seconds on an ESP-NOW-ready idle tick. Before marking, the PDN must still be able to read the exact committed object bound by the receipt. No FDN beacon, player context, radio success, or unsigned ACK can change a mark.

### Storage and recovery

On the shipped 8 MiB layout, the PDN opens custody-only NVS in `[0x7E1000,0x800000)` without moving the OTA partitions. Leave that region reserved across firmware and rescue images. The origin key and crash history remain in their existing shared namespaces. An older shared `ndn_matches` namespace with entries requires bench reconciliation; missing isolated keys are not permission to read stale shared values. Neither copy is erased or replaced.

Before opening custody NVS, the PDN checks the running boot selection and confirmation, and requires alternate app slots to be empty or declare the same custody storage format (`pdn-custody-v2`). An unreadable or unconfirmed selection keeps custody off. A failed or pending OTA image cannot open it; confirmation alone is insufficient if an incompatible fallback remains. Local play and local JSON do not require this gate. Fleet transition requires an inventory of actual layouts and fallback images; do not assume app-only migration from an older factory/SPIFFS layout.

The offer intent/digest and route have replicas sized to occupy more than half of an NVS page apiece. A single page cannot contain both replicas of one authority. If a retained offer cannot be recovered exactly, the PDN cannot make a substitute nonce/signature, mark its receipt, or reclaim its slot on that basis. Pre-guard records are eligible only where old exact offer state proves what was signed; without that evidence retain the affected match for supervised reconciliation. Multiple-sector loss, rollback of raw flash and complete erase are outside this recovery bound.

If storage initialization or a custody read fails, do not erase or reformat the partition. Stop normal use of the affected custody lane, preserve both stores, and recover under the firmware and custody owners' supervision. `--clear-nvs` erases shared NVS, including the origin key, but leaves the isolated region; it is not a custody reset or repair. A full-device erase is a data-loss action. RAM-only station settings allow the radio to start without record storage; it cannot make up for an unavailable save.

### ESP-NOW wire contract

Use normal unicast on the PDN peer channel (currently 6), to the configured NDN. The driver's one-byte packet type precedes these payloads. The longest payload is 248 bytes (249 with the type).

| Packet ID | Payload |
| --- | --- |
| 23 `kCrashRecord` | Signed-object frame (178 bytes) with a 42-byte crash record, kind 1 |
| 24 `kMatchRecord` | Signed-object frame (248 bytes) with a 112-byte match record, kind 2 |
| 25 `kRecordAck` | 72 bytes: transport sequence `u8`, kind `u8`, record number `u32le`, content CRC-16/XMODEM `u16le`, P-256 `r[32] || s[32]` (unsigned big-endian) |

The signed-object frame is the transport sequence `u8`, then canonical bytes, then `DER_length:u8` and `DER_signature[72]`. The DER length is 1–72, with the unused bytes zero. Canonical bytes, in order:

| Canonical field | Encoding |
| --- | --- |
| Kind and number | `u8`, then `u32le` |
| Origin role | `u8 = 1` (PDN) |
| Event and inventory | 16 bytes each, UUID in text order |
| Staffed label | `u16be` |
| Origin MAC | 6 bytes, equal to the ESP-NOW source |
| Object nonce | 16 random bytes, generated once and persisted; never renewed for a retry |
| Record content | Retained 42- or 112-byte codec, below |

**Origin:** ECDSA P-256 DER over `SHA256(ASCII("PDN-ORIGIN-RECORD-V1") || 00 || canonical_bytes)`, using the same key as staffed USB proof. A PDN does not offer a record without that key. It commits the full signed object locally before sending it and reloads those exact bytes after reboot. An already signed pending head for another event is not re-signed. Previously queued representable matches and retained crashes can be attested on first offer; the event field is the custody event, not proof of when the record occurred.

**Receipt:** ECDSA P-256 over `SHA256(ASCII("PDN-NDN-SAVED-v2") || ndn_mac[6] || SHA256(signed_object))`, with no NUL following the receipt domain. `signed_object` is the complete record payload excluding the transport sequence, including DER length, DER bytes and zero padding. The receive MAC must equal the configured NDN MAC. The legacy CRC covers record content only (polynomial `0x1021`, init `0`, no reflection or final XOR); sequence IDs and the CRC are not authenticators. The older v1 receipt signature and unsigned eight-byte ACK cannot release records.

Match content order: match UUID, hunter and bounty draw times (`u32` each), hunter and bounty player UUIDs, hunter and bounty team UUIDs, winner UUID, UTC milliseconds (`i64`). UUIDs are 16 raw bytes in text order. Crash content order: crash number and uptime milliseconds (`u32` each), reset reason (`u8`), PC and exception cause (`u32` each), task name (16 bytes) and commit hash (9 bytes). An empty task name means no dump details; with a task present, exception cause `0xffff` means unavailable.

### Staff provisioning and evidence retention

- At [staffed event check-in](../../../docs/staffed-origin-checkin.md), use the event UUID as the registry event. The NDN verifies the frame against the trusted event registry's `PDN` role, inventory UUID, label and public key, and the source MAC against the signed origin MAC. Never accept a first-airborne key. The NDN has a distinct key authorized only for saved receipts.
- Staff authenticate the event, NDN receipt public key and NDN MAC out of band. Set the initial `[ndn]` inputs in local `wifi_credentials.ini`: `event_id` is the non-nil event UUID, `mac_hex` is the 12-digit NDN MAC, and `receipt_key_hex` is the 130-digit uncompressed P-256 point (`04 || X || Y`). Set `allow_bootstrap = 1` only for authorized initial provisioning. When upgrading an unpinned draft, supply the exact previous staffed tuple; the firmware cannot prove it from missing route state. A pinned tuple is read from storage, not changed by routine OTA flags. If the device cannot establish its existing route, preserve the stores for recovery. Leave bootstrap disabled for routine OTA. These inputs are public but the local INI can contain credentials.
- Before signing, the NDN must verify the origin signature, authorized context and shape, and durably commit the exact signed object. Archive the exact object and receipt with immutable references to the authenticated event-scoped PDN binding and the authorized NDN receipt public key **and MAC**; neither the key nor MAC is in the receipt payload. Reissue only for the identical committed object. A different nonce/object is not a duplicate, even with the same record number. A failed save emits no receipt. See the [custody threat model](../../../docs/custody-threat-model.md).
- The signature gives origin attribution and integrity, not secrecy, opponent authentication, truthful score or authoritative time. Player/team values are gameplay claims, and UTC is an estimate based on the HTTP service's Date header, or zero. Neither can authorize scoring, identity, access, or time-sensitive decisions without corroboration. Unrelated gameplay and debug frames are not authenticated by the signatures.
- The original `7cee919585` gameplay shape is supported. New registered peers negotiate registration using an unused field in the original offer, then exchange reliable extended identity frames; once negotiated, there is no parallel or fallback ACK. An old or unregistered peer uses the original handshake and local JSON. FDN symbol/cable-context framing is unchanged. The experimental `619951a7` extended gameplay layout and the former draft's parallel extension are not negotiated protocols.

### Public interoperability fixture

The [synthetic native sender capture](../../../test/ndn-receipt/synthetic-vector.json) contains packet 24 and 25 payloads without their one-byte type prefixes, the exact SHA-256 signing inputs, both DER signatures, and separate PDN and NDN SPKI public keys. All identities and keys are disposable test data; never configure the fixture keys as production trust. Run from the repository root with Python 3 and OpenSSL:

```sh
python3 test/ndn-receipt/verify-synthetic-vector.py
```

The verifier checks both signatures and recomputes the saved receipt's binding to the exact signed object, including the origin signature and padding. It does not demonstrate an NDN storage commit or any backhaul delivery.
