## Who does what

| Part | Owns |
| --- | --- |
| Station | What is on the reader and in the jack now. Writes what it is told and reads it back. Keeps nothing across a restart |
| Mission Control | The session: mode, step, form draft, player once known. Every decision, prompt and server call |
| Server | Bands, players and the links between them |

RDNs make no web requests, so the flow's "RU → CS" steps go station → Mission Control → server. Mission Control does the whole server conversation between one message from the station and one reply.

```
band + PDN on station ──scan──▶ Mission Control ──▶ server
                                      │  (operator, only if needed)
band and PDN written ◀──apply── Mission Control
station ──result──▶ Mission Control: "Registration complete"
```

## Band layout

One 16-byte MIFARE Classic block: block 124, the first of sector 31, factory key A. A 1K band has no sector 31, so bands must be 4K; a 1K reads as `band_unreadable`. One block is one write, so the code and event tag cannot be written separately.

| Bytes | Field | Value |
| --- | --- | --- |
| 0–1 | Magic | `41 43` ("AC") |
| 2 | Layout version | `1` |
| 3–6 | Player code | Four ASCII digits |
| 7–12 | Event tag | First 6 bytes of the event UUID |
| 13 | Reserved | `0` |
| 14–15 | CRC-16 | Over bytes 0–13, little-endian (`crc16.hpp`) |

- `band_id` is the tag's own UID, in upper-case hex. It is never written.
- A wrong magic, version or CRC reads as "no player code", so a write cut short is harmless.
- The station gets the event from `RdnConfig.event_id`, which it already receives. With no event set it refuses to register and says so.

## Station and Mission Control

Protobuf over MQTT, QoS 1, not retained. `{id}` is the station's two-digit node id.

To Mission Control the station is its own device, not an RDN: kind `ldn` in the `mc/{kind}/…` scheme, client id `ldn-{id}`. It still joins the RDN tree, so an RDN and an LDN never share a node id.

| Topic | Direction | Message |
| --- | --- | --- |
| `mc/ldn/registration/{id}/scan` | station → MC | `BandScan`: sent when the band or the PDN changes |
| `mc/ldn/cmd/device/{id}/registration` | MC → station | `RegistrationApply` |
| `mc/ldn/registration/{id}/result` | station → MC | `RegistrationResult` |

The rest of its topics are the RDN's (`rdn-base-firmware/design.md`) under `mc/ldn`, with the same payloads: `status/{id}`, `status/{id}/pb`, `cmd/all/#`, `desired/device/{id}/config`, `desired/registry/#` and `record/{id}/{kind}`. Commands for one station are on `cmd/device/{id}/#`, as for Mission Control's other kinds; RDNs are still on `cmd/{id}/#`. A command to `mc/rdn/cmd/all` does not reach an LDN.

Mission Control must therefore follow `mc/ldn/status/#` and publish each station's `RdnConfig` on `mc/ldn/desired/device/{id}/config`. Without that config a station has no event and refuses every apply.

The messages are defined in `lib/alleycat-server/proto/rdn-registration.proto`. Four rules matter to both sides:

- `scan_id` names one placement of a band. The station writes nothing for an apply whose `scan_id` is not the band on the reader now, so a band swapped at the last moment is never given someone else's player. An empty reader has a `scan_id` too: an apply that answers it with `write_pdn` is for the PDN alone, and one without is refused.
- `clear_band` makes the band on the reader blank: 16 zero bytes in its one block, with the same checks, read-back and tries as a write. It needs no code and no event, and the result's `player_code` is empty.
- `band_unreadable` means a band is there but would not read. Mission Control asks for it to be placed again and does not treat it as blank.
- After a broker reconnect the station sends the current scan again with the same `scan_id`, so Mission Control must take a repeated scan as the same one.

The mode is not sent to the station. It reports what is there, and Mission Control waits for what the mode needs. Each operator terminal is bound to one station.

## What Mission Control does with a scan

| Band | Server says | Then |
| --- | --- | --- |
| Any | Deactivated | Alert, then assign (step 6) |
| Any | Linked to a player in this event | Use the server's player. No operator |
| Current or older event | No link | Look up event tag and code, ask "Is this the right player?" (step 4). Yes: link, then apply. No: assign |
| No code | No link | Assign (step 6) |
| Current event | No answer | Use the band's code. No operator |
| Older event or no code | No answer | "Server unavailable", keep the session, allow retry |

One server call answers both "is it deactivated?" and "whose is it?", so checking the owner costs no extra hop.

A PDN with a player is rejected before any server call unless its code matches the saved session.

### Saved session

Kept by Mission Control on disk, keyed by `band_id`. It carries a `request_id`, made when the operator opens the form and sent with every retry, so the server can return the player it already created instead of a second one.

## Server

| Route | Does |
| --- | --- |
| `GET /bands/{band_id}` | Active or deactivated, and the linked player. 404 means the band is unknown, and nothing else |
| `POST /bands/{band_id}/link` | Links to an existing player |
| `POST /players` with `band_id` and `request_id` | Creates and links in one transaction. A repeated `request_id` returns the first result |
| `GET /players/by-band-code?event_tag=&code=` | Finds the player on an older band |

Both linking routes run the flow's step 6 in one transaction: remove the band's old link, deactivate the player's other active band, link and activate, and log. Two partial unique indexes back the rules: one active band per player, one player per band.

**Returning players.** A player belongs to one event on the server, so a past player needs a record in this event, with the same code. CORRECT uses that record, or creates it from the past one in the same transaction as the link. The band then keeps its code and gets the current event tag.

For that to hold, a new player must never get a code from a past event. Today codes are handed out from 1 in each event. Before registration opens, every past code goes into `reserved_pdn_codes`, which allocation already skips; creating a returning player is the one path that may use a reserved code. `0001` to `9999` then covers every player across all events.

## Station and PDN

Either jack of the board works, to either jack of a PDN. Which PDN jack the cable ends in decides which of the two lines the PDN sends on, so the station listens on each jack both ways round, 100 ms at a time, and sends nothing until it hears a PDN. The existing cable HELLO gives each side the other's radio address. The station sends it as `DeviceType::LDN`, and a PDN that hears one notes the station and opens no link to it, because a station takes no part in chains or matches. Two new ESP-NOW packets follow, accepted only from the device on the cable:

| Packet | Direction | Carries |
| --- | --- | --- |
| `kStationQuery` (27) | station → PDN | Protocol version; a player code, the time and the player, or none to only ask |
| `kPdnPlayerState` (28) | PDN → station | Not ready, no player, or has a player and its code |

- The PDN counts as having no player while it is on its Pairing Code screen, and only then accepts a player. It then goes straight to its Welcome screen, with no Wi-Fi and no server call. A code typed by hand is still looked up on the server.
- The player is the server's own `DevicePlayerResponse`, byte for byte. Mission Control puts it in the apply and the station passes it on unread, so a new field in it needs no station change. It may be up to 1024 bytes, which fits one ESP-NOW frame.
- The time goes with it because a PDN otherwise sets its clock from the server's reply, and match records need it.
- Before that screen and with no player yet, the PDN answers "not ready". The station reports no PDN state until it changes.
- The PDN's reply with the new code is the read-back. The station sends the player every 200 ms until it comes, for up to 3 s.
- The band is written first, then the PDN. With no band on the reader only the PDN is written, and the result's `band_id` is empty. A band placed meanwhile waits: the PDN's result goes out first, then the band's scan with a new `scan_id`.
- The random player id a PDN makes at startup is never reported.
- The station reports success once the PDN holds the player. One that does not decode is not taken, and ends as `OUTCOME_PDN_WRITE_FAILED`.
