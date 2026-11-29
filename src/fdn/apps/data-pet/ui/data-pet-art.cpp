#include "apps/data-pet/ui/data-pet-art.hpp"
#include "apps/data-pet/sprites/data-pet-sprites.hpp"

#include <cstdio>
#include <cstring>
#include <initializer_list>

const DataPetSpriteFrame* findDataPetSprite(const char* key) {
    if (key == nullptr) {
        return nullptr;
    }
    for (size_t i = 0; i < DATA_PET_SPRITE_COUNT; ++i) {
        if (std::strcmp(DATA_PET_SPRITES[i].key, key) == 0) {
            return &DATA_PET_SPRITES[i];
        }
    }
    return nullptr;
}

namespace {

bool has(const char* text, const char* part) {
    return text != nullptr && std::strstr(text, part) != nullptr;
}

const DataPetSpriteFrame* findFrame(const char* spriteKey, const char* anim, uint32_t frame) {
    if (DATA_PET_SPRITE_COUNT == 0 || spriteKey == nullptr || *spriteKey == '\0') {
        return nullptr;
    }
    char key[64];
    const char* animName = (anim != nullptr && *anim != '\0') ? anim : "idle";
    // Artist sets have 2 frames per animation; any extra are used when present.
    const uint32_t animFrames[] = {frame % 4, frame % 2, 0};
    for (uint32_t candidate : animFrames) {
        std::snprintf(key, sizeof(key), "%s_%s_%u", spriteKey, animName, static_cast<unsigned>(candidate));
        if (const DataPetSpriteFrame* found = findDataPetSprite(key)) {
            return found;
        }
    }
    const uint32_t idleFrames[] = {frame % 2, 0};
    for (uint32_t candidate : idleFrames) {
        std::snprintf(key, sizeof(key), "%s_idle_%u", spriteKey, static_cast<unsigned>(candidate));
        if (const DataPetSpriteFrame* found = findDataPetSprite(key)) {
            return found;
        }
    }
    return nullptr;
}

struct BlobShape {
    int rx;
    int ry;
    bool ears;
};

BlobShape shapeFor(const char* spriteKey) {
    if (has(spriteKey, "chonk")) return {17, 11, false};
    if (has(spriteKey, "zoomer")) return {12, 13, true};
    if (has(spriteKey, "baby")) return {9, 8, false};
    if (has(spriteKey, "teen")) return {12, 11, false};
    return {14, 12, false};
}

void drawEyes(DataPetCanvas& canvas, int cx, int cy, const BlobShape& shape, bool closed) {
    const int eyeY = cy - shape.ry / 4;
    const int eyeDx = shape.rx / 3 + 1;
    const int size = shape.rx >= 12 ? 3 : 2;
    for (int side : {-1, 1}) {
        const int x = cx + side * eyeDx - size / 2;
        if (closed) {
            canvas.hline(x - 1, eyeY + size / 2, size + 2);
        } else {
            canvas.fillRect(x, eyeY, size, size);
        }
    }
}

void drawMouth(DataPetCanvas& canvas, int cx, int cy, const BlobShape& shape, const char* anim,
               uint32_t frame) {
    const int y = cy + shape.ry / 3 + 1;
    if (has(anim, "eat")) {
        if (frame % 2 == 0) {
            canvas.drawEllipse(cx, y, 2, 2);
        } else {
            canvas.hline(cx - 2, y, 5);
        }
    } else if (has(anim, "hungry")) {
        canvas.drawEllipse(cx, y, 2, 2);
    } else if (has(anim, "bored") || has(anim, "sleep")) {
        canvas.hline(cx - 2, y, 5);
    } else if (has(anim, "sad")) {
        canvas.setPixel(cx - 3, y + 1);
        canvas.hline(cx - 2, y, 5);
        canvas.setPixel(cx + 3, y + 1);
    } else if (has(anim, "happy") || has(anim, "play") || has(anim, "pet")) {
        canvas.setPixel(cx - 3, y);
        canvas.hline(cx - 2, y + 1, 5);
        canvas.setPixel(cx + 3, y);
    } else {
        canvas.hline(cx - 1, y, 3);
    }
}

void drawBlob(DataPetCanvas& canvas, const char* spriteKey, const char* anim, int cx, int cy,
              uint32_t frame) {
    const BlobShape shape = shapeFor(spriteKey);
    const bool sleeping = has(anim, "sleep");
    // Idle bob, a bigger hop while playing, none while asleep.
    int bob = sleeping ? 0 : (frame % 2 == 0 ? 0 : -1);
    if (has(anim, "play") && frame % 2 == 1) {
        bob = -4;
    }
    const int y = cy + bob;

    canvas.fillEllipse(cx, y, shape.rx, shape.ry, false);
    canvas.drawEllipse(cx, y, shape.rx, shape.ry);
    canvas.drawEllipse(cx, y, shape.rx - 1, shape.ry - 1);
    if (shape.ears) {
        for (int side : {-1, 1}) {
            const int baseX = cx + side * (shape.rx / 2);
            // A small triangle, point up, sitting on the head.
            for (int i = 0; i < 5; ++i) {
                canvas.hline(baseX - i / 2, y - shape.ry - 4 + i, i + 1);
            }
        }
    }
    // Feet.
    canvas.hline(cx - shape.rx / 2 - 2, y + shape.ry + 1, 4);
    canvas.hline(cx + shape.rx / 2 - 1, y + shape.ry + 1, 4);

    // A blink every eighth frame keeps an idle blob looking alive.
    drawEyes(canvas, cx, y, shape, sleeping || frame % 8 == 7);
    drawMouth(canvas, cx, y, shape, anim, frame);

    if (sleeping) {
        const int zx = cx + shape.rx + 2;
        const int zy = y - shape.ry - (static_cast<int>(frame % 3) * 2);
        canvas.drawText("Z", zx, zy);
        canvas.drawText("z", zx + 5, zy - 6);
    }
    if (has(anim, "pet") && frame % 2 == 0) {
        // Little hearts of happiness.
        canvas.drawText("+", cx - shape.rx - 6, y - shape.ry);
        canvas.drawText("+", cx + shape.rx + 3, y - shape.ry + 3);
    }
}

}  // namespace

