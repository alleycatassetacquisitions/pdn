//
// Native Driver Tests - Tests for native driver implementations
//

#pragma once

#include <gtest/gtest.h>
#include "device/drivers/native/native-display-driver.hpp"
#include "device/drivers/native/native-serial-driver.hpp"
#include "device/drivers/native/native-peer-comms-driver.hpp"
#include "device/drivers/native/native-button-driver.hpp"
#include "device/drivers/native/native-light-strip-driver.hpp"
#include "cli/cli-device.hpp"
#include "cli/cli-commands.hpp"
#include "game/quickdraw-states.hpp"
#include "apps/player-fetch/player-fetch.hpp"
#include "apps/player-fetch/player-fetch-states.hpp"
#include "ndn-pin-time-vector.hpp"

// ============================================
// NATIVE SERIAL DRIVER TEST SUITE
// ============================================

class NativeSerialDriverTestSuite : public testing::Test {
public:  // Public for test function access
    void SetUp() override {
        driver_ = new NativeSerialDriver("TestSerial");
    }
    
    void TearDown() override {
        delete driver_;
    }
    
    NativeSerialDriver* driver_;
};

// Test: Output buffer has max size limit
void serialDriverOutputBufferMaxSize(NativeSerialDriverTestSuite* suite) {
    // Write a very long message
    std::string longMsg(300, 'X');
    suite->driver_->println(longMsg);
    
    // Should be capped at max size
    ASSERT_LE(suite->driver_->getOutputBufferSize(), NativeSerialDriver::MAX_OUTPUT_BUFFER_SIZE);
}

// Test: Input queue enforces FIFO limits
void serialDriverInputQueueFIFO(NativeSerialDriverTestSuite* suite) {
    // Inject more than max queue size
    for (int i = 0; i < 50; i++) {
        suite->driver_->injectInput("MSG" + std::to_string(i));
    }
    
    // Queue should be capped
    ASSERT_LE(suite->driver_->getInputQueueSize(), NativeSerialDriver::MAX_INPUT_QUEUE_SIZE);
}

// Test: Available for write reflects buffer state
void serialDriverAvailableForWrite(NativeSerialDriverTestSuite* suite) {
    int initialCapacity = suite->driver_->availableForWrite();
    ASSERT_GT(initialCapacity, 0);
    
    // Write something
    suite->driver_->print('X');
    
    int newCapacity = suite->driver_->availableForWrite();
    ASSERT_LT(newCapacity, initialCapacity);
}

// Test: Message history is tracked
void serialDriverTracksHistory(NativeSerialDriverTestSuite* suite) {
    const char* msg = "TestMessage";
    suite->driver_->println(const_cast<char*>(msg));
    
    const auto& sentHistory = suite->driver_->getSentHistory();
    ASSERT_GE(sentHistory.size(), 1);
    ASSERT_EQ(sentHistory.back(), "TestMessage");
    
    suite->driver_->injectInput("ReceivedMsg");
    
    const auto& receivedHistory = suite->driver_->getReceivedHistory();
    ASSERT_GE(receivedHistory.size(), 1);
}

// Test: Clear output clears buffer
void serialDriverClearOutput(NativeSerialDriverTestSuite* suite) {
    const char* msg = "TestMessage";
    suite->driver_->println(const_cast<char*>(msg));
    ASSERT_GT(suite->driver_->getOutputBufferSize(), 0);
    
    suite->driver_->clearOutput();
    ASSERT_EQ(suite->driver_->getOutputBufferSize(), 0);
}

// Test: Callback is invoked on input
void serialDriverCallbackInvoked(NativeSerialDriverTestSuite* suite) {
    bool callbackCalled = false;
    std::string receivedMsg;
    
    suite->driver_->setStringCallback([&](const std::string& msg) {
        callbackCalled = true;
        receivedMsg = msg;
    });
    
    suite->driver_->injectInput("CallbackTest");
    
    ASSERT_TRUE(callbackCalled);
    ASSERT_EQ(receivedMsg, "CallbackTest");
}

// Test: Framing is stripped on injection
void serialDriverStripsFraming(NativeSerialDriverTestSuite* suite) {
    std::string receivedMsg;
    
    suite->driver_->setStringCallback([&](const std::string& msg) {
        receivedMsg = msg;
    });
    
    // Inject framed message (* at start, \r at end)
    suite->driver_->injectInput("*FRAMED_MSG\r");
    
    // Should receive without framing
    ASSERT_EQ(receivedMsg, "FRAMED_MSG");
}

// ============================================
// NATIVE PEER COMMS DRIVER TEST SUITE
// ============================================

class NativePeerCommsDriverTestSuite : public testing::Test {
public:  // Public for test function access
    void SetUp() override {
        driver = new NativePeerCommsDriver("TestPeerComms");
        driver->initialize();
        driver->enable();
    }
    
    void TearDown() override {
        driver->disable();
        delete driver;
    }

    NativePeerCommsDriver* driver;
};

// Test: Packet history is tracked
void peerCommsTracksHistory(NativePeerCommsDriverTestSuite* suite) {
    uint8_t dstMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t data[] = {0x01, 0x02};

    suite->driver->sendData(dstMac, PktType::kMatchCommand, data, sizeof(data));

    const std::deque<PacketHistoryEntry>& history = suite->driver->getPacketHistory();
    ASSERT_EQ(history.size(), 1);
    ASSERT_TRUE(history[0].isSent);
    ASSERT_EQ(history[0].packetType, PktType::kMatchCommand);
}

// Test: State string returns correct values
void peerCommsStateString(NativePeerCommsDriverTestSuite* suite) {
    ASSERT_EQ(suite->driver->getStateString(), "ENABLED");

    suite->driver->disable();
    ASSERT_EQ(suite->driver->getStateString(), "DISABLED");

    suite->driver->enable();  // Re-enable for teardown
}

// Test: MAC string format
void peerCommsMacString(NativePeerCommsDriverTestSuite* suite) {
    std::string macStr = suite->driver->getMacString();

    // Should be in XX:XX:XX:XX:XX:XX format
    ASSERT_EQ(macStr.length(), 17);  // 6 hex pairs + 5 colons
    ASSERT_EQ(macStr[2], ':');
    ASSERT_EQ(macStr[5], ':');
}

// Test: Cannot send when disabled
void peerCommsCannotSendWhenDisabled(NativePeerCommsDriverTestSuite* suite) {
    suite->driver->disable();

    uint8_t dstMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t data[] = {0x01};

    int result = suite->driver->sendData(dstMac, PktType::kMatchCommand, data, 1);
    ASSERT_EQ(result, -1);  // Should fail

    suite->driver->enable();  // Re-enable for teardown
}

// Test: Handler registration and clearance
void peerCommsHandlerRegistration(NativePeerCommsDriverTestSuite* suite) {
    bool handlerCalled = false;
    
    auto handler = [](const uint8_t* srcMac, const uint8_t* data, size_t length, void* ctx) {
        *static_cast<bool*>(ctx) = true;
    };

    suite->driver->setPacketHandler(PktType::kMatchCommand, handler, &handlerCalled);

    // Simulate receiving a packet
    uint8_t srcMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    uint8_t data[] = {0x01};
    suite->driver->receivePacket(srcMac, PktType::kMatchCommand, data, 1);
    suite->driver->exec();  // Drain queue to invoke handler

    ASSERT_TRUE(handlerCalled);
    
    // Clear handler
    handlerCalled = false;
    suite->driver->clearPacketHandler(PktType::kMatchCommand);
    suite->driver->receivePacket(srcMac, PktType::kMatchCommand, data, 1);
    suite->driver->exec();        // Drain queue — cleared handler must not fire
    ASSERT_FALSE(handlerCalled);  // Should not be called after clear
}

