#pragma once

#include <vector>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <algorithm>
#include <limits>

namespace titanf2fs {

class CompressionEngine {
public:
    static constexpr size_t MAX_DECOMPRESS_SIZE = 64ULL * 1024ULL * 1024ULL; // 64 MiB

    static bool DecompressRLE(const std::vector<uint8_t>& src, std::vector<uint8_t>& dst, size_t maxOut = MAX_DECOMPRESS_SIZE) {
        dst.clear();
        if (maxOut > MAX_DECOMPRESS_SIZE) maxOut = MAX_DECOMPRESS_SIZE;
        if (src.empty()) return true;

        uint8_t flag = src[0];
        size_t i = 1;
        while (i < src.size()) {
            if (src[i] == flag) {
                if (i + 2 >= src.size()) return false;
                uint8_t count = src[i + 1];
                uint8_t byteVal = src[i + 2];
                i += 3;
                if (count > maxOut - dst.size()) return false;
                dst.insert(dst.end(), count, byteVal);
            } else {
                if (dst.size() >= maxOut) return false;
                dst.push_back(src[i++]);
            }
        }
        return true;
    }

    static bool CompressLZ4(const std::vector<uint8_t>& src, std::vector<uint8_t>& dst) {
        dst.clear();
        if (src.empty()) return true;
        if (src.size() > (std::numeric_limits<uint32_t>::max)()) return false;

        dst.reserve(4 + src.size() + (src.size() / 255) + 16);
        dst.resize(4);
        uint32_t origSize = static_cast<uint32_t>(src.size());
        std::memcpy(dst.data(), &origSize, 4);

        size_t ip = 0;
        size_t anchor = 0;
        const size_t srcLen = src.size();

        // Guard against unsigned underflow when srcLen < 12 (previously srcLen - 5 underflowed for srcLen < 5!)
        if (srcLen >= 12) {
            constexpr size_t HASH_LOG = 12;
            constexpr size_t HASH_SIZE = 1 << HASH_LOG;
            ptrdiff_t hashTable[HASH_SIZE];
            std::fill(std::begin(hashTable), std::end(hashTable), static_cast<ptrdiff_t>(-1));

            auto hash4 = [](const uint8_t* p) noexcept -> uint32_t {
                uint32_t val = 0;
                std::memcpy(&val, p, 4);
                return (val * 2654435761U) >> (32 - HASH_LOG);
            };

            const size_t mflimit = srcLen - 12;
            const size_t matchLimit = srcLen - 5;

            while (ip < mflimit) {
                uint32_t h = hash4(&src[ip]);
                ptrdiff_t ref = hashTable[h];
                hashTable[h] = static_cast<ptrdiff_t>(ip);

                if (ref >= 0 && (ip - static_cast<size_t>(ref)) < 65535 &&
                    std::memcmp(&src[static_cast<size_t>(ref)], &src[ip], 4) == 0) {

                    size_t refIdx = static_cast<size_t>(ref);
                    size_t litLen = ip - anchor;
                    size_t matchLen = 4;
                    while (ip + matchLen < matchLimit && src[refIdx + matchLen] == src[ip + matchLen]) {
                        matchLen++;
                    }

                    uint8_t token = static_cast<uint8_t>((std::min(litLen, size_t(15)) << 4) |
                                                         std::min(matchLen - 4, size_t(15)));
                    dst.push_back(token);

                    if (litLen >= 15) {
                        size_t rem = litLen - 15;
                        while (rem >= 255) { dst.push_back(255); rem -= 255; }
                        dst.push_back(static_cast<uint8_t>(rem));
                    }

                    dst.insert(dst.end(), src.begin() + static_cast<ptrdiff_t>(anchor),
                               src.begin() + static_cast<ptrdiff_t>(anchor + litLen));

                    uint16_t offset = static_cast<uint16_t>(ip - refIdx);
                    dst.push_back(static_cast<uint8_t>(offset & 0xFF));
                    dst.push_back(static_cast<uint8_t>((offset >> 8) & 0xFF));

                    if (matchLen - 4 >= 15) {
                        size_t rem = (matchLen - 4) - 15;
                        while (rem >= 255) { dst.push_back(255); rem -= 255; }
                        dst.push_back(static_cast<uint8_t>(rem));
                    }

                    ip += matchLen;
                    anchor = ip;
                } else {
                    ip++;
                }
            }
        }

        size_t litLen = srcLen - anchor;
        if (litLen > 0) {
            uint8_t token = static_cast<uint8_t>(std::min(litLen, size_t(15)) << 4);
            dst.push_back(token);
            if (litLen >= 15) {
                size_t rem = litLen - 15;
                while (rem >= 255) { dst.push_back(255); rem -= 255; }
                dst.push_back(static_cast<uint8_t>(rem));
            }
            dst.insert(dst.end(), src.begin() + static_cast<ptrdiff_t>(anchor), src.end());
        }

        return true;
    }

    static bool DecompressLZ4(const std::vector<uint8_t>& src, std::vector<uint8_t>& dst, size_t maxOut = MAX_DECOMPRESS_SIZE) {
        dst.clear();
        if (src.size() < 4) return false;

        uint32_t expectedSize = 0;
        std::memcpy(&expectedSize, src.data(), 4);
        const size_t cap = std::min(maxOut, MAX_DECOMPRESS_SIZE);
        if (expectedSize > cap) return false;
        if (expectedSize == 0) return src.size() == 4;

        dst.reserve(expectedSize);

        size_t ip = 4;
        while (ip < src.size()) {
            uint8_t token = src[ip++];
            size_t litLen = (token >> 4) & 0x0F;
            if (litLen == 15) {
                while (ip < src.size() && src[ip] == 255) {
                    if (litLen > expectedSize - dst.size()) return false;
                    litLen += 255;
                    ip++;
                }
                if (ip >= src.size()) return false;
                uint8_t extra = src[ip++];
                if (litLen > expectedSize - dst.size() || extra > (expectedSize - dst.size()) - litLen) return false;
                litLen += extra;
            }

            if (litLen > src.size() - ip || litLen > expectedSize - dst.size()) return false;
            dst.insert(dst.end(), src.begin() + static_cast<ptrdiff_t>(ip),
                       src.begin() + static_cast<ptrdiff_t>(ip + litLen));
            ip += litLen;

            if (ip >= src.size()) break;

            if (src.size() - ip < 2) return false;
            uint16_t offset = static_cast<uint16_t>(src[ip] | (static_cast<uint16_t>(src[ip + 1]) << 8));
            ip += 2;
            // Bounds check BEFORE subtraction
            if (offset == 0 || offset > dst.size()) return false;

            size_t matchLen = (token & 0x0F) + 4;
            if ((token & 0x0F) == 15) {
                while (ip < src.size() && src[ip] == 255) {
                    if (matchLen > expectedSize - dst.size()) return false;
                    matchLen += 255;
                    ip++;
                }
                if (ip >= src.size()) return false;
                uint8_t extra = src[ip++];
                if (matchLen > expectedSize - dst.size() || extra > (expectedSize - dst.size()) - matchLen) return false;
                matchLen += extra;
            }

            if (matchLen > expectedSize - dst.size()) return false;
            size_t copyFrom = dst.size() - offset;
            for (size_t k = 0; k < matchLen; ++k) {
                dst.push_back(dst[copyFrom + k]);
            }
        }

        return dst.size() == expectedSize;
    }
};

} // namespace titanf2fs
