## ADDED Requirements

### Requirement: The server owns band links

A band's player SHALL be the one the server links it to. The code on a band SHALL be used only when the server does not answer and the band carries the current event's tag. A server that does not answer SHALL NOT be treated as "not found".

#### Scenario: A reassigned band still holds its old code
- **WHEN** a band is scanned whose code differs from the player the server links it to
- **THEN** the server's player is used and the band is rewritten

#### Scenario: The server is down and the band is blank
- **WHEN** a band with no code is scanned and the server does not answer
- **THEN** Mission Control shows "Server unavailable", keeps the session and allows a retry

### Requirement: A returning player keeps their code

When the operator confirms the player on an older band, the player SHALL keep the code they had, and the band SHALL be rewritten with that code and the current event's tag. A code used at a past event SHALL NOT be given to a new player.

#### Scenario: A band from a past event
- **WHEN** a band with code `0042` and a past event's tag is scanned and the operator confirms the player
- **THEN** the player is linked in this event as `0042` and the band holds `0042` with the current event's tag

### Requirement: A PDN with a player is rejected

In PDN + BAND mode a PDN that has a player SHALL be rejected with "PDN already registered", unless its code matches the band's saved session. A PDN SHALL lose its player when it is powered off.

#### Scenario: A returned PDN is reused
- **WHEN** a PDN that was powered off at hand-in is plugged into a station
- **THEN** it reports no player and registration continues

### Requirement: Band writes are whole and checked

The station SHALL write the player code and event tag in one block and read them back before reporting success. It SHALL skip the write when the band already holds them.

#### Scenario: The band is lifted during a write
- **WHEN** the band leaves the reader before the read-back
- **THEN** the station reports it, the session is kept, and rescanning the band resumes it

#### Scenario: Another band takes its place
- **WHEN** a different band is found on the reader before the write
- **THEN** nothing is written to it, and the station reports the first band as removed

#### Scenario: A late apply for an earlier band
- **WHEN** an apply for an earlier band arrives while the current one is being read or written
- **THEN** it is refused, and the work on the current band goes on

### Requirement: A band can be made blank

The station SHALL clear the band on the reader when an apply for the current scan asks for it, with or without an event, and SHALL read it back blank before reporting success. A clear that also carries a player SHALL be refused.

#### Scenario: A cleared band is used again
- **WHEN** a registered band is cleared, lifted and placed again
- **THEN** it is announced with no player code, and a new player can be written to it

#### Scenario: Another band takes its place during a clear
- **WHEN** a different band is found on the reader before the clear
- **THEN** nothing is written to it, and the station reports the first band as removed

### Requirement: A PDN can be written without a band

With no band on the reader, the station SHALL write the PDN alone when an apply for the current scan asks for the PDN, and SHALL refuse any other apply. It SHALL NOT write the reader.

#### Scenario: Only a PDN is plugged in
- **WHEN** an apply with a player and `write_pdn` answers a scan with no band
- **THEN** the PDN receives the player, and the result names no band

#### Scenario: A band is placed during the write
- **WHEN** a band is placed on the reader while the PDN is being written
- **THEN** the PDN's result is sent with the original `scan_id`, and then the band is announced with a new one

### Requirement: One submission makes one player

Retrying a registration SHALL NOT create a second player.

#### Scenario: The reply to a new player is lost
- **WHEN** Mission Control resends a submission the server already completed
- **THEN** the server returns the player it created the first time

### Requirement: No operator for a known band

A band the server links to a player in the current event SHALL complete with no operator action, one message from the station and one reply.

#### Scenario: A returning player
- **WHEN** a player with a linked band plugs in a PDN with no player and taps
- **THEN** the PDN receives the player and Mission Control shows "Registration complete"