// ============================================
// NATIVE BUTTON DRIVER TEST SUITE
// ============================================

class NativeButtonDriverTestSuite : public testing::Test {
public:  // Public for test function access
    void SetUp() override {
        driver_ = new NativeButtonDriver("TestButton", 0);  // pin 0
    }
    
    void TearDown() override {
        delete driver_;
    }
    
    NativeButtonDriver* driver_;
};

// Test: Callback registration and execution
void buttonDriverCallbackExecution(NativeButtonDriverTestSuite* suite) {
    static bool callbackCalled = false;
    callbackCalled = false;
    
    suite->driver_->setButtonPress([]() {
        callbackCalled = true;
    }, ButtonInteraction::PRESS);
    
    ASSERT_TRUE(suite->driver_->hasCallback(ButtonInteraction::PRESS));
    
    suite->driver_->execCallback(ButtonInteraction::PRESS);
    ASSERT_TRUE(callbackCalled);
}

// Test: Parameterized callback
void buttonDriverParameterizedCallback(NativeButtonDriverTestSuite* suite) {
    static int valueSet = 0;
    valueSet = 0;
    
    suite->driver_->setButtonPress([](void* ctx) {
        *static_cast<int*>(ctx) = 42;
    }, &valueSet, ButtonInteraction::PRESS);
    
    ASSERT_TRUE(suite->driver_->hasParameterizedCallback(ButtonInteraction::PRESS));
    
    // Execute with stored context
    suite->driver_->execCallback(ButtonInteraction::PRESS);
    ASSERT_EQ(valueSet, 42);
}

// Test: Remove callbacks
void buttonDriverRemoveCallbacks(NativeButtonDriverTestSuite* suite) {
    suite->driver_->setButtonPress([]() {}, ButtonInteraction::PRESS);
    suite->driver_->setButtonPress([]() {}, ButtonInteraction::LONG_PRESS);
    
    ASSERT_TRUE(suite->driver_->hasCallback(ButtonInteraction::PRESS));
    ASSERT_TRUE(suite->driver_->hasCallback(ButtonInteraction::LONG_PRESS));
    
    suite->driver_->removeButtonCallbacks();
    
    ASSERT_FALSE(suite->driver_->hasCallback(ButtonInteraction::PRESS));
    ASSERT_FALSE(suite->driver_->hasCallback(ButtonInteraction::LONG_PRESS));
}

// ============================================
// NATIVE LIGHT STRIP DRIVER TEST SUITE
// ============================================

class NativeLightStripDriverTestSuite : public testing::Test {
public:  // Public for test function access
    void SetUp() override {
        driver_ = new NativeLightStripDriver("TestLights");
    }
    
    void TearDown() override {
        delete driver_;
    }
    
    NativeLightStripDriver* driver_;
};

// Test: Set and get light state
void lightStripSetAndGet(NativeLightStripDriverTestSuite* suite) {
    LEDState::SingleLEDState color;
    color.color = LEDColor(255, 128, 64);
    color.brightness = 200;
    
    suite->driver_->setLight(LightIdentifier::LEFT_LIGHTS, 0, color);
    
    LEDState::SingleLEDState retrieved = suite->driver_->getLight(LightIdentifier::LEFT_LIGHTS, 0);
    
    ASSERT_EQ(retrieved.color.red, 255);
    ASSERT_EQ(retrieved.color.green, 128);
    ASSERT_EQ(retrieved.color.blue, 64);
}

// Test: Clear resets all lights
void lightStripClear(NativeLightStripDriverTestSuite* suite) {
    LEDState::SingleLEDState color;
    color.color = LEDColor(255, 255, 255);
    color.brightness = 255;
    
    suite->driver_->setLight(LightIdentifier::LEFT_LIGHTS, 0, color);
    suite->driver_->setLight(LightIdentifier::RIGHT_LIGHTS, 0, color);
    
    suite->driver_->clear();
    
    LEDState::SingleLEDState left = suite->driver_->getLight(LightIdentifier::LEFT_LIGHTS, 0);
    LEDState::SingleLEDState right = suite->driver_->getLight(LightIdentifier::RIGHT_LIGHTS, 0);
    
    ASSERT_EQ(left.color.red, 0);
    ASSERT_EQ(left.brightness, 0);
    ASSERT_EQ(right.color.red, 0);
}

// Test: Brightness floor for visibility
void lightStripBrightnessFloor(NativeLightStripDriverTestSuite* suite) {
    LEDState::SingleLEDState dimColor;
    dimColor.color = LEDColor(255, 0, 0);
    dimColor.brightness = 10;  // Very dim
    
    suite->driver_->setLight(LightIdentifier::LEFT_LIGHTS, 0, dimColor);
    
    LEDState::SingleLEDState retrieved = suite->driver_->getLight(LightIdentifier::LEFT_LIGHTS, 0);
    
    // Should have brightness floor applied
    ASSERT_GE(retrieved.brightness, NativeLightStripDriver::MIN_VISIBLE_BRIGHTNESS);
}

// Test: Global brightness
void lightStripGlobalBrightness(NativeLightStripDriverTestSuite* suite) {
    LEDState::SingleLEDState color;
    color.color = LEDColor(255, 255, 255);
    color.brightness = 255;
    
    suite->driver_->setLight(LightIdentifier::LEFT_LIGHTS, 0, color);
    suite->driver_->setLight(LightIdentifier::RIGHT_LIGHTS, 0, color);
    
    suite->driver_->setGlobalBrightness(100);
    
    // Note: Global brightness affects the lights but may not change stored values
    // This is just a smoke test that the method exists and doesn't crash
}

// ============================================
// NATIVE DISPLAY DRIVER TEST SUITE
// ============================================

class NativeDisplayDriverTestSuite : public testing::Test {
public:
    void SetUp() override {
        driver_ = new NativeDisplayDriver("TestDisplay");
    }

    void TearDown() override {
        delete driver_;
    }

    NativeDisplayDriver* driver_;
};

// --- Old behavior tests: text history, buffer, method chaining ---

// Test: drawText adds to text history
void displayDriverDrawTextAddsToHistory(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->drawText("Hello");
    suite->driver_->drawText("World");

    const auto& history = suite->driver_->getTextHistory();
    ASSERT_EQ(history.size(), 2u);
    ASSERT_EQ(history[0], "World");  // Most recent first
    ASSERT_EQ(history[1], "Hello");
}

// Test: drawText with position also adds to text history
void displayDriverDrawTextPositionedAddsToHistory(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->drawText("Positioned", 10, 20);

    const auto& history = suite->driver_->getTextHistory();
    ASSERT_EQ(history.size(), 1u);
    ASSERT_EQ(history[0], "Positioned");
}

// Test: drawButton adds bracketed text to history
void displayDriverDrawButtonAddsToHistory(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->drawButton("OK", 64, 32);

    const auto& history = suite->driver_->getTextHistory();
    ASSERT_EQ(history.size(), 1u);
    ASSERT_EQ(history[0], "[OK]");
}