namespace DataPetArt {

void drawCreature(DataPetCanvas& canvas, const char* spriteKey, const char* anim, int centerX,
                  int centerY, uint32_t frame) {
    if (has(spriteKey, "egg")) {
        drawEgg(canvas, centerX, centerY, frame % 4 == 1 ? 1 : (frame % 4 == 3 ? -1 : 0), 0);
        return;
    }
    if (const DataPetSpriteFrame* art = findFrame(spriteKey, anim, frame)) {
        canvas.blitXbm(art->bits, art->width, art->height, centerX - art->width / 2,
                       centerY - art->height / 2);
        return;
    }
    drawBlob(canvas, spriteKey, anim, centerX, centerY, frame);
}

void drawEgg(DataPetCanvas& canvas, int centerX, int centerY, int wobble, int cracks) {
    if (const DataPetSpriteFrame* art = findDataPetSprite(cracks > 0 ? "egg_hatch_0" : "egg_wobble_0")) {
        canvas.blitXbm(art->bits, art->width, art->height, centerX - art->width / 2 + wobble,
                       centerY - art->height / 2);
        return;
    }
    const int rx = 10;
    const int ry = 13;
    // Lean by shifting the top half sideways.
    for (int dy = -ry; dy <= ry; ++dy) {
        const int shift = dy < 0 ? wobble * (-dy) / ry : 0;
        for (int dx = -rx; dx <= rx; ++dx) {
            const bool inside = dx * dx * ry * ry + dy * dy * rx * rx <= rx * rx * ry * ry;
            const bool innerInside =
                dx * dx * (ry - 2) * (ry - 2) + dy * dy * (rx - 2) * (rx - 2) <= (rx - 2) * (rx - 2) * (ry - 2) * (ry - 2);
            if (inside && !innerInside) {
                canvas.setPixel(centerX + dx + shift, centerY + dy);
            }
        }
    }
    // Spots.
    canvas.fillRect(centerX - 4, centerY - 4, 2, 2);
    canvas.fillRect(centerX + 3, centerY + 2, 2, 2);
    canvas.fillRect(centerX - 2, centerY + 7, 2, 2);

    // Each crack is a zigzag a little further around the shell.
    static const int crackX[3] = {-6, 1, 5};
    for (int c = 0; c < cracks && c < 3; ++c) {
        int x = centerX + crackX[c];
        for (int step = 0; step < 6; ++step) {
            canvas.setPixel(x, centerY - 8 + step);
            x += (step % 2 == 0) ? 1 : -1;
        }
    }
}

}  // namespace DataPetArt
