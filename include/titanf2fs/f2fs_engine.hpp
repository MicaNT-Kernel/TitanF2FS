#pragma once

#include "titanf2fs/f2fs_types.hpp"
#include "titanf2fs/crc32c.hpp"

#include <string>
#include <vector>
#include <fstream>
#include <memory>
#include <cmath>
#include <ctime>
#include <iostream>
#include <algorithm>
#include <unordered_map>
#include <mutex>
#include <limits>
#include <cstddef>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#endif

namespace titanf2fs {

class F2fsEngine {
public:
    F2fsEngine() = default;
    ~F2fsEngine() { Close(); }

    F2fsEngine(const F2fsEngine&) = delete;
    F2fsEngine& operator=(const F2fsEngine&) = delete;

    bool Open(const std::string& path, bool readOnly = true) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
        path_ = path;
        readOnly_ = readOnly;
        ioSectorSize_ = 512;
        isRawDevice_ = false;
        totalBytes_ = 0;

#ifdef _WIN32
        DWORD access = GENERIC_READ;
        if (!readOnly) access |= GENERIC_WRITE;
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;

        hFile_ = CreateFileA(
            path.c_str(),
            access,
            share,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
            nullptr
        );

        if (hFile_ == INVALID_HANDLE_VALUE) {
            return false;
        }

        LARGE_INTEGER liSize{};
        bool gotSize = (GetFileSizeEx(hFile_, &liSize) != FALSE);
        if (gotSize && liSize.QuadPart >= 0) {
            totalBytes_ = static_cast<uint64_t>(liSize.QuadPart);
        } else {
            GET_LENGTH_INFORMATION lenInfo{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(hFile_, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                                &lenInfo, sizeof(lenInfo), &bytesReturned, nullptr) &&
                lenInfo.Length.QuadPart >= 0) {
                totalBytes_ = static_cast<uint64_t>(lenInfo.Length.QuadPart);
            }
        }

        if (!gotSize || path.rfind("\\\\.\\", 0) == 0 || path.rfind("\\\\?\\", 0) == 0) {
            isRawDevice_ = true;
            DISK_GEOMETRY geom{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(hFile_, IOCTL_DISK_GET_DRIVE_GEOMETRY, nullptr, 0,
                                &geom, sizeof(geom), &bytesReturned, nullptr)) {
                uint32_t bps = geom.BytesPerSector;
                if (bps >= 512 && bps <= 65536 && (bps & (bps - 1)) == 0) {
                    ioSectorSize_ = bps;
                }
            }
        }
#else
        auto mode = std::ios::binary | std::ios::in;
        if (!readOnly) mode |= std::ios::out;
        fileStream_.open(path, mode);
        if (!fileStream_.is_open()) return false;

        fileStream_.seekg(0, std::ios::end);
        auto endPos = fileStream_.tellg();
        if (endPos > 0) totalBytes_ = static_cast<uint64_t>(endPos);
        fileStream_.seekg(0, std::ios::beg);
#endif

        if (!LoadSuperBlockLocked()) {
            CloseLocked();
            return false;
        }
        return true;
    }

    void Close() {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
    }

    [[nodiscard]] bool IsOpen() const noexcept { return isOpen_; }
    [[nodiscard]] bool IsReadOnly() const noexcept { return readOnly_; }
    [[nodiscard]] uint32_t BlockSize() const noexcept { return blockSize_; }
    [[nodiscard]] uint64_t TotalBlocks() const noexcept { return totalBlocks_; }
    [[nodiscard]] uint64_t TotalBytes() const noexcept { return totalBytes_; }
    [[nodiscard]] const std::string& VolumeLabel() const noexcept { return label_; }
    [[nodiscard]] const F2fsSuperBlock& SuperBlock() const noexcept { return sb_; }
    [[nodiscard]] const F2fsCheckpoint& Checkpoint() const noexcept { return cp_; }
    [[nodiscard]] uint32_t RootInode() const noexcept { return rootIno_; }
    [[nodiscard]] uint32_t ActiveCheckpointBlock() const noexcept { return activeCpBlkAddr_; }

    static bool ComputeInodeLayout(const F2fsInode& inode, uint32_t sbFeature, F2fsInodeLayout& out) noexcept {
        out = F2fsInodeLayout{};
        uint32_t extraSlots = 0;
        uint16_t extraIsize = 0;

        if (inode.i_inline & F2FS_EXTRA_ATTR) {
            const uint8_t* rawAddr = reinterpret_cast<const uint8_t*>(inode.i_addr);
            std::memcpy(&extraIsize, rawAddr, sizeof(extraIsize));
            if ((extraIsize % 4U) != 0) return false;
            extraSlots = extraIsize / 4U;
            if (extraSlots >= DEF_ADDRS_PER_INODE) return false;
        }

        uint32_t xattrSlots = 0;
        if (inode.i_inline & F2FS_INLINE_XATTR) {
            if ((inode.i_inline & F2FS_EXTRA_ATTR) &&
                (sbFeature & F2FS_FEATURE_FLEXIBLE_INLINE_XATTR) &&
                extraIsize >= 4) {
                uint16_t flexAddrs = 0;
                const uint8_t* rawAddr = reinterpret_cast<const uint8_t*>(inode.i_addr);
                std::memcpy(&flexAddrs, rawAddr + 2, sizeof(flexAddrs));
                xattrSlots = (flexAddrs > 0) ? flexAddrs : DEFAULT_INLINE_XATTR_ADDRS;
            } else {
                xattrSlots = DEFAULT_INLINE_XATTR_ADDRS;
            }
        }

        if (extraSlots + xattrSlots > DEF_ADDRS_PER_INODE) {
            return false;
        }

        out.extraSlots = extraSlots;
        out.xattrSlots = xattrSlots;
        out.addrPerInode = DEF_ADDRS_PER_INODE - extraSlots - xattrSlots;
        out.inlineOffsetBytes = static_cast<size_t>(extraSlots + DEF_INLINE_RESERVED_SIZE) * sizeof(uint32_t);

        if (out.addrPerInode > DEF_INLINE_RESERVED_SIZE) {
            out.maxInlineBytes = static_cast<size_t>(out.addrPerInode - DEF_INLINE_RESERVED_SIZE) * sizeof(uint32_t);
            // Linux F2FS formula: NR_INLINE_DENTRY = (MAX_INLINE_DATA * 8) / ((11 + 8) * 8 + 1)
            out.nrInlineDentry = static_cast<uint32_t>((out.maxInlineBytes * 8ULL) / ((SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN) * 8ULL + 1ULL));
            out.inlineBitmapBytes = (out.nrInlineDentry + 7U) / 8U;
            size_t entryBytes = static_cast<size_t>(out.nrInlineDentry) * (SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN);
            if (out.maxInlineBytes >= entryBytes + out.inlineBitmapBytes) {
                out.inlineReservedBytes = out.maxInlineBytes - (entryBytes + out.inlineBitmapBytes);
            } else {
                out.nrInlineDentry = 0;
                out.inlineBitmapBytes = 0;
                out.inlineReservedBytes = 0;
            }
        }
        return true;
    }