// Test: invalidateScreen clears the entire buffer
void displayDriverInvalidateScreenClearsBuffer(NativeDisplayDriverTestSuite* suite) {
    // Draw something first
    suite->driver_->drawText("Fill");
    ASSERT_TRUE(suite->driver_->getPixel(0, 0));  // 'F' sets pixels at (0,0)

    suite->driver_->invalidateScreen();

    // All pixels should be off
    for (int y = 0; y < NativeDisplayDriver::HEIGHT; y += 16) {
        for (int x = 0; x < NativeDisplayDriver::WIDTH; x += 16) {
            ASSERT_FALSE(suite->driver_->getPixel(x, y));
        }
    }
}

// Test: text history is capped at 4 entries
void displayDriverTextHistoryMaxSize(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->drawText("One");
    suite->driver_->drawText("Two");
    suite->driver_->drawText("Three");
    suite->driver_->drawText("Four");
    suite->driver_->drawText("Five");

    const auto& history = suite->driver_->getTextHistory();
    ASSERT_EQ(history.size(), 4u);
    ASSERT_EQ(history[0], "Five");   // Most recent
    ASSERT_EQ(history[3], "Two");    // Oldest kept
}

// Test: duplicate consecutive text entries are not added
void displayDriverTextHistoryNoDuplicates(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->drawText("Same");
    suite->driver_->drawText("Same");
    suite->driver_->drawText("Same");

    const auto& history = suite->driver_->getTextHistory();
    ASSERT_EQ(history.size(), 1u);
}

// Test: drawText renders pixels to the buffer
void displayDriverDrawTextRendersToBuffer(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->invalidateScreen();
    suite->driver_->drawText("A", 0, 0);

    // 'A' in 5x7 font: column 0 is 0x7E = 01111110
    // Bits 1-6 should be on at x=0
    ASSERT_FALSE(suite->driver_->getPixel(0, 0));  // bit 0 off
    ASSERT_TRUE(suite->driver_->getPixel(0, 1));   // bit 1 on
    ASSERT_TRUE(suite->driver_->getPixel(0, 2));   // bit 2 on
}

// Test: method chaining works (invalidateScreen->drawText->render)
void displayDriverMethodChainingWorks(NativeDisplayDriverTestSuite* suite) {
    // This mimics how game states use the display
    Display* result = suite->driver_->invalidateScreen()->drawText("Chain")->drawText("Test", 0, 10);

    // Should return this pointer for chaining
    ASSERT_EQ(result, static_cast<Display*>(suite->driver_));

    // Both texts should be in history
    const auto& history = suite->driver_->getTextHistory();
    ASSERT_GE(history.size(), 2u);
}

// Test: font mode tracking
void displayDriverFontModeTracking(NativeDisplayDriverTestSuite* suite) {
    ASSERT_EQ(suite->driver_->getFontModeName(), "TEXT");

    suite->driver_->setGlyphMode(FontMode::NUMBER_GLYPH);
    ASSERT_EQ(suite->driver_->getFontModeName(), "NUMBER");

    suite->driver_->setGlyphMode(FontMode::TEXT_INVERTED_SMALL);
    ASSERT_EQ(suite->driver_->getFontModeName(), "INV_SM");
}

// --- New behavior tests: XBM decoding, mirror rendering ---

// Test: XBM byte decoding sets correct pixels (LSB-first)
void displayDriverXBMDecoding(NativeDisplayDriverTestSuite* suite) {
    const unsigned char xbmData[] = {
        0xA5, // row 0: pixels 0,2,5,7 on (LSB-first: 10100101)
        0xFF, // row 1: all 8 pixels on
    };
    Image img(xbmData, 8, 2, 0, 0);

    suite->driver_->invalidateScreen();
    suite->driver_->drawImage(img);

    ASSERT_TRUE(suite->driver_->getPixel(0, 0));
    ASSERT_FALSE(suite->driver_->getPixel(1, 0));
    ASSERT_TRUE(suite->driver_->getPixel(2, 0));
    ASSERT_FALSE(suite->driver_->getPixel(3, 0));
    ASSERT_FALSE(suite->driver_->getPixel(4, 0));
    ASSERT_TRUE(suite->driver_->getPixel(5, 0));
    ASSERT_FALSE(suite->driver_->getPixel(6, 0));
    ASSERT_TRUE(suite->driver_->getPixel(7, 0));

    for (int x = 0; x < 8; x++) {
        ASSERT_TRUE(suite->driver_->getPixel(x, 1));
    }
}

// Test: Full 128x64 all-white image decodes correctly
void displayDriverFullWhiteImage(NativeDisplayDriverTestSuite* suite) {
    unsigned char whiteData[1024];
    memset(whiteData, 0xFF, sizeof(whiteData));
    Image img(whiteData, 128, 64, 0, 0);

    suite->driver_->invalidateScreen();
    suite->driver_->drawImage(img);

    ASSERT_TRUE(suite->driver_->getPixel(0, 0));
    ASSERT_TRUE(suite->driver_->getPixel(127, 0));
    ASSERT_TRUE(suite->driver_->getPixel(0, 63));
    ASSERT_TRUE(suite->driver_->getPixel(127, 63));
    ASSERT_TRUE(suite->driver_->getPixel(64, 32));
}

// Test: drawImage(img) uses Image's default position
void displayDriverImageOffset(NativeDisplayDriverTestSuite* suite) {
    const unsigned char xbmData[] = { 0xFF };
    Image img(xbmData, 8, 1, 64, 0);

    suite->driver_->invalidateScreen();
    suite->driver_->drawImage(img);

    ASSERT_FALSE(suite->driver_->getPixel(0, 0));
    ASSERT_TRUE(suite->driver_->getPixel(64, 0));
    ASSERT_TRUE(suite->driver_->getPixel(71, 0));
}

// Test: drawImage(img, -1, -1) uses Image's default position (sentinel values)
void displayDriverImageSentinelPosition(NativeDisplayDriverTestSuite* suite) {
    const unsigned char xbmData[] = { 0xFF };
    Image img(xbmData, 8, 1, 32, 10);  // default at (32, 10)

    suite->driver_->invalidateScreen();
    suite->driver_->drawImage(img, -1, -1);

    ASSERT_FALSE(suite->driver_->getPixel(0, 0));
    ASSERT_TRUE(suite->driver_->getPixel(32, 10));
    ASSERT_TRUE(suite->driver_->getPixel(39, 10));
}

// Test: drawImage(img, x, y) overrides Image's default position
void displayDriverImageExplicitPosition(NativeDisplayDriverTestSuite* suite) {
    const unsigned char xbmData[] = { 0xFF };
    Image img(xbmData, 8, 1, 64, 0);  // default at (64, 0)

    suite->driver_->invalidateScreen();
    suite->driver_->drawImage(img, 10, 20);  // override to (10, 20)

    ASSERT_FALSE(suite->driver_->getPixel(64, 0));   // Not at default
    ASSERT_TRUE(suite->driver_->getPixel(10, 20));    // At explicit position
    ASSERT_TRUE(suite->driver_->getPixel(17, 20));
}

// Test: Null image data doesn't crash
void displayDriverNullImageSafety(NativeDisplayDriverTestSuite* suite) {
    Image img(nullptr, 128, 64, 0, 0);

    suite->driver_->invalidateScreen();
    suite->driver_->drawImage(img);

    ASSERT_FALSE(suite->driver_->getPixel(0, 0));
}

