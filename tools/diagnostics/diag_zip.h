// Link Diagnostics
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace linkdiag {

uint32_t Crc32(const void *data, size_t size);

// Raw DEFLATE (RFC 1951) with LZ77 matching and the fixed Huffman code: small,
// dependency-free, and what every ZIP reader accepts.
std::vector<uint8_t> Deflate(const uint8_t *data, size_t size);

// Writes a ZIP archive (deflated entries, or stored when DEFLATE would not make them smaller;
// UTF-8 names). Save never overwrites an existing file and returns false on I/O failure.
class ZipWriter {
public:
    void Add(const std::string &name, const std::string &content);
    bool Save(const std::wstring &path) const;
    static bool StoredIsSmaller(size_t size, size_t compressedSize) { return compressedSize >= size; }

private:
    struct Entry {
        std::string name;
        std::vector<uint8_t> compressed;
        uint32_t crc = 0;
        uint32_t size = 0;
        uint16_t method = 8; // 8 = deflate, 0 = stored
    };
    std::vector<Entry> entries_;
};

} // namespace linkdiag
