## MODIFIED Requirements

### Requirement: Connected PDN provisioning vs. symbol-match routing

On an FDN input jack, a connected unprovisioned PDN may explicitly opt into the desk. Otherwise the FDN stays in symbol match. A tap at a responding reader belongs to the displayed jack and its current opt-in; the PDN must accept the offered transaction. The desk uses its own UTC and verified HTTPS for the UID lookup, then delivers the profile and key on that jack according to `player-provisioning`.
- **Provisioned PDN (its connection context reports an applied profile, the demo profile included)**:
  - The FDN boots into the `symbol-match` app (`symbol-match`) and stays in it, so connected provisioned players can play the dual-jack symbol-matching hacking puzzle and reveal the FDN's codeword; the registration screen gives way to it once no PDN waits to register, no lookup runs and no result holds.
  - The registration screen SHALL NOT interrupt the 30-second codeword success hold.

#### Scenario: Unprovisioned PDN connected to FDN is provisioned on credential scan
- **WHEN** an opted-in PDN accepts the displayed jack's tapped transaction
- **THEN** the FDN shows `"WELCOME"` only after a matching cable confirmation for the applied key and profile

#### Scenario: Provisioned PDN connected to FDN routes to symbol-match app
- **WHEN** a provisioned PDN connects to an FDN serial jack
- **THEN** symbol match runs on the FDN for puzzle play

## ADDED Requirements

### Requirement: Registration screen for band taps

While an opted-in PDN waits or its lookup/result is active, the FDN shows the desk screen except during the symbol codeword hold: `"TAP BAND"` over the jack label, `"NO READER"` if the reader does not answer, or `"LOOKING"` / `"UP"` during lookup. No PIN is asked for.

#### Scenario: Turn's jack is named
- **WHEN** a compatible, unprovisioned PDN opts in from the secondary jack and the reader responds
- **THEN** the FDN displays `"TAP BAND"` / `"JACK 2"`

#### Scenario: Missing reader is shown
- **WHEN** an unprovisioned PDN opts in on the primary jack and the band reader does not answer
- **THEN** the FDN displays `"NO READER"` / `"JACK 1"` and registers nobody

#### Scenario: Screen gives way once nobody waits
- **WHEN** the last opted-in PDN leaves and no lookup or result is active
- **THEN** the FDN returns to symbol match

### Requirement: Registration result screens

A lookup's result SHALL stay on screen for `3000 ms`: `"WELCOME"` over the player's name on confirmation; `"UNABLE TO"` / `"ISSUE KEY"` for no usable key; `"SEE DESK"` over the jack label for no linked player; `"SERVER"` / `"NOT TRUSTED"` for non-`https://` or failed TLS; `"PDN LEFT"` over the jack label if the PDN leaves before profile send; after send, see Registration waits for the PDN's confirmation; otherwise `"UNABLE TO"` / `"LOCATE ASSET"`.

#### Scenario: Profile without a key
- **WHEN** the server answers a tap with a profile and no record key
- **THEN** the FDN displays `"UNABLE TO"` / `"ISSUE KEY"` for `3000 ms` and registers nobody

#### Scenario: Unlinked band sends the player to the desk
- **WHEN** the server answers `404` to a tap for the primary jack
- **THEN** the FDN displays `"SEE DESK"` / `"JACK 1"` for `3000 ms`

### Requirement: Registration waits for the PDN's confirmation

After settlement of the final DATA write, the FDN shows `"SENT"` / `"WAITING"` while awaiting a matching confirmation. Generic profile contexts never confirm registration. DATA and CONFIRM share the same exclusive `10,000 ms` deadline, measured from when the HTTPS response is ready. The FDN drains controls visible to the selected UART before credential writes, and bounds HTTPS response reads per device-loop pass. Matching withdrawal and observed HELLO session turnover revoke DATA before the writer takes it; a frame already acquired cannot be recalled. A valid CONFIRM received before turnover still counts; a CONFIRM from the old transaction received after turnover does not.

#### Scenario: PDN confirms its profile
- **WHEN** the opted-in PDN on the primary jack confirms the matching cable transaction before its deadline
- **THEN** the FDN displays `"WELCOME"` over the player's name for `3000 ms`

#### Scenario: PDN unplugged before it confirms
- **WHEN** the PDN on the primary jack is observed leaving after the final chunk was written and before it confirms
- **THEN** the FDN displays `"UNCONFIRMED"` / `"CHECK PDN"` and never `"WELCOME"`

#### Scenario: No confirmation in time
- **WHEN** the delivery deadline passes after the final chunk was written but without the matching confirmation
- **THEN** the FDN displays `"UNABLE TO"` / `"CONFIRM"` and never displays `"WELCOME"`

#### Scenario: Another PDN or a generic profile does not confirm
- **WHEN** the FDN is waiting on the primary jack and sees a confirmation on the other jack, a wrong transaction, or any generic profile update
- **THEN** the FDN keeps displaying `"SENT"` / `"WAITING"`