// Test: Two drawImage calls overlay correctly (like AwakenSequence state)
void displayDriverDoubleDrawImage(NativeDisplayDriverTestSuite* suite) {
    // First image: 8px wide, sets pixels at (0,0)
    const unsigned char imgA[] = { 0xFF };
    Image imageA(imgA, 8, 1, 0, 0);

    // Second image: 8px wide, sets pixels at (64,0)
    const unsigned char imgB[] = { 0xFF };
    Image imageB(imgB, 8, 1, 64, 0);

    // Chain like game code: invalidateScreen()->drawImage(A)->drawImage(B)
    suite->driver_->invalidateScreen()->drawImage(imageA)->drawImage(imageB);

    // Both images should be present
    ASSERT_TRUE(suite->driver_->getPixel(0, 0));    // From imageA
    ASSERT_TRUE(suite->driver_->getPixel(7, 0));    // From imageA
    ASSERT_FALSE(suite->driver_->getPixel(32, 0));  // Gap between images
    ASSERT_TRUE(suite->driver_->getPixel(64, 0));   // From imageB
    ASSERT_TRUE(suite->driver_->getPixel(71, 0));   // From imageB
}

// Test: Text overlays on image correctly (like Idle state)
void displayDriverDrawImageThenText(NativeDisplayDriverTestSuite* suite) {
    // Draw a small image at origin
    const unsigned char xbmData[] = { 0xFF };
    Image img(xbmData, 8, 1, 0, 0);

    suite->driver_->invalidateScreen();
    suite->driver_->drawImage(img);
    suite->driver_->drawText("Hi", 0, 10);

    // Image pixels at row 0 should still be on
    ASSERT_TRUE(suite->driver_->getPixel(0, 0));
    // Text pixels at row 10 should also be on
    ASSERT_TRUE(suite->driver_->getPixel(0, 11));  // 'H' has pixel at bit 1

    // Text should also be in history
    const auto& history = suite->driver_->getTextHistory();
    ASSERT_EQ(history.size(), 1u);
    ASSERT_EQ(history[0], "Hi");
}

// Test: renderToAscii output dimensions at 2x2 scale (blank screen)
void displayDriverRenderToAsciiDimensions(NativeDisplayDriverTestSuite* suite) {
    auto lines = suite->driver_->renderToAscii(2, 2);

    // 64 height / (2*2) = 16 lines
    ASSERT_EQ(lines.size(), 16u);

    // Blank screen: all spaces (1 byte each), 128/2 = 64 chars per line
    for (const auto& line : lines) {
        ASSERT_EQ(line.size(), 64u);
    }
}

// Test: renderToAscii produces correct half-block characters for known pixels
void displayDriverRenderToAsciiContent(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->invalidateScreen();

    // At scale (2,2): character at column 0, line 0 covers pixels (0..1, 0..1) upper and (0..1, 2..3) lower
    // Set only upper-left pixel block: (0,0) and (1,0) on
    // This should produce upper half-block for the first character

    // Set pixels in upper half only (rows 0-1) of first char cell
    unsigned char topOnly[1024];
    memset(topOnly, 0, sizeof(topOnly));
    // Row 0: first two pixels on = 0x03 (bits 0,1)
    topOnly[0] = 0x03;
    Image img(topOnly, 128, 64, 0, 0);
    suite->driver_->drawImage(img);

    auto lines = suite->driver_->renderToAscii(2, 2);

    // First character of first line should be upper half-block
    std::string upperBlock = "\xe2\x96\x80";  // UTF-8 for ▀
    ASSERT_GE(lines[0].size(), 3u);
    ASSERT_EQ(lines[0].substr(0, 3), upperBlock);
}

// Test: renderToAscii full block for pixels in both halves
void displayDriverRenderToAsciiFullBlock(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->invalidateScreen();

    // Set pixels in both upper (rows 0-1) and lower (rows 2-3) of first char cell
    unsigned char bothHalves[1024];
    memset(bothHalves, 0, sizeof(bothHalves));
    bothHalves[0] = 0x03;  // Row 0: pixels 0,1 on
    // Row 2 byte index: 2 * 16 = 32, pixels 0,1 on
    bothHalves[32] = 0x03;
    Image img(bothHalves, 128, 64, 0, 0);
    suite->driver_->drawImage(img);

    auto lines = suite->driver_->renderToAscii(2, 2);

    // First character should be full block
    std::string fullBlock = "\xe2\x96\x88";  // UTF-8 for █
    ASSERT_GE(lines[0].size(), 3u);
    ASSERT_EQ(lines[0].substr(0, 3), fullBlock);
}

// --- Braille rendering tests ---

// Test: renderToBraille output dimensions (blank screen)
void displayDriverRenderToBrailleDimensions(NativeDisplayDriverTestSuite* suite) {
    auto lines = suite->driver_->renderToBraille();

    // 64 height / 4 = 16 lines
    ASSERT_EQ(lines.size(), 16u);

    // Blank screen: all U+2800 (3 bytes each), 128/2 = 64 chars = 192 bytes per line
    for (const auto& line : lines) {
        ASSERT_EQ(line.size(), 192u);
    }
}

// Test: renderToBraille blank screen produces empty braille characters
void displayDriverRenderToBrailleBlank(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->invalidateScreen();
    auto lines = suite->driver_->renderToBraille();

    // Every character should be U+2800 (empty braille) = 0xE2 0xA0 0x80
    std::string emptyBraille = "\xe2\xa0\x80";
    ASSERT_EQ(lines[0].substr(0, 3), emptyBraille);
    ASSERT_EQ(lines[15].substr(189, 3), emptyBraille);  // Last char of last line
}

// Test: renderToBraille encodes individual pixel positions correctly
void displayDriverRenderToBrailleContent(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->invalidateScreen();

    // Set pixel (0,0) — maps to braille dot 1 (bit 0x01) → U+2801
    const unsigned char singlePixel[1024] = {};
    unsigned char data[1024];
    memset(data, 0, sizeof(data));
    data[0] = 0x01;  // Row 0, pixel 0 on
    Image img(data, 128, 64, 0, 0);
    suite->driver_->drawImage(img);

    auto lines = suite->driver_->renderToBraille();

    // First char should be U+2801 = 0xE2 0xA0 0x81
    std::string expected = "\xe2\xa0\x81";
    ASSERT_EQ(lines[0].substr(0, 3), expected);
}

// Test: renderToBraille full block when all 8 pixels in a 2x4 cell are set
void displayDriverRenderToBrailleFullBlock(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->invalidateScreen();

    // Fill all pixels to produce U+28FF (all 8 dots)
    unsigned char allOn[1024];
    memset(allOn, 0xFF, sizeof(allOn));
    Image img(allOn, 128, 64, 0, 0);
    suite->driver_->drawImage(img);

    auto lines = suite->driver_->renderToBraille();

    // Every character should be U+28FF = 0xE2 0xA3 0xBF
    std::string fullBraille = "\xe2\xa3\xbf";
    ASSERT_EQ(lines[0].substr(0, 3), fullBraille);
    ASSERT_EQ(lines[8].substr(96, 3), fullBraille);  // Mid-screen spot check
}

// Test: renderToBraille correctly maps right-column pixel to dot 4
void displayDriverRenderToBrailleDotMapping(NativeDisplayDriverTestSuite* suite) {
    suite->driver_->invalidateScreen();

    // Set pixel (1,0) — maps to braille dot 4 (bit 0x08) → U+2808
    unsigned char data[1024];
    memset(data, 0, sizeof(data));
    data[0] = 0x02;  // Row 0, pixel 1 on (LSB-first: bit1 = x=1)
    Image img(data, 128, 64, 0, 0);
    suite->driver_->drawImage(img);

    auto lines = suite->driver_->renderToBraille();

    // First char should be U+2808 = 0xE2 0xA0 0x88
    std::string expected = "\xe2\xa0\x88";
    ASSERT_EQ(lines[0].substr(0, 3), expected);
}

