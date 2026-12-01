# match-collection Specification

## Purpose

The Network Data Node (NDN) listens continuously on ESP-NOW and uses Wi-Fi and LoRa for backhaul. An FDN is an optional ordinary peer. PDNs remain playable offline. A PDN may reuse a match slot only after the NDN saves the exact record, sends a signed receipt, and the PDN verifies the signature and persists the local saved mark. This does not wait for or prove server delivery.

## Requirements

- New standalone matches with two distinct registered player UUIDs and a real match UUID enter the independent 32-slot `ndn_matches` queue. An unassigned team is nil and unavailable UTC is zero; neither is inferred. Shootout bouts do not enter the queue.
- Keep old JSON and new records lacking representable identity (including Demo) in the existing local-only `matches` queue; never reinterpret or retire them as NDN records. `match_ring` and `fdn_records` from experimental firmware are not read, migrated or erased; the latter may hold the only copy of a record.
- A full queue or write failure is logged and does not displace an unconfirmed match or block gameplay. Numbers do not reset upon wrap. Crash capture retains only its newest ten records regardless of receipt; its NDN saved mark is separate from historical `sentSeq`.
- Only one record of each kind is in flight. New offers and transport retries run only in ESP-NOW mode outside a match or shootout. Existing radio backoff applies; a receipt must arrive within 1500 ms of an offer. If none commits, offer again on a later safe tick after 12 seconds. No FDN beacon, player context, radio success, or unsigned ACK can change a mark.

### ESP-NOW encoding for the NDN signer

This is the proposed matching encoding, not a hardware interoperability result. Use normal ESP-NOW unicast on the PDN peer channel (currently 6), with a configured NDN MAC, not a discovery broadcast.

| Packet type | Payload (numbers little-endian unless noted) |
| --- | --- |
| `kCrashRecord` (23) | `seqId:u8`, `kind:u8=1`, `recordNumber:u32`, retained 42-byte crash payload |
| `kMatchRecord` (24) | `seqId:u8`, `kind:u8=2`, `recordNumber:u32`, retained 112-byte match payload |
| `kRecordAck` (25) | Legacy 8-byte prefix (`seqId:u8`, `kind:u8`, `recordNumber:u32`, `contentCrc:u16`) followed by `r[32]` and `s[32]`, unsigned big-endian, no DER or padding beyond the fixed width |

Apply ECDSA P-256 to `SHA256(ASCII(\"PDN-NDN-SAVED-v1\") || originPdnMac[6] || ndnMac[6] || kind:u8 || recordNumber:u32le || SHA256(content))`. The domain has no NUL. `content` is exactly the record bytes after the 6-byte envelope. `contentCrc` is CRC-16/XMODEM (polynomial `0x1021`, initial value `0x0000`, no reflection or final XOR), not authentication. Neither frame sequence ID participates in the signature.

Match content order: match UUID, hunter and bounty draw times (`u32` each), hunter and bounty player UUIDs, hunter and bounty team UUIDs, winner UUID, UTC milliseconds (`i64`). UUIDs are 16 raw bytes in text order. Crash content order: crash number and uptime milliseconds (`u32` each), reset reason (`u8`), PC and exception cause (`u32` each), task name (16 bytes) and commit hash (9 bytes). An empty task name means no dump details; with a task present, exception cause `0xffff` means unavailable.

The NDN must durably commit the record before signing. If an offer repeats the exact originating PDN, record kind, number and bytes, it may reissue the receipt for that committed copy; a failure to save must not produce a receipt. Backhaul state is irrelevant to signing. The PDN accepts only the configured NDN and exact outstanding record, persists its mark before making the slot reusable, and ignores a duplicate once the mark commits.

Use `[ndn]` in local `wifi_credentials.ini`: `mac_hex` is 12 hex digits and `receipt_key_hex` is 130 hex digits (`04 || X[32] || Y[32]`, SEC1 uncompressed P-256). Both are non-secret; leave empty to disable transport. Do not provision the NDN private signing key, an OTA key or a gameplay key on a PDN.

The new PDN match handshake carries real player/team UUIDs alongside the old short IDs in its existing ESP-NOW match packet. Both duel PDNs need this revision; the FDN symbol and cable-context packet layouts are unchanged. Legacy JSON lacks the UUID metadata and occurrence time, and is not auto-migrated. Do not erase NVS or reuse a device identity with reset sequence state when old custody remains outstanding.
