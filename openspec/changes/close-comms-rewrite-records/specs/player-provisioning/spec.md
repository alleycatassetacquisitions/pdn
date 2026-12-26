## RENAMED Requirements

- FROM: `### Requirement: Unprovisioned PDN state and prohibition of offline or PDN Wi-Fi registration`
- TO: `### Requirement: Direct PIN entry until staffed registration is available`

## MODIFIED Requirements

### Requirement: Direct PIN entry until staffed registration is available

- After boot the PDN SHALL show PIN entry. No server profile is installed until the player service returns a valid response.
- A nonzero PIN SHALL start direct lookup over Wi-Fi. A rejection SHALL return to PIN entry without installing a profile.
- Only `0000` SHALL open role selection. A release build uses the nil player UUID and Demo name. A test build uses the MAC-derived test UUID and Test name.
- Firmware seeding and reception SHALL remain available at PIN entry.

#### Scenario: Direct lookup
- **WHEN** the player submits a nonzero PIN
- **THEN** the PDN requests the player profile and uses the service-assigned role on success

#### Scenario: Demo or test identity
- **WHEN** the player submits `0000` and confirms a role
- **THEN** the PDN applies the build's identity and enters the hub without a lookup

#### Scenario: Holding secondary button for 5 seconds on provisioning screen starts firmware seeding
- **WHEN** a user releases and holds the secondary button for `5000 ms` on the PDN provisioning screen
- **THEN** the PDN enters the firmware distribution seeding state (`firmware-distribution`)

## ADDED Requirements

### Requirement: Test-only registration

On the role-selection path, a test-build or simulated PDN SHALL register itself with a test player UUID derived from its MAC address, which never equals a server-issued player UUID, so its matches carry that identity in local storage. A release build SHALL contain no such path. Test builds SHALL NOT be flashed to event devices.

#### Scenario: Two test PDNs record a match naming both
- **WHEN** two test-build PDNs with different MAC addresses each submit `0000`, confirm a role and finish a match
- **THEN** each stores a match record naming both test player UUIDs
