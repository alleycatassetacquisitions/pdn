#pragma once

#include <gtest/gtest.h>
#include <vector>

#include "device/drivers/pn532-frame.hpp"

// The frame bytes are the PN532 user manual's GetFirmwareVersion example.
inline void pn532EncodesACommand() {
    const std::vector<uint8_t> expected = {0x00, 0x00, 0xFF, 0x02, 0xFE, 0xD4, 0x02, 0x2A, 0x00};
    EXPECT_EQ(Pn532Frame::encode({0x02}), expected);
}

inline void pn532DecodesAReplyAndIgnoresWhatFollows() {
    const std::vector<uint8_t> bytes = {0x00, 0x00, 0xFF, 0x06, 0xFA, 0xD5, 0x03, 0x32,
                                        0x01, 0x06, 0x07, 0xE8, 0x00, 0xAA, 0xAA};
    std::vector<uint8_t> payload;
    ASSERT_TRUE(Pn532Frame::decode(bytes, 0x02, payload));
    EXPECT_EQ(payload, (std::vector<uint8_t>{0x32, 0x01, 0x06, 0x07}));
}

inline void pn532RejectsBadReplies() {
    const std::vector<uint8_t> good = {0x00, 0x00, 0xFF, 0x06, 0xFA, 0xD5, 0x03,
                                       0x32, 0x01, 0x06, 0x07, 0xE8, 0x00};
    std::vector<uint8_t> payload;
    ASSERT_TRUE(Pn532Frame::decode(good, 0x02, payload));
    EXPECT_FALSE(Pn532Frame::decode(good, 0x4A, payload)) << "a reply to another command";

    std::vector<uint8_t> damaged = good;
    damaged[8] ^= 0x01;
    EXPECT_FALSE(Pn532Frame::decode(damaged, 0x02, payload));

    for (size_t size = 0; size < good.size(); size++) {
        const std::vector<uint8_t> cut(good.begin(), good.begin() + size);
        EXPECT_FALSE(Pn532Frame::decode(cut, 0x02, payload)) << size;
    }
    // What the bus reads with no module wired.
    EXPECT_FALSE(Pn532Frame::decode(std::vector<uint8_t>(40, 0xFF), 0x02, payload));
    EXPECT_FALSE(Pn532Frame::decode(std::vector<uint8_t>(40, 0x00), 0x02, payload));
    EXPECT_FALSE(Pn532Frame::isAck(std::vector<uint8_t>(6, 0xFF)));
    EXPECT_TRUE(Pn532Frame::isAck({0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00}));
}

inline void pn532ReadsTheTagFromAScan() {
    const NfcTag tag = Pn532Frame::tagFromListReply(
    {0x01, 0x01, 0x00, 0x44, 0x00, 0x07, 0x04, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66});
    ASSERT_EQ(tag.uidLength, 7);
    EXPECT_EQ(tag.uid[0], 0x04);
    EXPECT_EQ(tag.uid[6], 0x66);
    EXPECT_FALSE(tag.isClassic());
    EXPECT_TRUE(Pn532Frame::tagFromListReply(
                {0x01, 0x01, 0x00, 0x04, 0x08, 0x04, 0x01, 0x02, 0x03, 0x04}).isClassic());

    EXPECT_EQ(Pn532Frame::tagFromListReply({0x00}).uidLength, 0);
    EXPECT_EQ(Pn532Frame::tagFromListReply({0x01, 0x01, 0x00, 0x44, 0x00, 0x07, 0x04}).uidLength,
              0);
}

inline void nfcClassicDataBlocksLeaveOutKeysAndMakerBlock() {
    for (int block : {0, 3, 7, 63, 127, 143, 255}) {
        EXPECT_FALSE(NfcInterface::isClassicDataBlock(static_cast<uint8_t>(block))) << block;
    }
    for (int block : {1, 2, 4, 62, 128, 131, 142, 254}) {
        EXPECT_TRUE(NfcInterface::isClassicDataBlock(static_cast<uint8_t>(block))) << block;
    }
}
