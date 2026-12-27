#pragma once

#include <array>
#include <cstdint>

/** A tag's identity, as it answers a reader. */
struct NfcTag {
    std::array<uint8_t, 10> uid = {};
    /** 4, 7 or 10; 0 for no tag. */
    uint8_t uidLength = 0;
    /** The tag's SAK byte, which tells its family. */
    uint8_t sak = 0;

    /** True for a MIFARE Classic 1K or 4K, which takes the block calls. */
    bool isClassic() const { return uidLength != 0 && (sak == 0x08 || sak == 0x18); }

    /** True when both are the same tag, or both are no tag. */
    bool operator==(const NfcTag& other) const {
        return uidLength == other.uidLength && uid == other.uid && sak == other.sak;
    }
};

/**
 * A reader for 13.56 MHz ISO 14443A tags. Any such tag gives its UID; the block
 * calls are for MIFARE Classic. A block call waits for the tag, tens of
 * milliseconds at most, and is false when no tag is there or the tag refuses.
 */
class NfcInterface {
public:
    /** One MIFARE Classic block. */
    using BlockData = std::array<uint8_t, 16>;

    /** Lets a driver clean up through this pointer. */
    virtual ~NfcInterface() = default;

    /** The tag on the reader now; uidLength is 0 when there is none. */
    virtual NfcTag getTag() = 0;

    /** True for a MIFARE Classic block that holds user data: not block 0, which is the maker's,
     * nor the last of a sector, which holds its keys and can lock it for good. */
    static constexpr bool isClassicDataBlock(uint8_t block) {
        // Sectors are 4 blocks long, and 16 from block 128 of a 4K.
        const uint8_t sectorSize = block < 128 ? 4 : 16;
        return block != 0 && block % sectorSize != sectorSize - 1;
    }

    /** Reads one MIFARE Classic block, with the key A a blank band ships with. */
    virtual bool readBlock(uint8_t block, BlockData& data) = 0;

    /** Writes one MIFARE Classic data block, with the factory key A. Refuses any block that is
     * not isClassicDataBlock. */
    virtual bool writeBlock(uint8_t block, const BlockData& data) = 0;
};
