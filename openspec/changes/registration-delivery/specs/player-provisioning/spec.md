## MODIFIED Requirements

### Requirement: Staffed lookup is scoped to a displayed cable turn

An FDN queues only a connected, unregistered PDN that opted in on that physical input jack. A tap uses the last rendered turn only if it still names the live head and its join. The PDN must accept that tap's offer on the same cable before the desk issues HTTPS. A quiet interval past the HELLO deadline or a peer replacement ends the session even when a matching MAC returns before the next loop. A stale radio context or generic registered bit does not authorize a tap or confirm an answer. With no compatible opting-in peer or no responding reader, there is no usable turn; ordinary PIN, Demo and symbol play do not depend on a reader.

### Requirement: Desk HTTPS response is bounded and expires

Look up the UID alone over verified HTTPS. Never log or persist it. Check the bound session and the lookup's 15-second deadline at dispatch and response acceptance. The client stops buffering before a body exceeds 4096 bytes, including chunked bodies. Keep the existing bounded profile and 32-byte record key rules. An omitted team is allowed; an explicitly nil team UUID is not. A valid player UUID with no name is valid. A failure issues no key.

### Requirement: Deliver and confirm one tap on its physical cable

Join, leave, offer, accept, ready, pull, data, failure and confirmation are serial application messages. Result chunks carry the join and the tap ID and respond only to the exact next offset requested on that session. The owned result buffers are wiped on completion, expiry or disconnect. The desk accepts a matching confirmation only after the full delivery has been requested; a compatible PDN sends it only after committing that key and profile. Radio sender MAC and the RF turn hint are not authentication. The trusted boundary is the staffed physical cable and selected desk; the protocol does not authenticate a malicious device that physically controls that cable.

The desk requires compatible firmware on both ends. Extended PDN and FDN context sizes also affect ordinary peer HELLO completion with older images. There is no stock band reader and no deployment, uploader or record custody in this change.
