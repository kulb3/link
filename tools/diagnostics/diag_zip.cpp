// Link Diagnostics
#include "diag_zip.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

namespace linkdiag {

namespace {

class BitWriter {
public:
    explicit BitWriter(std::vector<uint8_t> &out) : out_(out) {}

    void Bits(uint32_t value, int count) // LSB first
    {
        buffer_ |= uint64_t(value) << used_;
        used_ += count;
        while (used_ >= 8) {
            out_.push_back(uint8_t(buffer_));
            buffer_ >>= 8;
            used_ -= 8;
        }
    }

    void Code(uint32_t code, int length) // Huffman codes are sent most significant bit first
    {
        uint32_t reversed = 0;
        for (int i = 0; i < length; ++i)
            reversed |= ((code >> i) & 1u) << (length - 1 - i);
        Bits(reversed, length);
    }

    void Flush()
    {
        if (used_ > 0)
            out_.push_back(uint8_t(buffer_));
        buffer_ = 0;
        used_ = 0;
    }

private:
    std::vector<uint8_t> &out_;
    uint64_t buffer_ = 0;
    int used_ = 0;
};

// Fixed literal/length code (RFC 1951 3.2.6).
void Literal(BitWriter &w, int symbol)
{
    if (symbol <= 143)
        w.Code(0x30 + symbol, 8);
    else if (symbol <= 255)
        w.Code(0x190 + (symbol - 144), 9);
    else if (symbol <= 279)
        w.Code(symbol - 256, 7);
    else
        w.Code(0xC0 + (symbol - 280), 8);
}

constexpr int kLengthBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr int kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr int kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                               257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

void Match(BitWriter &w, int length, int distance)
{
    int l = 28;
    while (kLengthBase[l] > length)
        --l;
    Literal(w, 257 + l);
    if (kLengthExtra[l])
        w.Bits(uint32_t(length - kLengthBase[l]), kLengthExtra[l]);
    int d = 29;
    while (kDistBase[d] > distance)
        --d;
    w.Code(uint32_t(d), 5);
    if (kDistExtra[d])
        w.Bits(uint32_t(distance - kDistBase[d]), kDistExtra[d]);
}

void DosTime(uint16_t &time, uint16_t &date)
{
    SYSTEMTIME now;
    GetLocalTime(&now);
    time = uint16_t((now.wHour << 11) | (now.wMinute << 5) | (now.wSecond / 2));
    date = uint16_t(((now.wYear - 1980) << 9) | (now.wMonth << 5) | now.wDay);
}

void Put16(std::vector<uint8_t> &out, uint32_t v)
{
    out.push_back(uint8_t(v));
    out.push_back(uint8_t(v >> 8));
}

void Put32(std::vector<uint8_t> &out, uint32_t v)
{
    Put16(out, v & 0xFFFF);
    Put16(out, v >> 16);
}

} // namespace

uint32_t Crc32(const void *data, size_t size)
{
    static uint32_t table[256];
    static const bool ready = [] {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        return true;
    }();
    (void)ready;
    uint32_t crc = 0xFFFFFFFFu;
    const auto *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i)
        crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

std::vector<uint8_t> Deflate(const uint8_t *data, size_t size)
{
    std::vector<uint8_t> out;
    out.reserve(size / 3 + 64);
    BitWriter w(out);
    w.Bits(1, 1); // BFINAL
    w.Bits(1, 2); // BTYPE = fixed Huffman

    constexpr int kHashBits = 15, kWindow = 32768, kMaxChain = 48, kMinMatch = 3, kMaxMatch = 258;
    std::vector<int32_t> head(size_t(1) << kHashBits, -1);
    std::vector<int32_t> prev(size, -1);
    auto hash = [&](size_t i) {
        return (uint32_t(data[i]) << 10 ^ uint32_t(data[i + 1]) << 5 ^ data[i + 2]) & ((1u << kHashBits) - 1);
    };
    auto insert = [&](size_t i) {
        if (i + 2 < size) {
            const uint32_t h = hash(i);
            prev[i] = head[h];
            head[h] = int32_t(i);
        }
    };

    size_t i = 0;
    while (i < size) {
        int bestLength = 0, bestDistance = 0;
        if (i + kMinMatch <= size) {
            const size_t limit = std::min<size_t>(kMaxMatch, size - i);
            int32_t candidate = head[hash(i)];
            for (int chain = 0; candidate >= 0 && chain < kMaxChain; ++chain, candidate = prev[size_t(candidate)]) {
                const size_t distance = i - size_t(candidate);
                if (distance > kWindow)
                    break;
                size_t length = 0;
                while (length < limit && data[size_t(candidate) + length] == data[i + length])
                    ++length;
                if (int(length) > bestLength) {
                    bestLength = int(length);
                    bestDistance = int(distance);
                    if (length == limit)
                        break;
                }
            }
        }
        if (bestLength >= kMinMatch) {
            Match(w, bestLength, bestDistance);
            for (int k = 0; k < bestLength; ++k)
                insert(i + size_t(k));
            i += size_t(bestLength);
        } else {
            Literal(w, data[i]);
            insert(i);
            ++i;
        }
    }
    Literal(w, 256); // end of block
    w.Flush();
    return out;
}

void ZipWriter::Add(const std::string &name, const std::string &content)
{
    Entry entry;
    entry.name = name;
    entry.size = uint32_t(content.size());
    entry.crc = Crc32(content.data(), content.size());
    entry.compressed = Deflate(reinterpret_cast<const uint8_t *>(content.data()), content.size());
    if (StoredIsSmaller(content.size(), entry.compressed.size())) {
        entry.compressed.assign(content.begin(), content.end());
        entry.method = 0;
    }
    entries_.push_back(std::move(entry));
}

bool ZipWriter::Save(const std::wstring &path) const
{
    uint16_t time = 0, date = 0;
    DosTime(time, date);
    std::vector<uint8_t> out, central;
    for (const auto &e : entries_) {
        const uint32_t offset = uint32_t(out.size());
        Put32(out, 0x04034B50);
        Put16(out, 20);     // version needed
        Put16(out, 0x0800); // UTF-8 names
        Put16(out, e.method);
        Put16(out, time);
        Put16(out, date);
        Put32(out, e.crc);
        Put32(out, uint32_t(e.compressed.size()));
        Put32(out, e.size);
        Put16(out, uint32_t(e.name.size()));
        Put16(out, 0);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.compressed.begin(), e.compressed.end());

        Put32(central, 0x02014B50);
        Put16(central, 20);
        Put16(central, 20);
        Put16(central, 0x0800);
        Put16(central, e.method);
        Put16(central, time);
        Put16(central, date);
        Put32(central, e.crc);
        Put32(central, uint32_t(e.compressed.size()));
        Put32(central, e.size);
        Put16(central, uint32_t(e.name.size()));
        Put16(central, 0); // extra
        Put16(central, 0); // comment
        Put16(central, 0); // disk
        Put16(central, 0); // internal attributes
        Put32(central, 0); // external attributes
        Put32(central, offset);
        central.insert(central.end(), e.name.begin(), e.name.end());
    }
    const uint32_t centralOffset = uint32_t(out.size());
    out.insert(out.end(), central.begin(), central.end());
    Put32(out, 0x06054B50);
    Put16(out, 0);
    Put16(out, 0);
    Put16(out, uint32_t(entries_.size()));
    Put16(out, uint32_t(entries_.size()));
    Put32(out, uint32_t(central.size()));
    Put32(out, centralOffset);
    Put16(out, 0);

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const bool ok = WriteFile(file, out.data(), DWORD(out.size()), &written, nullptr) && written == out.size();
    CloseHandle(file);
    if (!ok)
        DeleteFileW(path.c_str());
    return ok;
}

} // namespace linkdiag