// ============================================
// CLI DISPLAY COMMAND TEST SUITE
// ============================================

/*
 * Lightweight test suite for mirror/captions/display commands.
 * These commands only interact with the Renderer, so no devices needed.
 */
class CliDisplayCommandTestSuite : public testing::Test {
public:
    std::vector<cli::DeviceInstance> devices_;
    int selectedDevice_ = 0;
    cli::Renderer renderer_;
    cli::CommandProcessor processor_;

    cli::CommandResult exec(const std::string& cmd) {
        return processor_.execute(cmd, devices_, selectedDevice_, renderer_);
    }
};

// Test: mirror command toggles display mirror
void cliCommandMirrorToggle(CliDisplayCommandTestSuite* suite) {
    ASSERT_FALSE(suite->renderer_.isDisplayMirrorEnabled());  // Default OFF

    suite->exec("mirror");
    ASSERT_TRUE(suite->renderer_.isDisplayMirrorEnabled());

    suite->exec("mirror");
    ASSERT_FALSE(suite->renderer_.isDisplayMirrorEnabled());
}

// Test: mirror on/off explicit arguments
void cliCommandMirrorOnOff(CliDisplayCommandTestSuite* suite) {
    suite->exec("mirror on");
    ASSERT_TRUE(suite->renderer_.isDisplayMirrorEnabled());

    suite->exec("mirror off");
    ASSERT_FALSE(suite->renderer_.isDisplayMirrorEnabled());
}

// Test: captions command toggles captions
void cliCommandCaptionsToggle(CliDisplayCommandTestSuite* suite) {
    ASSERT_TRUE(suite->renderer_.isCaptionsEnabled());  // Default ON

    suite->exec("captions");
    ASSERT_FALSE(suite->renderer_.isCaptionsEnabled());

    suite->exec("captions");
    ASSERT_TRUE(suite->renderer_.isCaptionsEnabled());
}

// Test: captions on/off explicit arguments
void cliCommandCaptionsOnOff(CliDisplayCommandTestSuite* suite) {
    suite->exec("captions off");
    ASSERT_FALSE(suite->renderer_.isCaptionsEnabled());

    suite->exec("captions on");
    ASSERT_TRUE(suite->renderer_.isCaptionsEnabled());
}

// Test: captions alias "cap" works
void cliCommandCaptionsAlias(CliDisplayCommandTestSuite* suite) {
    suite->exec("cap");
    ASSERT_FALSE(suite->renderer_.isCaptionsEnabled());

    suite->exec("cap on");
    ASSERT_TRUE(suite->renderer_.isCaptionsEnabled());
}

// Test: display on sets both mirror and captions on
void cliCommandDisplayOn(CliDisplayCommandTestSuite* suite) {
    // Start with both off
    suite->renderer_.setDisplayMirror(false);
    suite->renderer_.setCaptions(false);

    suite->exec("display on");
    ASSERT_TRUE(suite->renderer_.isDisplayMirrorEnabled());
    ASSERT_TRUE(suite->renderer_.isCaptionsEnabled());
}

// Test: display off sets both mirror and captions off
void cliCommandDisplayOff(CliDisplayCommandTestSuite* suite) {
    suite->renderer_.setDisplayMirror(true);
    suite->renderer_.setCaptions(true);

    suite->exec("display off");
    ASSERT_FALSE(suite->renderer_.isDisplayMirrorEnabled());
    ASSERT_FALSE(suite->renderer_.isCaptionsEnabled());
}

// Test: display toggle when both agree (both off -> both on)
void cliCommandDisplayToggleBothOff(CliDisplayCommandTestSuite* suite) {
    suite->renderer_.setDisplayMirror(false);
    suite->renderer_.setCaptions(false);

    suite->exec("display");
    ASSERT_TRUE(suite->renderer_.isDisplayMirrorEnabled());
    ASSERT_TRUE(suite->renderer_.isCaptionsEnabled());
}

// Test: display toggle when both agree (both on -> both off)
void cliCommandDisplayToggleBothOn(CliDisplayCommandTestSuite* suite) {
    suite->renderer_.setDisplayMirror(true);
    suite->renderer_.setCaptions(true);

    suite->exec("display");
    ASSERT_FALSE(suite->renderer_.isDisplayMirrorEnabled());
    ASSERT_FALSE(suite->renderer_.isCaptionsEnabled());
}

// Test: display toggle when mirror and captions disagree -> forces both on
void cliCommandDisplayToggleDisagree(CliDisplayCommandTestSuite* suite) {
    // Mirror on, captions off
    suite->renderer_.setDisplayMirror(true);
    suite->renderer_.setCaptions(false);

    suite->exec("display");
    ASSERT_TRUE(suite->renderer_.isDisplayMirrorEnabled());
    ASSERT_TRUE(suite->renderer_.isCaptionsEnabled());
}

// Test: display toggle disagree (opposite direction)
void cliCommandDisplayToggleDisagreeReverse(CliDisplayCommandTestSuite* suite) {
    // Mirror off, captions on
    suite->renderer_.setDisplayMirror(false);
    suite->renderer_.setCaptions(true);

    suite->exec("display");
    ASSERT_TRUE(suite->renderer_.isDisplayMirrorEnabled());
    ASSERT_TRUE(suite->renderer_.isCaptionsEnabled());
}

// Test: display alias "d" works
void cliCommandDisplayAlias(CliDisplayCommandTestSuite* suite) {
    suite->exec("d on");
    ASSERT_TRUE(suite->renderer_.isDisplayMirrorEnabled());
    ASSERT_TRUE(suite->renderer_.isCaptionsEnabled());

    suite->exec("d off");
    ASSERT_FALSE(suite->renderer_.isDisplayMirrorEnabled());
    ASSERT_FALSE(suite->renderer_.isCaptionsEnabled());
}

// ============================================
// CLI COMMAND / REBOOT TEST SUITE
// ============================================

/** Enters the same PIN a player submits, after mounting the default registration screen. */
inline void cliSubmitDevicePin(cli::DeviceInstance& device) {
    device.pdn->setActiveApp(StateId(PLAYER_FETCH_APP_ID));
    for (char digit : device.deviceId) {
        for (int press = 0; press < digit - '0'; ++press) {
            device.primaryButtonDriver->execCallback(ButtonInteraction::CLICK);
        }
        device.secondaryButtonDriver->execCallback(ButtonInteraction::CLICK);
        device.pdn->loop();
    }
}

class CliCommandTestSuite : public testing::Test {
public:
    void SetUp() override {
        globalClock_ = new NativeClockDriver("test_cmd_clock");
        globalLogger_ = new NativeLoggerDriver("test_cmd_logger");
        globalLogger_->setSuppressOutput(true);
        g_logger = globalLogger_;
        SimpleTimer::setPlatformClock(globalClock_);
        device = cli::DeviceFactory::createDevice(0, true);

        // The CLI factory launches into the hub. These tests exercise the
        // registration flow (HTTP fetch transitions, reboot semantics), so swap
        // back to the registration app at its fetch state.
        cliSubmitDevicePin(device);
    }

    void TearDown() override {
        cli::DeviceFactory::destroyDevice(device);
        SimpleTimer::setPlatformClock(nullptr);
        g_logger = nullptr;
        delete globalLogger_;
        delete globalClock_;
    }

