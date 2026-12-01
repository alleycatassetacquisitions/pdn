# match-collection Specification

## Purpose

This specification defines the PDN side and the external Network Data Node (NDN) contract. PDNs play without an NDN or FDN. An FDN is an optional ordinary gameplay peer, not a record, login, or clock authority. The authorized NDN must verify and durably save the exact PDN-signed object before signing a saved receipt. The PDN verifies that receipt and commits its own saved mark before reusing a match slot. The receipt neither waits for nor proves onward delivery over Wi-Fi, LoRa or any other backhaul.

## Requirements

- The independent 32-slot `ndn_matches` queue accepts standalone matches only with a readable enrolled origin key, a ready custody route, safe storage, two distinct registered player UUIDs and a real match UUID. An unassigned team is nil and unavailable UTC is zero. Shootout bouts do not enter this queue.
- Demo, mixed-version and unrepresentable results stay in the bounded local JSON `matches` store. When signed admission is unavailable, refused, or cannot be confirmed, the PDN attempts that same local save without claiming NDN delivery. This does not clear a reservation or replace an uncertain signed-queue entry.
- A detected custody error is not an empty index, slot or offer. The signed queue and its marks use isolated flash so unrelated shared NVS writes cannot consume their drain space. Numbers do not wrap. Crash capture retains at most its newest ten independently of custody and legacy `sentSeq`.
- Only one object of each kind is pending at a time. No new relay record dispatch or software retry occurs during a match or shootout; an attempt already handed to the radio can finish. Receipt verification starts within 1,500 ms of the local offer attempt, at most once per lane per idle tick. If no mark commits, a later attempt is eligible after 12 seconds on an ESP-NOW-ready idle tick. Before marking, the PDN must still be able to read the exact committed object bound by the receipt. No FDN beacon, player context, radio success, or unsigned ACK can change a mark.

### Storage and recovery

On the supported 8 MiB layout the PDN claims the tail `[0x7E1000,0x800000)` only after successful shared NVS initialization and positive inventory, known boot selection and confirmation, and a successful app scan with no incompatible fallback. Alternate app slots must be empty or declare `pdn-custody-v3`. The first tail sector is a raw format marker; the other 30 sectors are custody NVS. Read the marker before mounting. An exact supported marker establishes ownership; otherwise only a positively read, entirely erased tail can be claimed. Do not mount an unmarked non-empty tail, even if the current table calls it unallocated. Historical factory/SPIFFS, experimental FDN layouts, and earlier draft custody can occupy the same bytes. These devices need supervised reconciliation, not app-only migration.

The origin key and crash history remain in shared NVS. A positively erased, empty shared store may create a private inventory anchor, but still needs a successful iterator scan. A missing iterator is not a completed inventory. Shared custody entries or even a historical empty custody namespace, incomplete inventory, unreadable storage, or incompatible/unknown boot state keep signed admission disabled. The firmware does not overlay shared custody or initialize the old tail. New results can still use local JSON when shared storage permits. Check installed and rescue images before any transition; v2 images reject the v3 OTA descriptor and are not compatible fallbacks.

The match reservation, offer intent and route each have replicas occupying more than half an NVS page per copy. The next match number is reserved before writing its payload. A surviving reservation without a recoverable matching payload blocks reuse; an indeterminate or failed read cannot authorize an append, release or replacement. The replicas protect evidence, not recovery of missing bytes. A signed offer must remain readable and exact to accept a receipt and mark its slot. The policy does not cover arbitrary or multi-sector flash destruction, firmware rollback outside the checked boot path, or complete erase.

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

**Origin:** ECDSA P-256 DER over `SHA256(ASCII("PDN-ORIGIN-RECORD-V1") || 00 || canonical_bytes)`, using the same key as staffed USB proof. A PDN commits the full signed object before sending and reloads the exact bytes after reboot. It does not use a fresh signature to replace an absent or ambiguous old object. An earlier artifact with an absent, stale or conflicting witness is not repaired automatically. Preserve the original storage and reconcile an authenticated backup or NDN evidence of the exact original artifact, pending record and prior route under supervision. If that evidence is unavailable, leave the lane blocked and keep new play local. The event field names the custody event, not the time of the record.

