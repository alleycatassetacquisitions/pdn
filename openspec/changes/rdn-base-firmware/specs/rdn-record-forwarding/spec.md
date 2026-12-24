## ADDED Requirements

Provisional. RDNs forward records and nothing more: the server verifies signatures, stores records and gives receipts. How records travel and how the server's reply reaches the PDN are not specified yet; this capability keeps records moving on the bench until they are, and is expected to be replaced.

### Requirement: Unknown senders first

An RDN SHALL drop a match or crash record frame whose radio source address the event registry does not list, before anything else is done with it. It SHALL count the drop and SHALL NOT log, publish or reply for it.

#### Scenario: A stranger's frame goes nowhere
- **WHEN** a radio the registry does not list sends record frames
- **THEN** the RDN publishes nothing, sends nothing back, and counts each frame as dropped from an unknown sender

#### Scenario: A PDN removed from the registry is a stranger
- **WHEN** a PDN's registry entry is removed and it then sends a record frame
- **THEN** the RDN drops and counts it as from an unknown sender

### Requirement: Forward unchanged

An RDN SHALL publish a record frame from a listed PDN to `mc/rdn/record/{id}/{kind}` at QoS 1, not retained, where `{id}` is the RDN's node id as two digits and `{kind}` is `match` or `crash` by packet type. The payload SHALL be a JSON object carrying the RDN's node id (`node`), the sender's MAC (`mac`, hex), the packet type (`type`) and the frame's bytes exactly as received (`frame`, hex), and nothing the RDN worked out from the frame. The RDN SHALL NOT parse, check, store or answer the frame.

#### Scenario: The bytes arrive intact
- **WHEN** a listed PDN sends a record frame while the broker session is online
- **THEN** the RDN publishes it once, its `frame` field decodes to exactly the bytes sent, and nothing is sent back to the PDN

### Requirement: No uplink, no forwarding

When the broker session is not online, or refuses the publish, an RDN SHALL drop a record frame from a listed PDN and count it. It SHALL NOT keep the frame to publish later and SHALL NOT reply to the sender; the PDN keeps its record.

#### Scenario: Offline frames are dropped and counted
- **WHEN** a listed PDN sends a record frame while the RDN has no broker session
- **THEN** the RDN publishes nothing, then or later, sends nothing back, and counts the frame as dropped offline

### Requirement: Counters

An RDN SHALL report in its telemetry how many record frames it forwarded, dropped from unknown senders and dropped offline.

#### Scenario: Every frame is counted once
- **WHEN** record frames arrive from listed and unlisted senders, with the session up and down
- **THEN** each frame adds one to exactly one of the three counters