    cli::DeviceInstance device;
    NativeClockDriver* globalClock_;
    NativeLoggerDriver* globalLogger_;
};

// Test: Mock HTTP fetch transitions device from FetchUserData to WelcomeMessage
void cliDeviceMockHttpFetchTransitions(CliCommandTestSuite* suite) {
    ASSERT_EQ(suite->device.pdn->getActiveApp(), suite->device.playerFetchApp);
    State* state = suite->device.getCurrentState();
    ASSERT_NE(state, nullptr);
    ASSERT_EQ(state->getStateId(), PlayerFetchStateId::FETCH_PIN);

    // Run a few loop cycles — mock HTTP responds immediately
    for (int i = 0; i < 10; i++) {
        suite->device.pdn->loop();
    }

    // Should have transitioned to WelcomeMessage, still inside the registration app
    ASSERT_EQ(suite->device.pdn->getActiveApp(), suite->device.playerFetchApp);
    state = suite->device.getCurrentState();
    ASSERT_NE(state, nullptr);
    ASSERT_EQ(state->getStateId(), PlayerFetchStateId::WELCOME);
}

// Steps time by hand, so a whole duel runs in a few thousand simulator ticks.
class SteppedClock : public PlatformClock {
public:
    /** Milliseconds since an arbitrary origin, moved only by the test. */
    unsigned long milliseconds() override { return now; }
    /** UTC milliseconds, moving with milliseconds(). */
    int64_t unixMilliseconds() override { return epoch + now; }
    /** Establishes a wall-clock offset without changing the fixture's monotonic clock. */
    void setUnixMilliseconds(int64_t value) override { epoch = value - now; }
    int64_t epoch = 1763200000000LL;
    unsigned long now = 1000;
};

/** Drives the CLI's default registration graph after a simulated reboot. */
class FreshPinTest : public testing::Test {
public:
    /** Installs a cold PDN consumer without any cabled or simulated FDN. */
    void SetUp() override {
        logger.setSuppressOutput(true);
        g_logger = &logger;
        SimpleTimer::setPlatformClock(&clock);
        devices.push_back(cli::DeviceFactory::createDevice(0, true));
        cli::MockHttpServer::getInstance().clearHistory();
        clock.epoch = 0;
        pinTime = new NdnPinTime(
        *device().peerCommsDriver, clock,
        [this](NdnPinTime::Challenge& bytes) { bytes.fill(++attempt); }, PinTimeVector::verifier());
        device().pdn->getWirelessManager()->setPinTimeSource(pinTime);
    }

    /** Releases the consumer before its radio and resets the HTTP fixture. */
    void TearDown() override {
        NativePeerBroker::getInstance().deliverPackets();
        delete pinTime;
        cli::DeviceFactory::destroyDevice(devices.front());
        cli::MockHttpServer::getInstance().clearHistory();
        SimpleTimer::setPlatformClock(nullptr);
        g_logger = nullptr;
    }

    /** Simulates returning to registration without using a preloaded profile. */
    void reboot() {
        int selected = 0;
        cli::CommandProcessor processor;
        cli::Renderer renderer;
        processor.execute("reboot", devices, selected, renderer);
        ASSERT_EQ(device().pdn->getActiveApp(), device().playerFetchApp);
        ASSERT_EQ(device().getCurrentState()->getStateId(), PlayerFetchStateId::PIN_ENTRY);
        ASSERT_FALSE(device().player->hasRegistrationProfile());
        ASSERT_TRUE(device().player->getServerPlayerId().isZero());
    }

    /** Submits an ordinary PIN or the Demo code using the real state machine. */
    void enterPin(const char* digits) {
        for (; *digits != '\0'; ++digits) {
            for (int presses = 0; presses < *digits - '0'; ++presses) {
                device().primaryButtonDriver->execCallback(ButtonInteraction::CLICK);
            }
            device().secondaryButtonDriver->execCallback(ButtonInteraction::CLICK);
            tick();
        }
    }

    /** Drives clocks and input once. */
    void tick() {
        clock.now += 50;
        cli::advanceSimulation(devices);
    }

    /** Returns the only device; the fixture has no FDN. */
    cli::DeviceInstance& device() { return devices.front(); }

    /** Delivers a proposed radio reply without creating a second device. */
    void deliverTime(const std::array<uint8_t, NdnPinTime::REPLY_SIZE>& reply) {
        const uint8_t source[6] = {2, 0, 0, 0, 0, 9};
        device().peerCommsDriver->receivePacket(source, PktType::kNdnTimeReply, reply.data(),
                                                reply.size());
        tick();
    }

    /** Advances through the failure page and verifies no HTTP PIN or profile escaped. */
    void expectRefusedPin() {
        for (int ticks = 0; ticks < 150; ++ticks)
            tick();
        EXPECT_TRUE(cli::MockHttpServer::getInstance().getHistory().empty());
        EXPECT_EQ(device().pdn->getActiveApp(), device().playerFetchApp);
        EXPECT_EQ(device().getCurrentState()->getStateId(), PlayerFetchStateId::PIN_ENTRY);
        EXPECT_FALSE(device().player->hasRegistrationProfile());
    }

    /** Advances beyond the receive window without progressing the app. */
    void expireChallenge() { clock.now += 3100; }
    /** Leaves the HTTP request queued past the original signed UTC deadline. */
    void expireTrustedTime() { clock.now += 3600000; }
    /** Simulates an unrelated wall clock step while HTTP waits to dispatch. */
    void stepWallClock() { clock.epoch += 5000; }

private:
    std::vector<cli::DeviceInstance> devices;
    SteppedClock clock;
    NdnPinTime* pinTime = nullptr;
    uint8_t attempt = 0;
    NativeLoggerDriver logger{"fresh-pin"};
};

TEST_F(FreshPinTest, KnownPinReachesIdleWithDecodedIdentity) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("0010");
    ASSERT_TRUE(cli::MockHttpServer::getInstance().getHistory().empty());
    deliverTime(PinTimeVector::reply());
    bool welcomed = false;
    for (int ticks = 0; ticks < 320; ++ticks) {
        tick();
        welcomed |= device().pdn->getActiveApp() == device().playerFetchApp &&
                    device().getCurrentState()->getStateId() == PlayerFetchStateId::WELCOME;
        if (device().pdn->getActiveApp() == device().hubApp &&
            device().getCurrentState()->getStateId() == IDLE)
            break;
    }
    const std::deque<cli::HttpHistoryEntry>& history =
    cli::MockHttpServer::getInstance().getHistory();
    ASSERT_EQ(history.size(), 1u);
    EXPECT_EQ(history.front().method, "GET");
    EXPECT_EQ(history.front().path, "/device/players/by-pin/0010");
    EXPECT_EQ(history.front().statusCode, 200);
    UUIDBytes expected;
    ASSERT_TRUE(UUIDBytes::parse("7d1f0c52-3a6e-4f0b-9c1d-2e8a4b6c0d11", expected));
    EXPECT_TRUE(welcomed);
    EXPECT_EQ(device().pdn->getActiveApp(), device().hubApp);
    EXPECT_EQ(device().getCurrentState()->getStateId(), IDLE);
    EXPECT_EQ(device().player->getServerPlayerId(), expected);
    EXPECT_STREQ(device().player->getServerPlayerName(), "Hunter0010");
    EXPECT_FALSE(device().playerProvider->getRecordKey()->isHeld());
    EXPECT_TRUE(device().pdn->getWirelessManager()->isEspNowReady());
}