    bool ReadBytes(uint64_t offset, size_t size, void* outBuf) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadBytesLocked(offset, size, outBuf);
    }

    bool WriteBytes(uint64_t offset, size_t size, const void* inBuf) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return WriteBytesLocked(offset, size, inBuf);
    }

    bool ReadBlock(uint32_t blkAddr, void* outBuf) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadBlockLocked(blkAddr, outBuf);
    }

    uint32_t CalculateNatBlockAddr(uint32_t nid) const noexcept {
        constexpr uint32_t NAT_ENTRY_PER_BLOCK = 455;
        uint32_t blockOff = nid / NAT_ENTRY_PER_BLOCK;
        uint32_t logBlocksPerSeg = sb_.log_blocks_per_seg;
        if (logBlocksPerSeg == 0 || logBlocksPerSeg >= 30) logBlocksPerSeg = 9;
        uint32_t blocksPerSeg = 1U << logBlocksPerSeg;

        uint32_t segOff = blockOff >> logBlocksPerSeg;
        uint64_t blkAddr64 = static_cast<uint64_t>(sb_.nat_blkaddr) +
                             (static_cast<uint64_t>(segOff) << (logBlocksPerSeg + 1U)) +
                             (blockOff & (blocksPerSeg - 1U));

        // F2FS NAT version bitmap uses MSB-first bit ordering (f2fs_test_bit: 0x80 >> (nr & 7))
        if (!natBitmap_.empty()) {
            size_t byteIdx = blockOff >> 3U;
            uint8_t bitMask = static_cast<uint8_t>(0x80U >> (blockOff & 7U));
            if (byteIdx < natBitmap_.size() && (natBitmap_[byteIdx] & bitMask)) {
                blkAddr64 += blocksPerSeg;
            }
        }

        if (blkAddr64 > (std::numeric_limits<uint32_t>::max)()) {
            return NEW_ADDR;
        }
        return static_cast<uint32_t>(blkAddr64);
    }

    bool ResolveNodeBlock(uint32_t nid, uint32_t& outBlkAddr) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ResolveNodeBlockLocked(nid, outBlkAddr);
    }

    bool ReadNode(uint32_t nid, F2fsNode& outNode) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadNodeLocked(nid, outNode);
    }

    bool ReadInode(uint32_t ino, F2fsInode& outInode) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadInodeLocked(ino, outInode);
    }

    bool ResolveDataBlock(const F2fsInode& inode, uint32_t logicalBlock, uint32_t& outPhysicalBlock) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ResolveDataBlockLocked(inode, logicalBlock, outPhysicalBlock);
    }

    bool ReadDirectory(uint32_t dirIno, std::vector<F2fsDirEntryInfo>& outEntries) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadDirectoryLocked(dirIno, outEntries);
    }

    bool ReadFileData(const F2fsInode& inode, uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadFileDataLocked(inode, fileOffset, size, outData);
    }

    bool ResolvePath(const std::string& path, uint32_t& outIno) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ResolvePathLocked(path, outIno);
    }

    bool CheckAndScrub(F2fsScrubReport& report) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return CheckAndScrubLocked(report);
    }

    static bool FormatVolume(const std::string& path, uint64_t sizeBytes, const std::string& label = "Flash Storage") {
        constexpr uint32_t BLK_SIZE = F2FS_BLKSIZE;
        constexpr uint32_t BLKS_PER_SEG = F2FS_BLOCKS_PER_SEGMENT; // 512 blocks = 2 MB

        if (sizeBytes < 38ULL * 1024 * 1024) { // Minimum ~38 MB
            sizeBytes = 38ULL * 1024 * 1024;
        }

        uint64_t totalBlocks = sizeBytes / BLK_SIZE;

        // Segment Allocation Layout (starting at segment0_blkaddr = 512):
        // Segment 0..1: Checkpoint Pack (blocks 512..1535 = 2 segments)
        // Segment 2..3: SIT (blocks 1536..2559 = 2 segments)
        // Segment 4..5: NAT (blocks 2560..3583 = 2 segments)
        // Segment 6:    SSA (blocks 3584..4095 = 1 segment)
        // Segment 7..N: Main Area (starts at block 4096)
        constexpr uint32_t segment0Blk = 512;
        constexpr uint32_t cpBlk       = 512;
        constexpr uint32_t sitBlk      = 1536;
        constexpr uint32_t natBlk      = 2560;
        constexpr uint32_t ssaBlk      = 3584;
        constexpr uint32_t mainBlk     = 4096;
        constexpr uint32_t metaSegments = 2 + 2 + 2 + 1; // 7 metadata segments

        uint32_t usableSegments = static_cast<uint32_t>((totalBlocks - segment0Blk) / BLKS_PER_SEG);
        if (usableSegments <= metaSegments) return false;
        uint32_t mainSegments = usableSegments - metaSegments;
        uint32_t segmentCount = metaSegments + mainSegments; // Exact sum of ckpt+sit+nat+ssa+main!
        uint32_t rsvdSegments = std::min<uint32_t>(4, mainSegments / 4);
        uint32_t overprovSegments = std::min<uint32_t>(6, mainSegments / 3);
        uint32_t freeSegments = (mainSegments > 2) ? (mainSegments - 2) : (mainSegments > 1 ? mainSegments - 1 : 0);

        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;

        std::vector<uint8_t> zeroBlock(BLK_SIZE, 0);
        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));

        // 1. Superblock Setup (Offset 1024 & Backup Offset 5120) with valid F2fsCrc32
        F2fsSuperBlock sb{};
        sb.magic = F2FS_SUPER_MAGIC;
        sb.major_ver = 1;
        sb.minor_ver = 16;
        sb.log_sectorsize = 9;
        sb.log_sectors_per_block = 3;
        sb.log_blocksize = 12;
        sb.log_blocks_per_seg = 9;
        sb.segs_per_sec = 1;
        sb.secs_per_zone = 1;
        sb.checksum_offset = static_cast<uint32_t>(offsetof(F2fsSuperBlock, crc));
        sb.block_count = totalBlocks;
        sb.section_count = mainSegments;
        sb.segment_count = segmentCount;
        sb.segment_count_ckpt = 2;
        sb.segment_count_sit = 2;
        sb.segment_count_nat = 2;
        sb.segment_count_ssa = 1;
        sb.segment_count_main = mainSegments;
        sb.segment0_blkaddr = segment0Blk;
        sb.cp_blkaddr = cpBlk;
        sb.sit_blkaddr = sitBlk;
        sb.nat_blkaddr = natBlk;
        sb.ssa_blkaddr = ssaBlk;
        sb.main_blkaddr = mainBlk;
        sb.root_ino = F2FS_ROOT_INO;
        sb.node_ino = F2FS_NODE_INO;
        sb.meta_ino = F2FS_META_INO;
        sb.feature = F2FS_FEATURE_SB_CHKSUM;

        for (int i = 0; i < 16; ++i) {
            sb.uuid[i] = static_cast<uint8_t>((std::rand() ^ (sizeBytes >> (i * 2))) & 0xFF);
        }
        sb.uuid[6] = (sb.uuid[6] & 0x0F) | 0x40;
        sb.uuid[8] = (sb.uuid[8] & 0x3F) | 0x80;

        // Encode UTF-8 label into UTF-16LE volume_name[512]
        EncodeUtf8ToUtf16Le(label, sb.volume_name, 511);

        sb.crc = F2fsCrc32::Calculate(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&sb), sb.checksum_offset),
            F2FS_SUPER_MAGIC
        );

        // 2. Checkpoint Setup
        F2fsCheckpoint cp{};
        cp.checkpoint_ver = 1;
        cp.user_block_count = static_cast<uint64_t>(mainSegments) * BLKS_PER_SEG;
        cp.valid_block_count = 2; // Root inode block + Root dentry block
        cp.rsvd_segment_count = rsvdSegments;
        cp.overprov_segment_count = overprovSegments;
        cp.free_segment_count = freeSegments;
        cp.ckpt_flags = CP_UMOUNT_FLAG | CP_COMPACT_SUM_FLAG;
        cp.cp_pack_total_block_count = 6;
        cp.cp_pack_start_sum = 1;
        cp.valid_node_count = 1;  // Root inode (Node 3)
        cp.valid_inode_count = 1; // Root inode (Inode 3)
        cp.next_free_nid = 4;
        cp.sit_ver_bitmap_bytesize = 64;
        cp.nat_ver_bitmap_bytesize = 64;
        cp.checksum_offset = 4092;

        // 3. Root Inode (Node 3) Setup
        F2fsNode rootNode{};
        rootNode.inode.i_mode = F2FS_S_IFDIR | 0755;
        rootNode.inode.i_links = 2;
        rootNode.inode.i_size = BLK_SIZE;
        rootNode.inode.i_blocks = 2;
        rootNode.inode.i_atime = nowSec;
        rootNode.inode.i_ctime = nowSec;
        rootNode.inode.i_mtime = nowSec;
        rootNode.inode.i_current_depth = 1;
        rootNode.inode.i_pino = F2FS_ROOT_INO;
        rootNode.inode.i_addr[0] = mainBlk + 1; // Data block 0 at block mainBlk + 1
        rootNode.footer.nid = F2FS_ROOT_INO;
        rootNode.footer.ino = F2FS_ROOT_INO;
        rootNode.footer.cp_ver = 1;

        // 4. Root Directory Dentry Block with spec-compliant '.' and '..' entries
        F2fsDentryBlock rootDblk{};
        rootDblk.dentry_bitmap[0] = 0x03; // Slots 0 ('.') and 1 ('..') active
        rootDblk.dentry[0].hash_code = 0;
        rootDblk.dentry[0].ino = F2FS_ROOT_INO;
        rootDblk.dentry[0].name_len = 1;
        rootDblk.dentry[0].file_type = F2FS_FT_DIR;
        rootDblk.filename[0][0] = '.';

        rootDblk.dentry[1].hash_code = 0;
        rootDblk.dentry[1].ino = F2FS_ROOT_INO;
        rootDblk.dentry[1].name_len = 2;
        rootDblk.dentry[1].file_type = F2FS_FT_DIR;
        rootDblk.filename[1][0] = '.';
        rootDblk.filename[1][1] = '.';

        // 5. NAT Entry for Root Inode (NID 3)
        F2fsNatEntry rootNat{};
        rootNat.version = 0;
        rootNat.ino = F2FS_ROOT_INO;
        rootNat.block_addr = mainBlk;

        // Pre-allocate full file size
        if (totalBlocks > 0) {
            out.seekp(static_cast<std::streamoff>((totalBlocks - 1) * BLK_SIZE), std::ios::beg);
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }

        // Write Superblock 0 (offset 1024) and Superblock 1 (offset 5120)
        out.seekp(F2FS_SUPER_OFFSET, std::ios::beg);
        out.write(reinterpret_cast<const char*>(&sb), sizeof(sb));
        out.seekp(F2FS_SUPER_OFFSET2, std::ios::beg);
        out.write(reinterpret_cast<const char*>(&sb), sizeof(sb));

        // Prepare Checkpoint Block (4KB) with valid F2fsCrc32 at offset 4092 (0xFFC)
        std::vector<uint8_t> cpBlock(BLK_SIZE, 0);
        std::memcpy(cpBlock.data(), &cp, sizeof(cp));
        uint32_t cpCrc = F2fsCrc32::Calculate(std::span<const uint8_t>(cpBlock.data(), 4092), F2FS_SUPER_MAGIC);
        std::memcpy(cpBlock.data() + 4092, &cpCrc, 4);

        auto writeBlockAt = [&](uint64_t blk, const void* data) {
            out.seekp(static_cast<std::streamoff>(blk * BLK_SIZE), std::ios::beg);
            out.write(reinterpret_cast<const char*>(data), BLK_SIZE);
        };

        // CP Pack 0 (Header at 512, Footer at 517) & CP Pack 1 (Header at 1024, Footer at 1029)
        writeBlockAt(cpBlk, cpBlock.data());
        writeBlockAt(cpBlk + cp.cp_pack_total_block_count - 1, cpBlock.data());
        writeBlockAt(cpBlk + BLKS_PER_SEG, cpBlock.data());
        writeBlockAt(cpBlk + BLKS_PER_SEG + cp.cp_pack_total_block_count - 1, cpBlock.data());

        // Block 2560: NAT Area (Segment 4)
        std::vector<uint8_t> natBlock(BLK_SIZE, 0);
        std::memcpy(natBlock.data() + (F2FS_ROOT_INO * sizeof(F2fsNatEntry)), &rootNat, sizeof(rootNat));
        writeBlockAt(natBlk, natBlock.data());

        // Root Inode (Node 3) at block 4096 & Root Dentry Block at block 4097
        writeBlockAt(mainBlk, &rootNode);
        writeBlockAt(mainBlk + 1, &rootDblk);

        out.flush();
        return out.good();
    }

