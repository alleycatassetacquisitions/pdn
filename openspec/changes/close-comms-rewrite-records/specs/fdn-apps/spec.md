## MODIFIED Requirements

### Requirement: Boot sequence, periodic FDN beacon, and app registration

At boot, the FDN SHALL display `"ALLEYCAT"` for `2000 ms` and mount its home app. Boot does not start a record upload or a record-discovery beacon.

#### Scenario: FDN displays 2000 ms splash at boot
- **WHEN** an FDN completes hardware initialization at boot
- **THEN** `"ALLEYCAT"` is displayed for `2000 ms` and the home app is mounted

### Requirement: Cabled background services on any Connected PDN

The FDN SHALL serve PDNs as follows:

- Whenever a PDN reaches the **Connected** state on either upstream serial jack and the FDN's UTC wall clock has been synchronized (`>= 2025-01-01T00:00:00Z`), the FDN SHALL propagate its current UTC epoch milliseconds to that PDN (`http-date-clock-sync`).

#### Scenario: Connected PDN receives UTC time
- **WHEN** a provisioned PDN connects to an FDN whose UTC clock is synchronized
- **THEN** the FDN propagates its UTC epoch milliseconds to the PDN

## REMOVED Requirements

### Requirement: Periodic Wi-Fi uplink for collected matches and crash logs
**Reason:** The FDN does not collect or upload match and crash records.