TEST_F(FreshPinTest, UnknownPinReturnsToEntryWithoutProfile) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("9753");
    ASSERT_TRUE(cli::MockHttpServer::getInstance().getHistory().empty());
    deliverTime(PinTimeVector::reply());
    for (int ticks = 0; ticks < 320; ++ticks) {
        if (device().getCurrentState()->getStateId() == PlayerFetchStateId::PIN_ENTRY) break;
        ASSERT_EQ(device().getCurrentState()->getStateId(), PlayerFetchStateId::FETCH_PIN);
        tick();
    }
    const std::deque<cli::HttpHistoryEntry>& history =
    cli::MockHttpServer::getInstance().getHistory();
    ASSERT_EQ(history.size(), 1u);
    EXPECT_EQ(history.front().path, "/device/players/by-pin/9753");
    EXPECT_EQ(history.front().statusCode, 404);
    EXPECT_EQ(device().pdn->getActiveApp(), device().playerFetchApp);
    EXPECT_EQ(device().getCurrentState()->getStateId(), PlayerFetchStateId::PIN_ENTRY);
    EXPECT_FALSE(device().player->hasRegistrationProfile());
    EXPECT_TRUE(device().player->getServerPlayerId().isZero());
    EXPECT_FALSE(device().playerProvider->getRecordKey()->isHeld());
    EXPECT_TRUE(device().pdn->getWirelessManager()->isEspNowReady());
}

TEST_F(FreshPinTest, AbsentReplyDoesNotSendCredentials) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("0010");
    expectRefusedPin();
}

TEST_F(FreshPinTest, WrongSignerDoesNotSendCredentials) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("0010");
    deliverTime(PinTimeVector::reply(true));
    expectRefusedPin();
}

TEST_F(FreshPinTest, AlteredTimestampDoesNotSendCredentials) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("0010");
    std::array<uint8_t, NdnPinTime::REPLY_SIZE> reply = PinTimeVector::reply();
    reply[NdnPinTime::CHALLENGE_SIZE + NdnPinTime::UTC_SIZE - 1] ^= 1;
    deliverTime(reply);
    expectRefusedPin();
}

TEST_F(FreshPinTest, LateAndReplayedRepliesDoNotSendCredentials) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("0010");
    expireChallenge();
    deliverTime(PinTimeVector::reply());
    ASSERT_NO_FATAL_FAILURE(expectRefusedPin());
    enterPin("0010");
    deliverTime(PinTimeVector::reply());
    expectRefusedPin();
}

TEST_F(FreshPinTest, ReusesTrustedClockOnNextPinWithoutAnotherReply) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("9753");
    deliverTime(PinTimeVector::reply());
    for (int ticks = 0; ticks < 150; ++ticks)
        tick();
    ASSERT_EQ(device().getCurrentState()->getStateId(), PlayerFetchStateId::PIN_ENTRY);
    enterPin("9753");
    for (int ticks = 0; ticks < 150; ++ticks)
        tick();
    ASSERT_EQ(cli::MockHttpServer::getInstance().getHistory().size(), 2u);
    EXPECT_EQ(device().getCurrentState()->getStateId(), PlayerFetchStateId::PIN_ENTRY);
}

TEST_F(FreshPinTest, QueuedPinExpiresBeforeHttpDispatch) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("0010");
    deliverTime(PinTimeVector::reply());
    ASSERT_EQ(device().httpClientDriver->getPendingRequestCount(), 1U);
    expireTrustedTime();
    expectRefusedPin();
}

TEST_F(FreshPinTest, QueuedPinRefusesChangedWallClockBeforeHttpDispatch) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("0010");
    deliverTime(PinTimeVector::reply());
    ASSERT_EQ(device().httpClientDriver->getPendingRequestCount(), 1U);
    stepWallClock();
    expectRefusedPin();
}

TEST_F(FreshPinTest, DemoAndStaffedDeskAreExplicitChoicesWithoutTimeOrHttp) {
    ASSERT_NO_FATAL_FAILURE(reboot());
    device().primaryButtonDriver->execCallback(ButtonInteraction::LONG_PRESS);
    tick();
    ASSERT_EQ(device().getCurrentState()->getStateId(), PlayerFetchStateId::AWAIT_BAND);
    ASSERT_NO_FATAL_FAILURE(reboot());
    enterPin("0000");
    EXPECT_EQ(device().getCurrentState()->getStateId(), PlayerFetchStateId::CHOOSE_TEAM);
    EXPECT_TRUE(cli::MockHttpServer::getInstance().getHistory().empty());
}

// ============================================
// CLI ROLE COMMAND TEST SUITE
// ============================================

class CliRoleCommandTestSuite : public testing::Test {
public:
    void SetUp() override {
        globalClock_ = new NativeClockDriver("test_role_clock");
        globalLogger_ = new NativeLoggerDriver("test_role_logger");
        globalLogger_->setSuppressOutput(true);
        g_logger = globalLogger_;
        SimpleTimer::setPlatformClock(globalClock_);

        // Create two devices - hunter and bounty
        devices_.push_back(cli::DeviceFactory::createDevice(0, true));   // Hunter
        devices_.push_back(cli::DeviceFactory::createDevice(1, false));  // Bounty

        selectedDevice_ = 0;
        processor_ = new cli::CommandProcessor();
        renderer_ = new cli::Renderer();
    }

    void TearDown() override {
        delete renderer_;
        delete processor_;

        for (auto& dev : devices_) {
            cli::DeviceFactory::destroyDevice(dev);
        }
        devices_.clear();

        SimpleTimer::setPlatformClock(nullptr);
        g_logger = nullptr;
        delete globalLogger_;
        delete globalClock_;
    }

    std::vector<cli::DeviceInstance> devices_;
    int selectedDevice_;
    cli::CommandProcessor* processor_;
    cli::Renderer* renderer_;
    NativeClockDriver* globalClock_;
    NativeLoggerDriver* globalLogger_;
};

class CliSimulationTestSuite : public testing::Test {
public:
    /** A hunter and a bounty on a real clock, uncabled. */
    void SetUp() override {
        globalLogger.setSuppressOutput(true);
        g_logger = &globalLogger;
        SimpleTimer::setPlatformClock(&globalClock);
        devices.push_back(cli::DeviceFactory::createDevice(0, true));
        devices.push_back(cli::DeviceFactory::createDevice(1, false));
    }

    /** Drains the radio broker so no packet reaches a later test. */
    void TearDown() override {
        NativePeerBroker::getInstance().deliverPackets();
        for (cli::DeviceInstance& device : devices) {
            cli::DeviceFactory::destroyDevice(device);
        }
        SimpleTimer::setPlatformClock(nullptr);
        g_logger = nullptr;
    }

    std::vector<cli::DeviceInstance> devices;
    NativeClockDriver globalClock{"test_sim_clock"};
    NativeLoggerDriver globalLogger{"test_sim_logger"};
};

// Test: every simulated PDN boots into the hub with its own MAC test identity
void cliDevicesStartWithDistinctTestIdentities(CliSimulationTestSuite* suite) {
    for (cli::DeviceInstance& device : suite->devices) {
        ASSERT_EQ(device.pdn->getActiveApp(), device.hubApp);
        ASSERT_TRUE(device.player->hasRegistrationProfile());
        ASSERT_FALSE(device.player->getServerPlayerId().isZero());
        ASSERT_EQ(device.player->getServerPlayerId(),
                  Player::testPlayerIdFromMac(device.peerCommsDriver->getMacAddress()));
    }
    ASSERT_NE(suite->devices[0].player->getServerPlayerId(),
              suite->devices[1].player->getServerPlayerId());
    ASSERT_TRUE(suite->devices[0].player->isHunter());
    ASSERT_FALSE(suite->devices[1].player->isHunter());
}

