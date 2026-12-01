# match-collection Specification

## Purpose

The Network Data Node (NDN) listens continuously on ESP-NOW and uses Wi-Fi and LoRa for backhaul. An FDN is an optional ordinary peer; PDNs remain playable offline. The originating PDN signs its record. The authorized NDN verifies and durably saves that signed object before signing a separate saved receipt. The PDN verifies that receipt and commits its own saved mark before reusing a match slot. The receipt does not wait for or prove onward delivery.

## Requirements

- New standalone matches with two distinct registered player UUIDs and a real match UUID enter the independent 32-slot `ndn_matches` queue. An unassigned team is nil and unavailable UTC is zero; neither is inferred. Shootout bouts do not enter the queue.
- Keep old JSON and new records lacking representable identity (including Demo) in the existing local-only `matches` queue; never reinterpret or retire them as NDN records. `match_ring` and `fdn_records` from experimental firmware are not read, migrated or erased; the latter may hold the only copy of a record.
- A full queue or write failure is logged and does not displace an unconfirmed match or block gameplay. Numbers do not reset upon wrap. Crash capture retains only its newest ten records regardless of receipt; its NDN saved mark is separate from historical `sentSeq`.
- Only one record of each kind is in flight. New offers and transport retries run only in ESP-NOW mode outside a match or shootout. Existing radio backoff applies; a receipt must arrive within 1500 ms of an offer. If none commits, offer again on a later safe tick after 12 seconds. No FDN beacon, player context, radio success, or unsigned ACK can change a mark.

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

**Origin:** ECDSA P-256 DER over `SHA256(ASCII("PDN-ORIGIN-RECORD-V1") || 00 || canonical_bytes)`, using the same key as staffed USB proof. A PDN does not offer a record without that key. It commits the full signed object locally before sending it, and reloads those exact bytes after reboot. An already-signed pending head for another event isn't silently re-signed: restore its event configuration to drain it first. Previously queued representable matches and retained crashes can be attested on first offer; the event field is the custody event, not proof of when the record occurred.

**Receipt:** ECDSA P-256 over `SHA256(ASCII("PDN-NDN-SAVED-v2") || ndn_mac[6] || SHA256(signed_object))`, with no NUL following the receipt domain. `signed_object` is the complete record payload excluding the transport sequence, including DER length, DER bytes and zero padding. The receive MAC must equal the configured NDN MAC. The legacy CRC covers record content only (polynomial `0x1021`, init `0`, no reflection or final XOR); sequence IDs and the CRC are not authenticators. The older v1 receipt signature and unsigned eight-byte ACK cannot release records.

Match content order: match UUID, hunter and bounty draw times (`u32` each), hunter and bounty player UUIDs, hunter and bounty team UUIDs, winner UUID, UTC milliseconds (`i64`). UUIDs are 16 raw bytes in text order. Crash content order: crash number and uptime milliseconds (`u32` each), reset reason (`u8`), PC and exception cause (`u32` each), task name (16 bytes) and commit hash (9 bytes). An empty task name means no dump details; with a task present, exception cause `0xffff` means unavailable.

### Staff provisioning and evidence retention

- At [staffed event check-in](../../../docs/staffed-origin-checkin.md), use the event UUID as the registry event. The NDN verifies the frame against the trusted event registry's `PDN` role, inventory UUID, label and public key, and the source MAC against the signed origin MAC. Never accept a first-airborne key. The NDN has a distinct key authorized only for saved receipts.
- Staff authenticate the authorized NDN's receipt public key and MAC out of band before provisioning the PDN. Set `[ndn]` in local `wifi_credentials.ini`: `event_id` is the event UUID, `mac_hex` is the 12-digit NDN MAC, and `receipt_key_hex` is the 130-digit uncompressed P-256 public point (`04 || X || Y`). These inputs are public; the file can also contain actual credentials and remains outside version control. Blank or invalid NDN configuration disables sending. No provisioning or signing secrets cross the record wire.
- Before signing, the NDN must verify the origin signature, context and shape, and durably commit the exact signed object. Preserve that object, verified event/role key reference and signed receipt as independently verifiable evidence after the PDN reuses the slot. Reissue a receipt only for the identical committed object; a different nonce/object is not a duplicate, even with the same record number. A failed save emits no receipt. Reject unauthorized/out-of-event objects; do not treat retries as new scoring events.
- The signature gives origin attribution and integrity, not secrecy, authenticated opponent identity, hardware tamper resistance or authoritative scoring. Record and receipt fields are public; unrelated gameplay and debug frames are not made authenticated by this change. [Check-in does not harden flash or debug access](../../../docs/staffed-origin-checkin.md#integrator-handoff). Keep the existing protections for Wi-Fi and provisioning credentials.
- The successor sends the legacy gameplay packet reliably, plus optional registration metadata for registered handshakes on the same packet ID. The original `7cee919585` peer can duel without the metadata; such a match stays local. FDN symbol and cable-context framing is unchanged. The receipt-only `619951a7` development build used extended gameplay frames for all commands and is not a supported mixed-version peer. Legacy JSON lacks the required player UUIDs and stays local.

### Public interoperability fixture

The [synthetic native sender capture](../../../test/ndn-receipt/synthetic-vector.json) contains packet 24 and 25 payloads without their one-byte type prefixes, the exact SHA-256 signing inputs, both DER signatures, and separate PDN and NDN SPKI public keys. All identities and keys are disposable test data; never configure the fixture keys as production trust. Run from the repository root with Python 3 and OpenSSL:

```sh
python3 test/ndn-receipt/verify-synthetic-vector.py
```

The verifier checks both signatures and recomputes the saved receipt's binding to the exact signed object, including the origin signature and padding. It does not demonstrate an NDN storage commit or any backhaul delivery.