**Receipt:** ECDSA P-256 over `SHA256(ASCII("PDN-NDN-SAVED-v2") || ndn_mac[6] || SHA256(signed_object))`, with no NUL following the receipt domain. `signed_object` is the complete record payload excluding the transport sequence, including DER length, DER bytes and zero padding. The receive MAC must equal the configured NDN MAC. The legacy CRC covers record content only (polynomial `0x1021`, init `0`, no reflection or final XOR); sequence IDs and the CRC are not authenticators. The older v1 receipt signature and unsigned eight-byte ACK cannot release records.

Match content order: match UUID, hunter and bounty draw times (`u32` each), hunter and bounty player UUIDs, hunter and bounty team UUIDs, winner UUID, UTC milliseconds (`i64`). UUIDs are 16 raw bytes in text order. Crash content order: crash number and uptime milliseconds (`u32` each), reset reason (`u8`), PC and exception cause (`u32` each), task name (16 bytes) and commit hash (9 bytes). An empty task name means no dump details; with a task present, exception cause `0xffff` means unavailable.

### Staff provisioning and evidence retention

- At [staffed event check-in](../../../docs/staffed-origin-checkin.md), use the event UUID as the registry event. The NDN verifies the frame against the trusted event registry's `PDN` role, inventory UUID, label and public key, and the source MAC against the signed origin MAC. Never accept a first-airborne key. The NDN has a distinct key authorized only for saved receipts.
- Staff authenticate the initial event UUID, NDN MAC and uncompressed receipt public key out of band. In local `wifi_credentials.ini`, set `[ndn]` `event_id`, `mac_hex` (12 hex digits), `receipt_key_hex` (130 hex digits) and `allow_bootstrap = 1` only to seed a verified fresh custody store. Leave bootstrap disabled on routine OTA; image defaults do not replace a persisted pin. The exact previous staffed tuple is necessary for supervised recovery but cannot prove a missing pin, reservation, witness, or signed object. Supplying it does not unblock an ambiguous existing store. The route inputs are public but the local INI may contain credentials.
- Before signing, the NDN must verify the origin signature, authorized context and shape, and durably commit the exact signed object. Archive the exact object and receipt with immutable references to the authenticated event-scoped PDN binding and the authorized NDN receipt public key **and MAC**; neither the key nor MAC is in the receipt payload. Reissue only for the identical committed object. A different nonce/object is not a duplicate, even with the same record number. A failed save emits no receipt. See the [custody threat model](../../../docs/custody-threat-model.md).
- A valid signed receipt is the authorized NDN's attestation that it saved the exact object. It is not independent observation of that disk or proof of onward delivery.
- The signature gives origin attribution and integrity, not secrecy, opponent authentication, truthful score or authoritative time. Player/team values are gameplay claims, and UTC is an estimate based on the HTTP service's Date header, or zero. Neither can authorize scoring, identity, access, or time-sensitive decisions without corroboration. Unrelated gameplay and debug frames are not authenticated by the signatures.
- The original `7cee919585` gameplay shape is supported. New registered peers negotiate registration using an unused field in the original offer, then exchange reliable extended identity frames; once negotiated, there is no parallel or fallback ACK. An old or unregistered peer uses the original handshake and local JSON. FDN symbol/cable-context framing is unchanged. The experimental `619951a7` extended gameplay layout and the former draft's parallel extension are not negotiated protocols.

### Public interoperability fixture

The [synthetic native sender capture](../../../test/ndn-receipt/synthetic-vector.json) contains packet 24 and 25 payloads without their one-byte type prefixes, the exact SHA-256 signing inputs, both DER signatures, and separate PDN and NDN SPKI public keys. All identities and keys are disposable test data; never configure the fixture keys as production trust. Run from the repository root with Python 3 and OpenSSL:

```sh
python3 test/ndn-receipt/verify-synthetic-vector.py
```

The verifier checks both signatures and recomputes the saved receipt's binding to the exact signed object, including the origin signature and padding. It does not demonstrate an NDN storage commit or any backhaul delivery.
