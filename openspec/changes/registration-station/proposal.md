## Why

Players register at a booth and carry their identity on an NFC band. No device links a band to a player or puts a player on a PDN from a band. The registration station does both, on PDN boards too damaged to be PDNs.

Status: flow and decisions set 2026-12-25. The server routes and the MQTT topics still need their owners' agreement.

## What Changes

- **Station**, the Linking Data Node or LDN (this repository, `esp32-s3_ldn_*`): reads and writes bands, talks to the PDN in its jack, and reports to Mission Control over the RDN network.
- **PDN** (this repository): tells a station whether it has a player, and accepts a player code from one as if it had been typed.
- **Mission Control** (MissionControl-Recoded): owns the registration session and the operator's screens, and makes every server call.
- **Server** (alleycat-rs): stores bands and links them to players.

## Decisions

| | Decision |
| --- | --- |
| PDN already has a player | Rejected, unless it matches this band's saved session. Handing a PDN in powers it off, which clears its player, so a PDN must not save one |
| Band and server disagree | The server wins and the band is rewritten |
| Speed | One message up and one down for a band that needs no operator |
| Older band confirmed by the operator | Linked on the server before the band is written |
| Returning player | Keeps the code from the past event; the band is rewritten with the same code and the current event tag |
| Player codes across events | A code used at any event is never given to someone else. An older band is looked up by event tag and code together |
| Current code, no server link | The operator confirms the player, as for an older band |
| Complete | When the band is written and the PDN has the code. It does not wait for the PDN's own fetch |
| Side | The operator picks Hunter or Bounty on the new-player form |
| No band | Normal registration: the operator enters the player's details, the server assigns a code, and the code is typed into the PDN. The station is not involved |

The last row differs from the event handoff (`08-registration.md`, change of 12-23), which has a station deliver the code and nobody type it.

## Non-goals

Player data beyond the code. Bands other than MIFARE Classic. Protecting band contents: a band is a shortcut to a server record, never proof of identity.

## Capabilities

New: `registration-station`. Modified: `player-provisioning` (a PDN accepts its code from a station).
