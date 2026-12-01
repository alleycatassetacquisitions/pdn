#include "checkin/checkin-command.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

class FileStore final : public OriginCheckin::KeyStore {
public:
    explicit FileStore(const char* path)
        : root(path) {}

    Read read(const char* name, uint8_t* bytes, size_t length) override {
        const std::filesystem::path path = root / name;
        if (!std::filesystem::exists(path)) return Read::ABSENT;
        std::ifstream input(path, std::ios::binary);
        if (!input.read(reinterpret_cast<char*>(bytes), length)) return Read::ERROR;
        return input.peek() == EOF && !input.bad() ? Read::PRESENT : Read::ERROR;
    }

    bool write(const char* name, const uint8_t* bytes, size_t length) override {
        std::ofstream output(root / name, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(bytes), length);
        output.close();
        return output.good();
    }

private:
    std::filesystem::path root;
};

int main(int argc, char** argv) {
    if (argc < 2 || argc > 4) return 2;
    FileStore store(argv[1]);
    OriginCheckin::OriginKey key(store);
    if (argc == 4 && std::string_view(argv[2]) == "sign-record") {
        OriginCheckin::Identity identity{};
        OriginCheckin::Signature signature{};
        const std::string_view record(argv[3]);
        if (!key.getIdentity(identity) ||
            !key.signRecord(reinterpret_cast<const uint8_t*>(record.data()), record.size(),
                            signature))
            return 1;
        std::array<char, 2 * OriginCheckin::Signature{}.der.size()> result{};
        OriginCheckin::Detail::encodeHex(signature.der.data(), signature.length, result.data());
        std::cout.write(result.data(), signature.length * 2);
        return 0;
    }
    if (argc != 2) return 2;
    std::string line;
    while (std::getline(std::cin, line)) {
        OriginCheckin::Response response{};
        if (OriginCheckin::handleCommand(key, line, response))
            std::cout << response.data() << std::flush;
    }
}