private:
    static constexpr uint32_t MAX_CP_PAYLOAD_BLOCKS = 1024U; // 4 MiB max payload
    static constexpr size_t   MAX_BITMAP_BYTES      = 4ULL * 1024 * 1024;

    static std::string DecodeUtf16LeToUtf8(const uint16_t* src, size_t maxUnits) {
        std::string out;
        for (size_t i = 0; i < maxUnits && src[i] != 0; ++i) {
            uint32_t cp = src[i];
            if (cp >= 0xD800 && cp <= 0xDBFF && (i + 1) < maxUnits &&
                src[i + 1] >= 0xDC00 && src[i + 1] <= 0xDFFF) {
                uint32_t hi = cp - 0xD800;
                uint32_t lo = src[++i] - 0xDC00;
                cp = 0x10000 + ((hi << 10) | lo);
            }
            if (cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }
        return out;
    }

    static void EncodeUtf8ToUtf16Le(const std::string& utf8, uint16_t* dst, size_t maxUnits) {
        size_t outIdx = 0;
        size_t i = 0;
        while (i < utf8.size() && outIdx < maxUnits) {
            uint8_t c = static_cast<uint8_t>(utf8[i]);
            uint32_t cp = 0;
            if (c < 0x80) {
                cp = c;
                i += 1;
            } else if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
                cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(utf8[i + 1]) & 0x3F);
                i += 2;
            } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
                cp = ((c & 0x0F) << 12) |
                     ((static_cast<uint8_t>(utf8[i + 1]) & 0x3F) << 6) |
                     (static_cast<uint8_t>(utf8[i + 2]) & 0x3F);
                i += 3;
            } else if ((c & 0xF8) == 0xF0 && i + 3 < utf8.size()) {
                cp = ((c & 0x07) << 18) |
                     ((static_cast<uint8_t>(utf8[i + 1]) & 0x3F) << 12) |
                     ((static_cast<uint8_t>(utf8[i + 2]) & 0x3F) << 6) |
                     (static_cast<uint8_t>(utf8[i + 3]) & 0x3F);
                i += 4;
            } else {
                cp = '?';
                i += 1;
            }

            if (cp <= 0xFFFF) {
                dst[outIdx++] = static_cast<uint16_t>(cp);
            } else if (outIdx + 1 < maxUnits) {
                cp -= 0x10000;
                dst[outIdx++] = static_cast<uint16_t>(0xD800 | (cp >> 10));
                dst[outIdx++] = static_cast<uint16_t>(0xDC00 | (cp & 0x3FF));
            } else {
                break;
            }
        }
        if (outIdx <= maxUnits) {
            dst[outIdx] = 0;
        }
    }

    void CloseLocked() {
#ifdef _WIN32
        if (hFile_ != INVALID_HANDLE_VALUE && hFile_ != nullptr) {
            CloseHandle(hFile_);
            hFile_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fileStream_.is_open()) {
            fileStream_.close();
        }
#endif
        natBitmap_.clear();
        natJournalCache_.clear();
        isOpen_ = false;
        isRawDevice_ = false;
    }

