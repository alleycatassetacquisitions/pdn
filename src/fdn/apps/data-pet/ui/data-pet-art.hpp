#pragma once

#include <cstdint>

#include "apps/data-pet/ui/data-pet-canvas.hpp"

/**
 * What the creature and egg look like. Lookup order for a creature, first hit wins:
 *   1. artist frame "{sprite}_{anim}_{frame}"  2. "{sprite}_{anim}_0"
 *   3. "{sprite}_idle_{frame}"                 4. the placeholder blob
 * The placeholder reads the sprite key for its build (baby, teen, adult, chonk, zoomer),
 * so every key the server sends draws something.
 */
namespace DataPetArt {

/** @p anim is a mood key (happy, hungry, ...) or a reaction animation (eat, play). */
void drawCreature(DataPetCanvas& canvas, const char* spriteKey, const char* anim,
                  int centerX, int centerY, uint32_t frame);

/** @p cracks is 0..3; @p wobble is a small signed lean. */
void drawEgg(DataPetCanvas& canvas, int centerX, int centerY, int wobble, int cracks);

}  // namespace DataPetArt
