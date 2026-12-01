#pragma once

#include <charconv>
#include <cstdint>
#include <string>

enum class StorageReadResult { FOUND, NOT_FOUND, ERROR };

class StorageInterface {
public:
    /** Implementations own their backing store and close it here. */
    virtual ~StorageInterface() = default;
    /** Stores a string under `ns`; returns the number of bytes written. */
    virtual size_t write(const std::string& ns, const std::string& key, const std::string& value) = 0;
    /** Reads a string back, or `defaultValue` when the key is unset. */
    virtual std::string read(const std::string& ns, const std::string& key, const std::string& defaultValue) = 0;
    /** Distinguishes confirmed absence from a failed read; changes `value` only on success. */
    virtual StorageReadResult readString(const std::string&, const std::string&, std::string&) {
        return StorageReadResult::ERROR;
    }
    /** Reads a canonical decimal uint32 string without collapsing errors to zero. */
    StorageReadResult readUInt32String(const std::string& ns, const std::string& key,
                                       uint32_t& value) {
        std::string text;
        const StorageReadResult result = readString(ns, key, text);
        if (result != StorageReadResult::FOUND) return result;
        uint32_t number = 0;
        const char* end = text.data() + text.size();
        const std::from_chars_result parsed = std::from_chars(text.data(), end, number);
        if (parsed.ec != std::errc{} || parsed.ptr != end ||
            (text.size() > 1 && text.front() == '0')) {
            return StorageReadResult::ERROR;
        }
        value = number;
        return StorageReadResult::FOUND;
    }
    /** Drops one key from `ns`. True when something was removed. */
    virtual bool remove(const std::string& ns, const std::string& key) = 0;
    /** Drops every key in `ns`. */
    virtual bool clear(const std::string& ns) = 0;
    /** Flushes and closes the backing store. */
    virtual void end() = 0;
    /** Reads one byte back, or `defaultValue` when the key is unset. */
    virtual uint8_t readUChar(const std::string& ns, const std::string& key, uint8_t defaultValue) = 0;
    /** Stores one byte under `ns`. */
    virtual size_t writeUChar(const std::string& ns, const std::string& key, uint8_t value) = 0;
};