#ifdef _WIN32
    bool ReadFileOverlappedExact(uint64_t offset, size_t size, void* outBuf) {
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t totalRead = 0;
        while (totalRead < size) {
            uint64_t curOff = offset + totalRead;
            DWORD toRead = static_cast<DWORD>(std::min<size_t>(size - totalRead, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD bytesRead = 0;
            if (!ReadFile(hFile_, dst + totalRead, toRead, &bytesRead, &ov) || bytesRead == 0) {
                return false;
            }
            totalRead += bytesRead;
        }
        return true;
    }

    bool ReadBytesSectorAlignedLocked(uint64_t offset, size_t size, void* outBuf) {
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        if (offset > (std::numeric_limits<uint64_t>::max)() - size) return false;
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t done = 0;
        constexpr size_t MAX_BOUNCE = 1024 * 1024;
        std::vector<uint8_t> bounce;

        while (done < size) {
            uint64_t curOff = offset + done;
            uint64_t alignedStart = (curOff / sec) * sec;
            size_t headPad = static_cast<size_t>(curOff - alignedStart);
            size_t maxPayload = (MAX_BOUNCE > headPad) ? (MAX_BOUNCE - headPad) : static_cast<size_t>(sec);
            size_t step = std::min<size_t>(size - done, maxPayload);
            uint64_t alignedLen = ((headPad + step + sec - 1) / sec) * sec;

            if (bounce.size() < alignedLen) {
                bounce.resize(static_cast<size_t>(alignedLen));
            }
            if (!ReadFileOverlappedExact(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            std::memcpy(dst + done, bounce.data() + headPad, step);
            done += step;
        }
        return true;
    }
#endif

    bool ReadBytesLocked(uint64_t offset, size_t size, void* outBuf) {
        if (!outBuf || size == 0) return true;

#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        const bool unaligned = ((offset % sec) != 0) || ((size % sec) != 0);
        if (isRawDevice_ && unaligned) {
            return ReadBytesSectorAlignedLocked(offset, size, outBuf);
        }
        if (ReadFileOverlappedExact(offset, size, outBuf)) {
            return true;
        }
        if (unaligned && GetLastError() == ERROR_INVALID_PARAMETER) {
            isRawDevice_ = true;
            return ReadBytesSectorAlignedLocked(offset, size, outBuf);
        }
        return false;
#else
        if (!fileStream_.is_open()) return false;
        fileStream_.clear();
        fileStream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!fileStream_.good()) return false;
        fileStream_.read(reinterpret_cast<char*>(outBuf), static_cast<std::streamsize>(size));
        return fileStream_.gcount() == static_cast<std::streamsize>(size);
#endif
    }

    bool WriteBytesLocked(uint64_t offset, size_t size, const void* inBuf) {
        if (readOnly_ || !inBuf || size == 0) return false;

#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t totalWritten = 0;
        while (totalWritten < size) {
            uint64_t curOff = offset + totalWritten;
            DWORD toWrite = static_cast<DWORD>(std::min<size_t>(size - totalWritten, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD written = 0;
            if (!WriteFile(hFile_, src + totalWritten, toWrite, &written, &ov) || written == 0) {
                return false;
            }
            totalWritten += written;
        }
        return true;
#else
        if (!fileStream_.is_open()) return false;
        fileStream_.clear();
        fileStream_.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
        fileStream_.write(reinterpret_cast<const char*>(inBuf), static_cast<std::streamsize>(size));
        return fileStream_.good();
#endif
    }

    bool IsValidBlockAddr(uint32_t blkAddr) const noexcept {
        return blkAddr != NULL_ADDR && blkAddr != NEW_ADDR && blkAddr != COMPRESS_ADDR &&
               static_cast<uint64_t>(blkAddr) < totalBlocks_;
    }

    bool ReadBlockLocked(uint32_t blkAddr, void* outBuf) {
        if (!IsValidBlockAddr(blkAddr) || !outBuf) return false;
        uint64_t byteOffset = static_cast<uint64_t>(blkAddr) * static_cast<uint64_t>(blockSize_);
        return ReadBytesLocked(byteOffset, blockSize_, outBuf);
    }

    bool ValidateSuperBlockStruct(const F2fsSuperBlock& cand) const noexcept {
        if (cand.magic != F2FS_SUPER_MAGIC) return false;
        if (cand.log_blocksize < 9 || cand.log_blocksize > 16) return false;
        if (cand.log_blocks_per_seg < 1 || cand.log_blocks_per_seg >= 30) return false;
        if (cand.block_count == 0) return false;
        if (cand.cp_payload > MAX_CP_PAYLOAD_BLOCKS) return false;
        if (cand.checksum_offset != 0) {
            if (cand.checksum_offset != offsetof(F2fsSuperBlock, crc)) return false;
            uint32_t calc = F2fsCrc32::Calculate(
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&cand), cand.checksum_offset),
                F2FS_SUPER_MAGIC
            );
            if (calc != cand.crc) return false;
        }
        return true;
    }

    bool ValidateCheckpointPackLocked(uint32_t cpStartBlk, uint32_t blksPerSeg, F2fsCheckpoint& outCp) {
        if (blockSize_ < sizeof(F2fsCheckpoint) + 4) return false;
        if (static_cast<uint64_t>(cpStartBlk) >= totalBlocks_) return false;

        std::vector<uint8_t> hdrBuf(blockSize_, 0);
        if (!ReadBytesLocked(static_cast<uint64_t>(cpStartBlk) * blockSize_, blockSize_, hdrBuf.data())) {
            return false;
        }

        F2fsCheckpoint hdrCp{};
        std::memcpy(&hdrCp, hdrBuf.data(), sizeof(F2fsCheckpoint));

        // Verify header checksum_offset and F2fsCrc32
        constexpr uint32_t MIN_CHKSUM_OFF = 0xC0; // offsetof(F2fsCheckpoint, sit_nat_version_bitmap)
        if (hdrCp.checksum_offset < MIN_CHKSUM_OFF || hdrCp.checksum_offset > blockSize_ - 4 ||
            (hdrCp.checksum_offset % 4U) != 0) {
            return false;
        }
        uint32_t hdrStoredCrc = 0;
        std::memcpy(&hdrStoredCrc, hdrBuf.data() + hdrCp.checksum_offset, 4);
        uint32_t hdrCalcCrc = F2fsCrc32::Calculate(
            std::span<const uint8_t>(hdrBuf.data(), hdrCp.checksum_offset), F2FS_SUPER_MAGIC);
        if (hdrCalcCrc != hdrStoredCrc) {
            return false;
        }

        // Validate pack total block count and read footer checkpoint block
        if (hdrCp.cp_pack_total_block_count < 2 || hdrCp.cp_pack_total_block_count > blksPerSeg) {
            return false;
        }
        uint64_t footerBlk = static_cast<uint64_t>(cpStartBlk) + (hdrCp.cp_pack_total_block_count - 1U);
        if (footerBlk >= totalBlocks_) return false;

        std::vector<uint8_t> ftrBuf(blockSize_, 0);
        if (!ReadBytesLocked(footerBlk * blockSize_, blockSize_, ftrBuf.data())) {
            return false;
        }

        F2fsCheckpoint ftrCp{};
        std::memcpy(&ftrCp, ftrBuf.data(), sizeof(F2fsCheckpoint));

        if (ftrCp.checksum_offset < MIN_CHKSUM_OFF || ftrCp.checksum_offset > blockSize_ - 4 ||
            (ftrCp.checksum_offset % 4U) != 0) {
            return false;
        }
        uint32_t ftrStoredCrc = 0;
        std::memcpy(&ftrStoredCrc, ftrBuf.data() + ftrCp.checksum_offset, 4);
        uint32_t ftrCalcCrc = F2fsCrc32::Calculate(
            std::span<const uint8_t>(ftrBuf.data(), ftrCp.checksum_offset), F2FS_SUPER_MAGIC);
        if (ftrCalcCrc != ftrStoredCrc) {
            return false;
        }

        // Header and footer checkpoint_ver MUST match (prevents torn-write corruption!)
        if (hdrCp.checkpoint_ver != ftrCp.checkpoint_ver) {
            return false;
        }

        outCp = hdrCp;
        return true;
    }

    bool LoadSuperBlockLocked() {
        F2fsSuperBlock cand{};
        bool sbOk = false;

        if (ReadBytesLocked(F2FS_SUPER_OFFSET, sizeof(F2fsSuperBlock), &cand) &&
            ValidateSuperBlockStruct(cand)) {
            sb_ = cand;
            sbOk = true;
        } else if (ReadBytesLocked(F2FS_SUPER_OFFSET2, sizeof(F2fsSuperBlock), &cand) &&
                   ValidateSuperBlockStruct(cand)) {
            sb_ = cand;
            sbOk = true;
        }

        if (!sbOk) return false;

        blockSize_ = 1U << sb_.log_blocksize;
        totalBlocks_ = sb_.block_count;
        rootIno_ = (sb_.root_ino != 0) ? sb_.root_ino : F2FS_ROOT_INO;

        if (totalBytes_ == 0) {
            totalBytes_ = totalBlocks_ * static_cast<uint64_t>(blockSize_);
        }

        label_ = DecodeUtf16LeToUtf8(sb_.volume_name, 512);
        if (label_.empty()) label_ = "Flash Storage";

        // Validate Checkpoint Pack A and Pack B (CRC32 + header/footer checkpoint_ver match)
        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        F2fsCheckpoint cp0{};
        F2fsCheckpoint cp1{};
        bool cp0Valid = ValidateCheckpointPackLocked(sb_.cp_blkaddr, blksPerSeg, cp0);
        bool cp1Valid = ValidateCheckpointPackLocked(sb_.cp_blkaddr + blksPerSeg, blksPerSeg, cp1);

        if (!cp0Valid && !cp1Valid) {
            return false;
        } else if (cp0Valid && cp1Valid) {
            if (cp1.checkpoint_ver > cp0.checkpoint_ver) {
                cp_ = cp1;
                activeCpBlkAddr_ = sb_.cp_blkaddr + blksPerSeg;
            } else {
                cp_ = cp0;
                activeCpBlkAddr_ = sb_.cp_blkaddr;
            }
        } else if (cp1Valid) {
            cp_ = cp1;
            activeCpBlkAddr_ = sb_.cp_blkaddr + blksPerSeg;
        } else {
            cp_ = cp0;
            activeCpBlkAddr_ = sb_.cp_blkaddr;
        }

        LoadNatBitmapLocked();
        LoadNatJournalLocked();

        isOpen_ = true;
        return true;
    }

    void LoadNatBitmapLocked() {
        natBitmap_.clear();
        uint32_t natBytes = cp_.nat_ver_bitmap_bytesize;
        if (natBytes == 0 || natBytes > MAX_BITMAP_BYTES) return;
        if (sb_.cp_payload > MAX_CP_PAYLOAD_BLOCKS) return;

        uint64_t totalCpHeaderBytes64 = static_cast<uint64_t>(blockSize_) * (1ULL + static_cast<uint64_t>(sb_.cp_payload));
        if (totalCpHeaderBytes64 == 0 || totalCpHeaderBytes64 > MAX_BITMAP_BYTES + blockSize_) return;

        std::vector<uint8_t> fullCpData(static_cast<size_t>(totalCpHeaderBytes64), 0);
        if (!ReadBytesLocked(static_cast<uint64_t>(activeCpBlkAddr_) * blockSize_, fullCpData.size(), fullCpData.data())) {
            return;
        }

        constexpr size_t bitmapStartOffset = 0xC0; // offsetof(F2fsCheckpoint, sit_nat_version_bitmap)
        size_t natBitmapOffset = 0;

        if (cp_.ckpt_flags & CP_LARGE_NAT_BITMAP_FLAG) {
            // Large NAT bitmap: 4-byte checksum precedes NAT bitmap at 0xC0
            natBitmapOffset = bitmapStartOffset + sizeof(uint32_t);
        } else if (sb_.cp_payload > 0) {
            // Payload blocks hold SIT bitmap; NAT bitmap starts immediately at 0xC0
            natBitmapOffset = bitmapStartOffset;
        } else {
            // Classic inline layout: SIT bitmap followed by NAT bitmap
            if (cp_.sit_ver_bitmap_bytesize > fullCpData.size()) return;
            natBitmapOffset = bitmapStartOffset + cp_.sit_ver_bitmap_bytesize;
        }

        if (natBitmapOffset <= fullCpData.size() && natBytes <= fullCpData.size() - natBitmapOffset) {
            natBitmap_.assign(
                fullCpData.begin() + static_cast<ptrdiff_t>(natBitmapOffset),
                fullCpData.begin() + static_cast<ptrdiff_t>(natBitmapOffset + natBytes)
            );
        }
    }

    void ParseNatJournalRegion(const uint8_t* region, size_t regionSize) {
        if (regionSize < sizeof(uint16_t)) return;
        uint16_t nNats = 0;
        std::memcpy(&nNats, region, sizeof(nNats));
        if (nNats == 0 || nNats > NAT_JOURNAL_ENTRIES) return;

        const uint8_t* pEntries = region + sizeof(uint16_t);
        for (uint16_t j = 0; j < nNats; ++j) {
            size_t entryEnd = sizeof(uint16_t) + static_cast<size_t>(j + 1) * NAT_JOURNAL_ENTRY_SIZE;
            if (entryEnd > regionSize) break;
            uint32_t nid = 0;
            F2fsNatEntry ne{};
            std::memcpy(&nid, pEntries + static_cast<size_t>(j) * NAT_JOURNAL_ENTRY_SIZE, sizeof(nid));
            std::memcpy(&ne, pEntries + static_cast<size_t>(j) * NAT_JOURNAL_ENTRY_SIZE + sizeof(nid), sizeof(ne));
            if (nid != 0 && (ne.block_addr == NULL_ADDR || IsValidBlockAddr(ne.block_addr))) {
                natJournalCache_[nid] = ne.block_addr;
            }
        }
    }

    void LoadNatJournalLocked() {
        natJournalCache_.clear();
        if (blockSize_ != F2FS_BLKSIZE) return;

        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        if (cp_.cp_pack_total_block_count < 2 || cp_.cp_pack_total_block_count > blksPerSeg) return;

        uint32_t startSum = cp_.cp_pack_start_sum;
        uint32_t endSum = cp_.cp_pack_total_block_count - 1U;
        if (startSum == 0 || startSum >= endSum) return;

        std::vector<uint8_t> blockBuf(blockSize_, 0);
        uint32_t firstSumBlk = activeCpBlkAddr_ + startSum;
        if (!ReadBlockLocked(firstSumBlk, blockBuf.data())) return;

        if (cp_.ckpt_flags & CP_COMPACT_SUM_FLAG) {
            // Compact summary block: NAT journal resides right at offset 0 (SUM_JOURNAL_SIZE = 507 bytes)
            ParseNatJournalRegion(blockBuf.data(), SUM_JOURNAL_SIZE);
        } else {
            // Normal summary block (CURSEG_HOT_DATA at startSum): journal at offset 3584, footer at 4091
            constexpr size_t journalOffset = 3584;
            constexpr size_t footerOffset  = F2FS_BLKSIZE - 5;
            uint8_t entryType = blockBuf[footerOffset];
            if (entryType == SUM_TYPE_DATA) {
                ParseNatJournalRegion(blockBuf.data() + journalOffset, footerOffset - journalOffset);
            }
        }
    }

    bool ResolveNodeBlockLocked(uint32_t nid, uint32_t& outBlkAddr) {
        outBlkAddr = 0;
        if (!isOpen_ || nid == 0) return false;

        // 1. Check NAT Journal cache first (handles both updated and invalidated entries)
        auto it = natJournalCache_.find(nid);
        if (it != natJournalCache_.end()) {
            if (!IsValidBlockAddr(it->second)) return false;
            outBlkAddr = it->second;
            return true;
        }

        // 2. Enforce NAT table bounds for nid
        constexpr uint32_t NAT_ENTRY_PER_BLOCK = 455;
        uint32_t blockOff = nid / NAT_ENTRY_PER_BLOCK;
        uint32_t entryIndex = nid % NAT_ENTRY_PER_BLOCK;

        uint32_t logBlocksPerSeg = sb_.log_blocks_per_seg;
        if (logBlocksPerSeg == 0 || logBlocksPerSeg >= 30) return false;
        uint32_t blocksPerSeg = 1U << logBlocksPerSeg;

        uint64_t natAreaBlocks = static_cast<uint64_t>(sb_.segment_count_nat) * blocksPerSeg;
        uint64_t maxLogicalNatBlocks = static_cast<uint64_t>(sb_.segment_count_nat / 2U) * blocksPerSeg;
        if (maxLogicalNatBlocks == 0 || blockOff >= maxLogicalNatBlocks) {
            return false;
        }

        uint32_t natBlk = CalculateNatBlockAddr(nid);
        if (natBlk < sb_.nat_blkaddr ||
            static_cast<uint64_t>(natBlk) >= static_cast<uint64_t>(sb_.nat_blkaddr) + natAreaBlocks ||
            !IsValidBlockAddr(natBlk)) {
            return false;
        }

        uint64_t natOffset = static_cast<uint64_t>(natBlk) * blockSize_ + (static_cast<uint64_t>(entryIndex) * sizeof(F2fsNatEntry));
        F2fsNatEntry natEntry{};
        if (ReadBytesLocked(natOffset, sizeof(F2fsNatEntry), &natEntry) && IsValidBlockAddr(natEntry.block_addr)) {
            outBlkAddr = natEntry.block_addr;
            return true;
        }

        // 3. Fallback for root inode if not explicitly in NAT
        if (nid == rootIno_ && IsValidBlockAddr(sb_.main_blkaddr)) {
            outBlkAddr = sb_.main_blkaddr;
            return true;
        }

        return false;
    }

    bool ReadNodeLocked(uint32_t nid, F2fsNode& outNode) {
        std::memset(&outNode, 0, sizeof(outNode));
        uint32_t blkAddr = 0;
        if (!ResolveNodeBlockLocked(nid, blkAddr)) {
            return false;
        }
        return ReadBlockLocked(blkAddr, &outNode);
    }

    bool ReadInodeLocked(uint32_t ino, F2fsInode& outInode) {
        F2fsNode node{};
        if (!ReadNodeLocked(ino, node)) {
            return false;
        }
        outInode = node.inode;
        return true;
    }

    bool ResolveDataBlockLocked(const F2fsInode& inode, uint32_t logicalBlock, uint32_t& outPhysicalBlock) {
        outPhysicalBlock = 0;
        F2fsInodeLayout layout{};
        if (!ComputeInodeLayout(inode, sb_.feature, layout)) {
            return false;
        }

        // Level 0: Direct blocks inside inode (honoring extra_isize and inline_xattr)
        if (logicalBlock < layout.addrPerInode) {
            outPhysicalBlock = inode.i_addr[layout.extraSlots + logicalBlock];
            return true;
        }

        uint32_t b = logicalBlock - layout.addrPerInode;

        // Level 1: Direct node 1 (inode.i_nid[0])
        if (b < ADDRS_PER_BLOCK) {
            uint32_t nid = inode.i_nid[0];
            if (nid == 0) return true;
            F2fsNode node{};
            if (!ReadNodeLocked(nid, node)) return false;
            outPhysicalBlock = node.dn.addr[b];
            return true;
        }
        b -= ADDRS_PER_BLOCK;

        // Level 1: Direct node 2 (inode.i_nid[1])
        if (b < ADDRS_PER_BLOCK) {
            uint32_t nid = inode.i_nid[1];
            if (nid == 0) return true;
            F2fsNode node{};
            if (!ReadNodeLocked(nid, node)) return false;
            outPhysicalBlock = node.dn.addr[b];
            return true;
        }
        b -= ADDRS_PER_BLOCK;

        // Level 2: Indirect node 1 (inode.i_nid[2])
        constexpr uint64_t indirectBlks = static_cast<uint64_t>(ADDRS_PER_BLOCK) * NIDS_PER_BLOCK;
        if (static_cast<uint64_t>(b) < indirectBlks) {
            uint32_t indNid = inode.i_nid[2];
            if (indNid == 0) return true;
            F2fsNode indNode{};
            if (!ReadNodeLocked(indNid, indNode)) return false;

            uint32_t dnodeIdx = b / ADDRS_PER_BLOCK;
            uint32_t ofsInDnode = b % ADDRS_PER_BLOCK;
            uint32_t dirNid = indNode.in.nid[dnodeIdx];
            if (dirNid == 0) return true;

            F2fsNode dirNode{};
            if (!ReadNodeLocked(dirNid, dirNode)) return false;
            outPhysicalBlock = dirNode.dn.addr[ofsInDnode];
            return true;
        }
        b -= static_cast<uint32_t>(indirectBlks);

        // Level 2: Indirect node 2 (inode.i_nid[3])
        if (static_cast<uint64_t>(b) < indirectBlks) {
            uint32_t indNid = inode.i_nid[3];
            if (indNid == 0) return true;
            F2fsNode indNode{};
            if (!ReadNodeLocked(indNid, indNode)) return false;

            uint32_t dnodeIdx = b / ADDRS_PER_BLOCK;
            uint32_t ofsInDnode = b % ADDRS_PER_BLOCK;
            uint32_t dirNid = indNode.in.nid[dnodeIdx];
            if (dirNid == 0) return true;

            F2fsNode dirNode{};
            if (!ReadNodeLocked(dirNid, dirNode)) return false;
            outPhysicalBlock = dirNode.dn.addr[ofsInDnode];
            return true;
        }
        b -= static_cast<uint32_t>(indirectBlks);

        // Level 3: Double indirect node (inode.i_nid[4])
        constexpr uint64_t dindirectBlks = indirectBlks * NIDS_PER_BLOCK;
        if (static_cast<uint64_t>(b) < dindirectBlks) {
            uint32_t dindNid = inode.i_nid[4];
            if (dindNid == 0) return true;
            F2fsNode dindNode{};
            if (!ReadNodeLocked(dindNid, dindNode)) return false;

            uint32_t indIdx = static_cast<uint32_t>(b / indirectBlks);
            uint32_t rem = static_cast<uint32_t>(b % indirectBlks);
            uint32_t indNid = dindNode.in.nid[indIdx];
            if (indNid == 0) return true;

            F2fsNode indNode{};
            if (!ReadNodeLocked(indNid, indNode)) return false;

            uint32_t dnodeIdx = rem / ADDRS_PER_BLOCK;
            uint32_t ofsInDnode = rem % ADDRS_PER_BLOCK;
            uint32_t dirNid = indNode.in.nid[dnodeIdx];
            if (dirNid == 0) return true;

            F2fsNode dirNode{};
            if (!ReadNodeLocked(dirNid, dirNode)) return false;
            outPhysicalBlock = dirNode.dn.addr[ofsInDnode];
            return true;
        }

        return false;
    }

    static void ParseDentrySlots(const uint8_t* bitmap, size_t bitmapSize,
                                 const F2fsDirEntry* dentries,
                                 const uint8_t (*filenames)[F2FS_SLOT_LEN],
                                 uint32_t nrDentry,
                                 std::vector<F2fsDirEntryInfo>& outEntries) {
        for (uint32_t i = 0; i < nrDentry; ++i) {
            uint32_t byteIdx = i / 8U;
            uint8_t bitMask = static_cast<uint8_t>(1U << (i % 8U));
            if (byteIdx < bitmapSize && (bitmap[byteIdx] & bitMask)) {
                const auto& de = dentries[i];
                uint16_t nameLen = de.name_len;
                if (nameLen > 0 && nameLen <= F2FS_NAME_LEN && de.ino != 0) {
                    std::string name;
                    name.reserve(nameLen);
                    uint32_t slotsNeeded = (nameLen + F2FS_SLOT_LEN - 1U) / F2FS_SLOT_LEN;
                    for (uint32_t s = 0; s < slotsNeeded && (i + s) < nrDentry; ++s) {
                        size_t copyBytes = std::min<size_t>(F2FS_SLOT_LEN, static_cast<size_t>(nameLen) - name.size());
                        name.append(reinterpret_cast<const char*>(filenames[i + s]), copyBytes);
                    }
                    if (name != "." && name != "..") {
                        outEntries.push_back({de.ino, std::move(name), de.file_type});
                    }
                    if (slotsNeeded > 1) {
                        i += slotsNeeded - 1U;
                    }
                }
            }
        }
    }

    bool ReadDirectoryLocked(uint32_t dirIno, std::vector<F2fsDirEntryInfo>& outEntries) {
        outEntries.clear();
        F2fsNode node{};
        if (!ReadNodeLocked(dirIno, node)) {
            return false;
        }

        if ((node.inode.i_mode & F2FS_S_IFMT) != F2FS_S_IFDIR) {
            return false;
        }

        outEntries.push_back({dirIno, ".", F2FS_FT_DIR});
        uint32_t pino = (node.inode.i_pino != 0) ? node.inode.i_pino : dirIno;
        outEntries.push_back({pino, "..", F2FS_FT_DIR});

        // 1. Inline dentries (F2FS_INLINE_DENTRY): dynamically skips DEF_INLINE_RESERVED_SIZE + extra_isize
        if (node.inode.i_inline & F2FS_INLINE_DENTRY) {
            F2fsInodeLayout layout{};
            if (!ComputeInodeLayout(node.inode, sb_.feature, layout) || layout.nrInlineDentry == 0) {
                return false;
            }
            const uint8_t* base = reinterpret_cast<const uint8_t*>(node.inode.i_addr) + layout.inlineOffsetBytes;
            const uint8_t* bitmap = base;
            const auto* dentries = reinterpret_cast<const F2fsDirEntry*>(
                base + layout.inlineBitmapBytes + layout.inlineReservedBytes);
            const auto* filenames = reinterpret_cast<const uint8_t(*)[F2FS_SLOT_LEN]>(
                base + layout.inlineBitmapBytes + layout.inlineReservedBytes +
                static_cast<size_t>(layout.nrInlineDentry) * sizeof(F2fsDirEntry));

            ParseDentrySlots(bitmap, layout.inlineBitmapBytes, dentries, filenames, layout.nrInlineDentry, outEntries);
            return true;
        }

        // 2. Regular directory blocks (via ResolveDataBlock)
        uint64_t totalDirBlocks64 = (node.inode.i_size + blockSize_ - 1ULL) / blockSize_;
        if (totalDirBlocks64 == 0) totalDirBlocks64 = 1;
        uint32_t totalDirBlocks = static_cast<uint32_t>(std::min<uint64_t>(totalDirBlocks64, 2048ULL));

        for (uint32_t b = 0; b < totalDirBlocks; ++b) {
            uint32_t blkAddr = 0;
            if (!ResolveDataBlockLocked(node.inode, b, blkAddr) || !IsValidBlockAddr(blkAddr)) {
                continue;
            }

            F2fsDentryBlock dblk{};
            if (!ReadBlockLocked(blkAddr, &dblk)) continue;

            ParseDentrySlots(dblk.dentry_bitmap, SIZE_OF_DENTRY_BITMAP,
                             dblk.dentry, dblk.filename, NR_DENTRY_IN_BLOCK, outEntries);
        }

        return true;
    }

    bool ReadFileDataLocked(const F2fsInode& inode, uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        outData.clear();
        if (!isOpen_) return false;

        uint64_t fileSize = inode.i_size;
        if (fileOffset >= fileSize) return true;

        size_t bytesToRead = static_cast<size_t>(std::min<uint64_t>(static_cast<uint64_t>(size), fileSize - fileOffset));
        outData.resize(bytesToRead);
        if (bytesToRead == 0) return true;

        if (inode.i_inline & F2FS_INLINE_DATA) {
            F2fsInodeLayout layout{};
            if (!ComputeInodeLayout(inode, sb_.feature, layout)) {
                return false;
            }
            const uint8_t* pInline = reinterpret_cast<const uint8_t*>(inode.i_addr) + layout.inlineOffsetBytes;
            if (fileOffset < layout.maxInlineBytes) {
                size_t avail = std::min<size_t>(bytesToRead, layout.maxInlineBytes - static_cast<size_t>(fileOffset));
                std::memcpy(outData.data(), pInline + fileOffset, avail);
                if (avail < bytesToRead) {
                    std::memset(outData.data() + avail, 0, bytesToRead - avail);
                }
            } else {
                std::memset(outData.data(), 0, bytesToRead);
            }
            return true;
        }

        size_t bytesDone = 0;
        uint64_t curOffset = fileOffset;

        while (bytesDone < bytesToRead) {
            uint64_t logicalBlock64 = curOffset / blockSize_;
            if (logicalBlock64 > (std::numeric_limits<uint32_t>::max)()) {
                return false;
            }
            uint32_t logicalBlock = static_cast<uint32_t>(logicalBlock64);
            uint32_t blockOffset = static_cast<uint32_t>(curOffset % blockSize_);
            uint32_t chunk = static_cast<uint32_t>(
                std::min<uint64_t>(blockSize_ - blockOffset, bytesToRead - bytesDone));

            uint32_t physicalBlock = 0;
            if (!ResolveDataBlockLocked(inode, logicalBlock, physicalBlock)) {
                return false;
            }

            if (physicalBlock == NULL_ADDR || physicalBlock == NEW_ADDR) {
                std::memset(outData.data() + bytesDone, 0, chunk);
            } else if (physicalBlock == COMPRESS_ADDR || static_cast<uint64_t>(physicalBlock) >= totalBlocks_) {
                // Guard against COMPRESS_ADDR (0xFFFFFFFE -> ~16 TiB seek) and out-of-bounds addresses
                return false;
            } else {
                uint64_t diskOffset = (static_cast<uint64_t>(physicalBlock) * blockSize_) + blockOffset;
                if (!ReadBytesLocked(diskOffset, chunk, outData.data() + bytesDone)) {
                    return false;
                }
            }

            bytesDone += chunk;
            curOffset += chunk;
        }

        return true;
    }

    bool ResolvePathLocked(const std::string& path, uint32_t& outIno) {
        if (!isOpen_) return false;
        if (path.empty() || path == "/" || path == "\\") {
            outIno = rootIno_;
            return true;
        }

        std::vector<std::string> parts;
        std::string cur;
        for (char c : path) {
            if (c == '/' || c == '\\') {
                if (!cur.empty()) { parts.push_back(cur); cur.clear(); }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) parts.push_back(cur);

        uint32_t currentIno = rootIno_;
        for (const auto& part : parts) {
            std::vector<F2fsDirEntryInfo> entries;
            if (!ReadDirectoryLocked(currentIno, entries)) return false;

            bool found = false;
            for (const auto& e : entries) {
                if (e.name == part) {
                    currentIno = e.inodeNumber;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }

        outIno = currentIno;
        return true;
    }

    bool CheckAndScrubLocked(F2fsScrubReport& report) {
        report = F2fsScrubReport{};
        if (!isOpen_) return false;

        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        report.totalBlocks = totalBlocks_;
        report.validBlocks = cp_.valid_block_count;
        report.freeBlocks = static_cast<uint64_t>(cp_.free_segment_count) * blksPerSeg;
        report.totalSegments = sb_.segment_count;
        report.validNodes = cp_.valid_node_count;
        report.validInodes = cp_.valid_inode_count;
        report.volumeLabel = label_;

        // 1. Verify Superblock Magic & CRC
        if (!ValidateSuperBlockStruct(sb_)) {
            report.errorsDetected++;
            report.isClean = false;
            return false;
        }

        // 2. Verify Superblock Geometry Checks
        if (sb_.log_blocksize != 12 || sb_.log_sectorsize != 9) {
            report.errorsDetected++;
        }

        // 3. Verify segment count sum consistency
        uint64_t sumSegs = static_cast<uint64_t>(sb_.segment_count_ckpt) +
                           sb_.segment_count_sit + sb_.segment_count_nat +
                           sb_.segment_count_ssa + sb_.segment_count_main;
        if (sb_.segment_count != sumSegs) {
            report.errorsDetected++;
        }

        // 4. Inspect Checkpoint Block
        if (cp_.user_block_count == 0 || cp_.valid_block_count > totalBlocks_) {
            report.errorsDetected++;
        }

        // 5. Verify Root Inode
        F2fsNode rootNode{};
        if (!ReadNodeLocked(rootIno_, rootNode)) {
            report.errorsDetected++;
            report.isClean = false;
        } else {
            if ((rootNode.inode.i_mode & F2FS_S_IFMT) != F2FS_S_IFDIR) {
                report.errorsDetected++;
            }
        }

        // 6. Directory Traversal & Bit-rot Scan
        std::vector<F2fsDirEntryInfo> rootEntries;
        if (ReadDirectoryLocked(rootIno_, rootEntries)) {
            report.scannedInodes += rootEntries.size();
            for (const auto& e : rootEntries) {
                if (e.name == "." || e.name == "..") continue;
                F2fsNode childNode{};
                if (!ReadNodeLocked(e.inodeNumber, childNode)) {
                    report.errorsDetected++;
                } else {
                    report.scannedBlocks += childNode.inode.i_blocks;
                }
            }
        }

        report.isClean = (report.errorsDetected == 0);
        return true;
    }

    std::string path_;
    bool readOnly_{true};
    bool isOpen_{false};
    bool isRawDevice_{false};
    uint32_t ioSectorSize_{512};
    uint32_t blockSize_{4096};
    uint64_t totalBlocks_{0};
    uint64_t totalBytes_{0};
    uint32_t rootIno_{F2FS_ROOT_INO};
    std::string label_;
    F2fsSuperBlock sb_{};
    F2fsCheckpoint cp_{};
    uint32_t activeCpBlkAddr_{512};
    std::vector<uint8_t> natBitmap_;
    std::unordered_map<uint32_t, uint32_t> natJournalCache_;
    mutable std::mutex ioMutex_;

#ifdef _WIN32
    HANDLE hFile_{INVALID_HANDLE_VALUE};
#else
    std::fstream fileStream_;
#endif
};

} // namespace titanf2fs
