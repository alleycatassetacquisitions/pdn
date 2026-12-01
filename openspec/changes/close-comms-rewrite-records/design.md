## Local records

- Both PDN and FDN capture crashes in a 10-slot local ring and expose retained records over the USB `CRASHLOG` command. Neither sends crash records over the radio or HTTP.

- The PDN keeps a 32-slot match ring. While all slots hold pending matches it logs a new match as not stored, without blocking gameplay.
- Each ring can read the oldest readable record above its persisted watermark without advancing it; an unreadable slot is skipped. Neither uses wireless discovery or acknowledgements to move the watermark.
- Older-firmware JSON matches stay untouched in the `matches` namespace.

## Decisions

- **Boot-time `nvs_flash_erase`** on `NO_FREE_PAGES`/`NEW_VERSION_FOUND` stays: it is not a flash step, and neither fires with the current IDF and table. A framework bump must re-check it.
