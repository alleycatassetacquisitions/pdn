# fdn-apps Specification

## Purpose

The FDN is an optional player-facing peer for proximity, cabled gameplay and symbol-match. Its own hack-result reporting is an optional HTTP feature; it is not custody of PDN records. It is not required for PDN boot, play or local record capture.

## Requirements

### Requirement: Boot sequence, periodic FDN beacon, and app registration

At boot, the FDN SHALL display its splash screen, begin periodic peer-to-peer identity broadcasts, and mount its home app:

- At boot the FDN SHALL display `"ALLEYCAT"` for `2000 ms`, begin player-info broadcasts and mount `symbol-match`. It SHALL NOT start a crash upload.
- Proximity broadcasts identify a game peer and do not advertise a collector role.

#### Scenario: FDN boots as a game peer
- **WHEN** an FDN completes hardware initialization at boot
- **THEN** it displays the splash, starts peer discovery, and mounts the symbol-match app

### Requirement: Cabled peer services are not upstream services

The FDN SHALL retain the existing cabled peer context and gameplay behavior. The legacy UTC field is reserved and zero. Connecting a jack SHALL NOT collect, acknowledge or retire match or crash records.

### Requirement: Idle screen and RSSI-tiered proximity detection

While mounted in the `idle` app's default idle state, the FDN SHALL listen for wireless PDN proximity broadcasts and serial-jack PDN connections:

- On mounting the idle state, the FDN SHALL clear its LEDs and display `"ALLEYCAT"`.
- When the FDN receives a wireless player-info broadcast from a PDN while in the idle state, it SHALL transition to the player-detected state, display `"PLAYER"` / `"NEARBY"`, and run a blue vertical-chase LED animation whose brightness and duration are scaled by the last received RSSI tier:
  - **Strong (`RSSI > -50 dBm`)**: brightness `255`, duration `5000 ms`
  - **Medium (`-65 dBm < RSSI <= -50 dBm`)**: brightness `150`, duration `2500 ms`
  - **Weak (`RSSI <= -65 dBm`)**: brightness `80`, duration `2500 ms`
- When the player-detected timer expires without a serial-jack connection, the FDN SHALL transition back to the idle state.
- If a PDN establishes a connected link, handle it through the existing game app routing.

#### Scenario: Strong proximity signal triggers 5-second full-brightness alert
- **WHEN** an FDN in the idle state receives a wireless player-info packet at `-42 dBm`
- **THEN** the FDN enters the player-detected state, displays `"PLAYER"` / `"NEARBY"` with brightness `255` for `5000 ms`, and returns to the idle state when the timer expires

#### Scenario: Weak proximity signal triggers 2.5-second dim alert
- **WHEN** an FDN in the idle state receives a wireless player-info packet at `-72 dBm`
- **THEN** the FDN enters the player-detected state, displays `"PLAYER"` / `"NEARBY"` with brightness `80` for `2500 ms`, and returns to the idle state when the timer expires

### Optional player-facing server calls

The legacy desk idle app may upload its own hack results (`fdn_hacks`) over HTTP. This path remains separate from PDN match and crash collection. Proposed cabled desk registration is not implemented on this lineage and would not make the desk a collector.
