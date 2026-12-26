## 1. Agree

- [x] 1.1 Answer the open questions in `design.md`
- [ ] 1.2 Agree the routes with the server's owners and the topics with Mission Control's

## 2. Station, BAND ONLY

- [x] 2.1 Reader, wiring and band read and write
- [x] 2.2 Band layout codec and native tests
- [x] 2.3 Messages, topics and the station's scan, apply and result, with native tests
- [x] 2.4 Bench: a real band through a real broker
- [x] 2.5 Topics moved from `mc/rdn` to the station's own kind, `mc/ldn`

## 3. Server

- [ ] 3.1 Bands table, link log and indexes
- [ ] 3.2 The four routes, `request_id` included
- [ ] 3.3 Reserve past events' codes; bring a returning player into this event with their code

## 4. Mission Control

- [ ] 4.1 Band proxy routes in Master Control Server
- [ ] 4.2 Station binding, saved sessions and the step 3 to 6 logic
- [ ] 4.3 Panel: mode, live station status, older-band prompt, new-player form with side, assign to new or existing player
- [ ] 4.4 Kind `ldn`: presence, status report and `RdnConfig` in Data Node Nexus; the kind in Broadcast Group Controller

## 5. PDN + BAND

- [x] 5.1 Station: either jack, either way round, and cable handshake
- [x] 5.2 PDN: `kStationQuery` and `kPdnPlayerState`, native tests
- [x] 5.3 Bench: a player from the panel to a real PDN with no band
- [ ] 5.4 Bench: band and PDN together; the other jacks
- [ ] 5.5 Bench: unplug and lift at every step, server down, Mission Control down
