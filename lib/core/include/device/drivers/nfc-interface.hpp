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
 * A reader for 13.56 MHz ISO 14443A tags. Any such tag gives its UID. The page
 * calls are for NFC Forum Type 2 tags (NTAG21x, MIFARE Ultralight), the block
 * calls for MIFARE Classic. Every call waits for the tag, tens of milliseconds
 * at most, and is false when no tag is there or the tag refuses.
 */
class NfcInterface {
public:
    /** What one read returns: four pages of four bytes, or one MIFARE Classic block. */
    using PageData = std::array<uint8_t, 16>;
    /** A MIFARE Classic sector key. */
    using Key = std::array<uint8_t, 6>;
    /** The key A a blank MIFARE Classic ships with. */
    static constexpr Key FACTORY_KEY = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    /** One page, the unit of a write. */
    using Page = std::array<uint8_t, 4>;
    /** Pages below this hold the UID, one-way lock bits and the capability container. */
    static constexpr uint8_t FIRST_USER_PAGE = 4;

    /** Lets a driver clean up through this pointer. */
    virtual ~NfcInterface() = default;

    /** True while the reader hardware answers. */
    virtual bool isReady() = 0;

    /** The tag on the reader now; uidLength is 0 when there is none. */
    virtual NfcTag getTag() = 0;

    /** Reads `page` and the three after it. */
    virtual bool readPages(uint8_t page, PageData& data) = 0;

    /**
     * Writes one page. Refuses pages below FIRST_USER_PAGE;
     * the lock and password pages at the end of an NTAG are the caller's to avoid.
     */
    virtual bool writePage(uint8_t page, const Page& data) = 0;

    /** True for a MIFARE Classic block that holds user data: not block 0, which is the maker's,
     * nor the last of a sector, which holds its keys and can lock it for good. */
    static constexpr bool isClassicDataBlock(uint8_t block) {
        // Sectors are 4 blocks long, and 16 from block 128 of a 4K.
        const uint8_t sectorSize = block < 128 ? 4 : 16;
        return block != 0 && block % sectorSize != sectorSize - 1;
    }

    /** Reads one MIFARE Classic block with its sector's key A. */
    virtual bool readBlock(uint8_t block, PageData& data, const Key& key = FACTORY_KEY) = 0;

    /** Writes one MIFARE Classic data block with its sector's key A. Refuses any block that is
     * not isClassicDataBlock. */
    virtual bool writeBlock(uint8_t block, const PageData& data, const Key& key = FACTORY_KEY) = 0;
};