// Test: a cabled hunter and bounty link through the simulator's own tick (HELLO + loop)
void cliSimulationCabledDevicesConnect(CliSimulationTestSuite* suite) {
    ASSERT_TRUE(cli::SerialCableBroker::getInstance().connect(0, 1));
    RemoteDeviceCoordinator* hunter = suite->devices[0].pdn->getRemoteDeviceCoordinator();
    RemoteDeviceCoordinator* bounty = suite->devices[1].pdn->getRemoteDeviceCoordinator();
    for (int tick = 0; tick < 200; tick++) {
        cli::advanceSimulation(suite->devices);
    }
    ASSERT_EQ(hunter->getJackStatus(SerialIdentifier::OUTPUT_JACK), JackStatus::CONNECTED);
    ASSERT_EQ(bounty->getJackStatus(SerialIdentifier::INPUT_JACK), JackStatus::CONNECTED);
}

// Test: a cabled duel between two test identities leaves one record on each PDN naming both
void cliDuelStoresOneRecordOnEachPdn(CliSimulationTestSuite* suite) {
    // cli-main seeds this at boot; the hunter draws the match id from it.
    IdGenerator::initialize(42);
    ASSERT_TRUE(cli::SerialCableBroker::getInstance().connect(0, 1));
    SteppedClock clock;
    SimpleTimer::setPlatformClock(&clock);

    MatchManager* matchManagers[2] = {suite->devices[0].gameSession->getContext().matchManager,
                                      suite->devices[1].gameSession->getContext().matchManager};
    for (int tick = 0; tick < 20000; tick++) {
        if (matchManagers[0]->getMatchSequenceNumber() == 1 &&
            matchManagers[1]->getMatchSequenceNumber() == 1) {
            break;
        }
        clock.now += 5;
        cli::advanceSimulation(suite->devices);
        for (int i = 0; i < 2; i++) {
            State* state = suite->devices[i].pdn->getActiveApp()->getCurrentState();
            if (state->getStateId() == MATCH && !matchManagers[i]->getHasPressedButton()) {
                suite->devices[i].primaryButtonDriver->execCallback(ButtonInteraction::PRESS);
            }
        }
    }
    SimpleTimer::setPlatformClock(&suite->globalClock);

    const UUIDBytes& hunterId = suite->devices[0].player->getServerPlayerId();
    const UUIDBytes& bountyId = suite->devices[1].player->getServerPlayerId();
    MatchRecord records[2] = {};
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(matchManagers[i]->getMatchSequenceNumber(), 1u) << "device " << i;
        EXPECT_EQ(matchManagers[i]->getCollectedHighWaterMark(), 0u);
        ASSERT_TRUE(matchManagers[i]->readRecord(1, records[i]));
        EXPECT_EQ(records[i].hunterPlayerId, hunterId);
        EXPECT_EQ(records[i].bountyPlayerId, bountyId);
        EXPECT_TRUE(records[i].winnerPlayerId == hunterId || records[i].winnerPlayerId == bountyId);
    }
    EXPECT_EQ(records[0].matchUuid, records[1].matchUuid);
    EXPECT_EQ(records[0].winnerPlayerId, records[1].winnerPlayerId);
}

// Test: role command shows selected device's role
void cliRoleCommandShowsSelectedDevice(CliRoleCommandTestSuite* suite) {
    // Selected device is 0 (hunter)
    suite->selectedDevice_ = 0;
    auto result = suite->processor_->execute("role", suite->devices_,
                                             suite->selectedDevice_, *suite->renderer_);

    ASSERT_FALSE(result.shouldQuit);
    ASSERT_EQ(result.message, "Device 0010: Hunter");
}

// Test: role <device> shows specific device's role
void cliRoleCommandShowsSpecificDevice(CliRoleCommandTestSuite* suite) {
    // Request bounty device by index
    suite->selectedDevice_ = 0;  // Hunter selected, but we ask for device 1
    auto result = suite->processor_->execute("role 1", suite->devices_,
                                             suite->selectedDevice_, *suite->renderer_);

    ASSERT_FALSE(result.shouldQuit);
    ASSERT_EQ(result.message, "Device 0011: Bounty");

    // Request bounty device by ID
    result = suite->processor_->execute("role 0011", suite->devices_,
                                        suite->selectedDevice_, *suite->renderer_);

    ASSERT_FALSE(result.shouldQuit);
    ASSERT_EQ(result.message, "Device 0011: Bounty");
}

// Test: role all shows all devices
void cliRoleCommandShowsAllDevices(CliRoleCommandTestSuite* suite) {
    auto result = suite->processor_->execute("role all", suite->devices_,
                                             suite->selectedDevice_, *suite->renderer_);

    ASSERT_FALSE(result.shouldQuit);
    ASSERT_EQ(result.message, "Device 0010 [0]: Hunter | Device 0011 [1]: Bounty");
}

// Test: roles alias works
void cliRoleCommandAliasWorks(CliRoleCommandTestSuite* suite) {
    suite->selectedDevice_ = 1;  // Bounty selected
    auto result = suite->processor_->execute("roles", suite->devices_,
                                             suite->selectedDevice_, *suite->renderer_);

    ASSERT_FALSE(result.shouldQuit);
    ASSERT_EQ(result.message, "Device 0011: Bounty");
}

// Test: role with invalid device shows error
void cliRoleCommandInvalidDevice(CliRoleCommandTestSuite* suite) {
    auto result = suite->processor_->execute("role 99", suite->devices_,
                                             suite->selectedDevice_, *suite->renderer_);

    ASSERT_FALSE(result.shouldQuit);
    ASSERT_EQ(result.message, "Invalid device");
}

// Test: role all with no devices shows "No devices"
void cliRoleCommandNoDevices(CliRoleCommandTestSuite* suite) {
    // Clear devices
    for (auto& dev : suite->devices_) {
        cli::DeviceFactory::destroyDevice(dev);
    }
    suite->devices_.clear();

    auto result = suite->processor_->execute("role all", suite->devices_,
                                             suite->selectedDevice_, *suite->renderer_);

    ASSERT_FALSE(result.shouldQuit);
    ASSERT_EQ(result.message, "No devices");
}

// Test: Reboot clears state history and resets lastStateId
void cliCommandRebootClearsHistory(CliCommandTestSuite* suite) {
    // Add some fake state history
    suite->device.stateHistory.push_back(1);
    suite->device.stateHistory.push_back(5);
    suite->device.stateHistory.push_back(7);
    suite->device.lastStateId = 7;

    ASSERT_EQ(suite->device.stateHistory.size(), 3u);
    ASSERT_EQ(suite->device.lastStateId, 7);

    std::vector<cli::DeviceInstance> devices;
    devices.push_back(std::move(suite->device));
    int selected = 0;
    cli::CommandProcessor processor;
    cli::Renderer renderer;
    processor.execute("reboot", devices, selected, renderer);
    suite->device = std::move(devices.front());

    EXPECT_TRUE(suite->device.stateHistory.empty());
    EXPECT_EQ(suite->device.lastStateId, -1);
    EXPECT_EQ(suite->device.pdn->getActiveApp(), suite->device.playerFetchApp);
    EXPECT_EQ(suite->device.getCurrentState()->getStateId(), PlayerFetchStateId::PIN_ENTRY);
}
