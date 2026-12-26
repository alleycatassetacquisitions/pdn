## MODIFIED Requirements

### Requirement: Bounded persistent match ring buffer and collection watermark on PDN

Every completed standalone 1v1 match SHALL be persisted on the PDN in a bounded non-volatile ring buffer in binary form, in its own storage area, alongside a monotonic sequence counter and collection watermark:

- Each persisted match SHALL increment the persisted `match_sequence_number` by `1` (starting at `1`) and write the binary match record, which names both player UUIDs, into a `32`-slot circular buffer indexed by `(match_sequence_number - 1) mod 32`.
- Binary match records containing raw 16-byte UUIDs (which may include `0x00` bytes) SHALL round-trip through non-volatile storage without null-byte truncation.
- While `32` matches are pending, the PDN SHALL NOT persist a new match and SHALL log the refusal; a pending match is never overwritten, and gameplay is not blocked.
- A shootout match SHALL NOT be persisted. Every other finalized match below the storage limit SHALL be persisted as recorded, including one with a nil player UUID, the same player UUID on both sides, or no agreed winner.
- The PDN SHALL persist a separate `collected_high_water_mark` (initially zero). If it exceeds the newest sequence, treat all retained records as pending. Use the sequence immediately before the oldest retained slot as the effective mark, or zero for an empty ring. Reads SHALL NOT write this repair. Before appending, persist the repair or refuse the append. A full pending ring still refuses new matches. An explicit collection through sequence M frees retained records up to and including M.

#### Scenario: A full ring does not overwrite a pending match
- **WHEN** a PDN has 32 pending matches (`1..32`) and finishes a 33rd standalone match
- **THEN** the 33rd match is not stored, `match_sequence_number` stays `32`, and matches `1..32` remain pending in ascending order

#### Scenario: Binary UUIDs containing zero bytes round-trip intact through storage
- **WHEN** a match record whose 16-byte match UUID, player UUIDs, or team UUIDs contain `0x00` bytes is written to and read back from non-volatile storage
- **THEN** all 16 bytes of every UUID and all numeric fields read back identically without null-byte truncation

### Requirement: FDN protobuf batch encoding and upload to server

- A batch SHALL contain between `1` and `100` match records; a request with `0` or more than `100` matches SHALL be rejected locally without queuing an HTTP request. The codec does not schedule uploads.
- For each match record in the batch, the codec SHALL write:
  - the match UUID, both player UUIDs (`player_a_id` and `player_b_id`), and the winner UUID (`winner_player_id`) formatted as lowercase `8-4-4-4-12` hexadecimal text;
  - each player's team UUID (`player_a_team_id`, `player_b_team_id`) as lowercase `8-4-4-4-12` hexadecimal text if and only if that team UUID is not nil;
  - both players' raw reaction times (`player_a_draw_time_ms`, `player_b_draw_time_ms`) as unsigned 64-bit millisecond values (`0..INT64_MAX`) and the UTC occurrence timestamp (`occurred_at_unix_ms`), marked present on the wire even when their numeric value is `0`.

#### Scenario: Batch encoding preserves raw reaction times and the effective-time winner
- **WHEN** a caller encodes 2 matches, including one with a boost-adjusted winner whose raw time is `210 ms` against the opponent's `195 ms`, and one nil team UUID
- **THEN** the protobuf contains both unsigned raw reaction times and the boost-adjusted winner's `winner_player_id`, and omits the nil team UUID

#### Scenario: Batch count outside 1..100 is rejected without queuing HTTP
- **WHEN** a caller attempts to encode a match upload batch with `0` or `101` records
- **THEN** the request is rejected locally and no HTTP request is queued

## ADDED Requirements

### Requirement: Matches stored by older firmware are kept

A PDN SHALL keep matches stored by older firmware in their original storage unchanged.

#### Scenario: Update over older-firmware matches
- **WHEN** this firmware first boots on a PDN holding 5 matches stored by older firmware and plays a match
- **THEN** the 5 older matches are still stored byte for byte

## REMOVED Requirements

### Requirement: PDN-to-FDN match transfer, FDN spool bounds, and watermark advancement
**Reason:** Match storage and the watermark are local; the firmware does not relay or acknowledge records.
