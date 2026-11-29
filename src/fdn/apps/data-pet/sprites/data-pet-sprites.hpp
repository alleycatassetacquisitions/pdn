#pragma once

#include <cstddef>
#include <cstdint>

/**
 * Artist sprites, generated into sprites.gen.cpp by scripts/png_to_xbm.py.
 * Each frame is keyed "{sprite_key}_{anim}_{frame}", e.g. "blob_baby_happy_0", and stored
 * as XBM rows. Until art lands the table is empty and DataPetArt draws placeholders.
 */
struct DataPetSpriteFrame {
    const char* key;
    uint8_t width;
    uint8_t height;
    const uint8_t* bits;
};

extern const DataPetSpriteFrame DATA_PET_SPRITES[];
extern const size_t DATA_PET_SPRITE_COUNT;

/** @return the frame with exactly this key, or nullptr. */
const DataPetSpriteFrame* findDataPetSprite(const char* key);
