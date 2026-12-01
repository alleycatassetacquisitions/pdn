# match-collection Specification

## Purpose

The PDN retains completed standalone matches on the device. Neither a PDN nor an optional FDN sends, collects or retires match records in this firmware. Record upload is disabled until an NDN interface is agreed.

## Requirements

### Requirement: Keep the canonical match queue format

The PDN SHALL append to the existing `matches` namespace (`count` and JSON `match_0` through `match_254`). It SHALL preserve existing bytes and recover an occupied slot beyond `count` after an interrupted or failed count write. At 255 records or when storage refuses a write, the PDN SHALL log the refusal without clearing older records or preventing play. Shootout results do not enter this queue. After a standalone result, the PDN enters its normal sleep cooldown without an upload state.

#### Scenario: A PDN finishes a match offline
- **WHEN** two PDNs finish a standalone duel without a network data node or FDN
- **THEN** each retains its local result and enters sleep without starting an HTTP upload

### Compatibility and NDN prerequisites

- Canonical JSON carries the match ID, legacy player IDs, raw draw times and winner slot. It has no authoritative UTC occurrence field, server player/team UUIDs as separate fields, or signed proof. Do not infer these fields or repack this history as the proposed 112-byte match ring. Import or export is a separate contract.
- Experimental `match_ring` and FDN `fdn_records` namespaces are not read, written or erased by this cutover. Preserve them separately on devices that ran experimental firmware; an FDN spool may contain the only copy.
- Agree on the ESP-NOW channel, protocol/version, discovery and collector trust, record framing and identity, and durable custody semantics with the NDN owner. A successful frame transmission or peer context exchange is not custody. Uncertain custody never permits retirement. Agree on retry, backpressure, replay and how UTC is represented when unavailable before enabling delivery.
- Do not revert to an older uploader without accounting for its destructive queue-clearing behavior and its inability to recover past a stale `count`.
