#pragma once

#include "titanf2fs/f2fs_types.hpp"
#include "titanf2fs/crc32c.hpp"

#include <string>
#include <vector>
#include <fstream>
#include <memory>
#include <cmath>
#include <iostream>
#include <algorithm>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace titanf2fs {

class F2fsEngine {
public:
    F2fsEngine() = default;
    ~F2fsEngine() { Close(); }

    F2fsEngine(const F2fsEngine&) = delete;
    F2fsEngine& operator=(const F2fsEngine&) = delete;

    bool Open(const std::string& path, bool readOnly = true) {
        Close();
        path_ = path;
        readOnly_ = readOnly;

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
        if (GetFileSizeEx(hFile_, &liSize)) {
            totalBytes_ = static_cast<uint64_t>(liSize.QuadPart);
        }
#else
        auto mode = std::ios::binary | std::ios::in;
        if (!readOnly) mode |= std::ios::out;
        fileStream_.open(path, mode);
        if (!fileStream_.is_open()) return false;

        fileStream_.seekg(0, std::ios::end);
        totalBytes_ = static_cast<uint64_t>(fileStream_.tellg());
        fileStream_.seekg(0, std::ios::beg);
#endif

        return LoadSuperBlock();
    }

    void Close() {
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
    }

    [[nodiscard]] bool IsOpen() const noexcept { return isOpen_; }
    [[nodiscard]] uint32_t BlockSize() const noexcept { return blockSize_; }
    [[nodiscard]] uint64_t TotalBlocks() const noexcept { return totalBlocks_; }
    [[nodiscard]] uint64_t TotalBytes() const noexcept { return totalBytes_; }
    [[nodiscard]] const std::string& VolumeLabel() const noexcept { return label_; }
    [[nodiscard]] const F2fsSuperBlock& SuperBlock() const noexcept { return sb_; }
    [[nodiscard]] const F2fsCheckpoint& Checkpoint() const noexcept { return cp_; }
    [[nodiscard]] uint32_t RootInode() const noexcept { return rootIno_; }

    bool ReadBytes(uint64_t offset, size_t size, void* outBuf) {
        if (!outBuf || size == 0) return true;

#ifdef _WIN32
        LARGE_INTEGER li;
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(hFile_, li, nullptr, FILE_BEGIN)) {
            return false;
        }

        DWORD bytesRead = 0;
        if (!ReadFile(hFile_, outBuf, static_cast<DWORD>(size), &bytesRead, nullptr) || bytesRead != size) {
            return false;
        }
        return true;
#else
        fileStream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        fileStream_.read(reinterpret_cast<char*>(outBuf), size);
        return fileStream_.gcount() == static_cast<std::streamsize>(size);
#endif
    }

    bool WriteBytes(uint64_t offset, size_t size, const void* inBuf) {
        if (readOnly_ || !inBuf || size == 0) return false;

#ifdef _WIN32
        LARGE_INTEGER li;
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(hFile_, li, nullptr, FILE_BEGIN)) {
            return false;
        }

        DWORD written = 0;
        if (!WriteFile(hFile_, inBuf, static_cast<DWORD>(size), &written, nullptr) || written != size) {
            return false;
        }
        return true;
#else
        fileStream_.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
        fileStream_.write(reinterpret_cast<const char*>(inBuf), size);
        return fileStream_.good();
#endif
    }

    bool ReadBlock(uint32_t blkAddr, void* outBuf) {
        uint64_t byteOffset = static_cast<uint64_t>(blkAddr) * blockSize_;
        return ReadBytes(byteOffset, blockSize_, outBuf);
    }

    uint32_t CalculateNatBlockAddr(uint32_t nid) const {
        constexpr uint32_t NAT_ENTRY_PER_BLOCK = 455;
        uint32_t blockOff = nid / NAT_ENTRY_PER_BLOCK;
        uint32_t logBlocksPerSeg = sb_.log_blocks_per_seg;
        if (logBlocksPerSeg == 0) logBlocksPerSeg = 9; // 512 blocks per segment
        uint32_t blocksPerSeg = 1U << logBlocksPerSeg;

        uint32_t segOff = blockOff >> logBlocksPerSeg;
        uint32_t blkAddr = sb_.nat_blkaddr +
                           (segOff << (logBlocksPerSeg + 1)) +
                           (blockOff & (blocksPerSeg - 1));

        // Test NAT version bitmap
        if (!natBitmap_.empty()) {
            size_t byteIdx = blockOff / 8;
            uint8_t bitMask = 1 << (blockOff % 8);
            if (byteIdx < natBitmap_.size() && (natBitmap_[byteIdx] & bitMask)) {
                blkAddr += blocksPerSeg;
            }
        }

        return blkAddr;
    }

    bool ResolveNodeBlock(uint32_t nid, uint32_t& outBlkAddr) {
        if (nid == 0) return false;

        // 1. Check NAT Journal cache first
        auto it = natJournalCache_.find(nid);
        if (it != natJournalCache_.end()) {
            outBlkAddr = it->second;
            return outBlkAddr != 0;
        }

        // 2. Resolve via NAT Table with version bitmap
        uint32_t natBlk = CalculateNatBlockAddr(nid);
        constexpr uint32_t NAT_ENTRY_PER_BLOCK = 455;
        uint32_t entryIndex = nid % NAT_ENTRY_PER_BLOCK;

        uint64_t natOffset = static_cast<uint64_t>(natBlk) * blockSize_ + (entryIndex * sizeof(F2fsNatEntry));
        F2fsNatEntry natEntry{};
        if (ReadBytes(natOffset, sizeof(F2fsNatEntry), &natEntry) && natEntry.block_addr != 0) {
            outBlkAddr = natEntry.block_addr;
            return true;
        }

        // 3. Fallback for root inode if not explicitly in NAT
        if (nid == rootIno_) {
            outBlkAddr = sb_.main_blkaddr;
            return true;
        }

        return false;
    }

    bool ReadNode(uint32_t nid, F2fsNode& outNode) {
        uint32_t blkAddr = 0;
        if (!ResolveNodeBlock(nid, blkAddr)) {
            return false;
        }
        return ReadBlock(blkAddr, &outNode);
    }

    bool ReadInode(uint32_t ino, F2fsInode& outInode) {
        F2fsNode node{};
        if (!ReadNode(ino, node)) {
            return false;
        }
        outInode = node.inode;
        return true;
    }

    bool ResolveDataBlock(const F2fsInode& inode, uint32_t logicalBlock, uint32_t& outPhysicalBlock) {
        outPhysicalBlock = 0;

        // Level 0: Direct blocks inside inode (0 .. 922)
        if (logicalBlock < DEF_ADDRS_PER_INODE) {
            outPhysicalBlock = inode.i_addr[logicalBlock];
            return true;
        }

        uint32_t b = logicalBlock - DEF_ADDRS_PER_INODE;

        // Level 1: Direct node 1 (inode.i_nid[0]) - blocks 923 .. 1940
        if (b < ADDRS_PER_BLOCK) {
            uint32_t nid = inode.i_nid[0];
            if (nid == 0) return true; // Sparse hole
            F2fsNode node{};
            if (!ReadNode(nid, node)) return false;
            outPhysicalBlock = node.dn.addr[b];
            return true;
        }
        b -= ADDRS_PER_BLOCK;

        // Level 1: Direct node 2 (inode.i_nid[1]) - blocks 1941 .. 2958
        if (b < ADDRS_PER_BLOCK) {
            uint32_t nid = inode.i_nid[1];
            if (nid == 0) return true;
            F2fsNode node{};
            if (!ReadNode(nid, node)) return false;
            outPhysicalBlock = node.dn.addr[b];
            return true;
        }
        b -= ADDRS_PER_BLOCK;

        // Level 2: Indirect node 1 (inode.i_nid[2]) - 1018 * 1018 = 1,036,324 blocks (~4.04 GB)
        constexpr uint64_t indirectBlks = static_cast<uint64_t>(ADDRS_PER_BLOCK) * NIDS_PER_BLOCK;
        if (static_cast<uint64_t>(b) < indirectBlks) {
            uint32_t indNid = inode.i_nid[2];
            if (indNid == 0) return true;
            F2fsNode indNode{};
            if (!ReadNode(indNid, indNode)) return false;

            uint32_t dnodeIdx = b / ADDRS_PER_BLOCK;
            uint32_t ofsInDnode = b % ADDRS_PER_BLOCK;
            uint32_t dirNid = indNode.in.nid[dnodeIdx];
            if (dirNid == 0) return true;

            F2fsNode dirNode{};
            if (!ReadNode(dirNid, dirNode)) return false;
            outPhysicalBlock = dirNode.dn.addr[ofsInDnode];
            return true;
        }
        b -= static_cast<uint32_t>(indirectBlks);

        // Level 2: Indirect node 2 (inode.i_nid[3]) - another ~4.04 GB
        if (static_cast<uint64_t>(b) < indirectBlks) {
            uint32_t indNid = inode.i_nid[3];
            if (indNid == 0) return true;
            F2fsNode indNode{};
            if (!ReadNode(indNid, indNode)) return false;

            uint32_t dnodeIdx = b / ADDRS_PER_BLOCK;
            uint32_t ofsInDnode = b % ADDRS_PER_BLOCK;
            uint32_t dirNid = indNode.in.nid[dnodeIdx];
            if (dirNid == 0) return true;

            F2fsNode dirNode{};
            if (!ReadNode(dirNid, dirNode)) return false;
            outPhysicalBlock = dirNode.dn.addr[ofsInDnode];
            return true;
        }
        b -= static_cast<uint32_t>(indirectBlks);

        // Level 3: Double indirect node (inode.i_nid[4]) - up to ~4.12 TB
        constexpr uint64_t dindirectBlks = indirectBlks * NIDS_PER_BLOCK;
        if (static_cast<uint64_t>(b) < dindirectBlks) {
            uint32_t dindNid = inode.i_nid[4];
            if (dindNid == 0) return true;
            F2fsNode dindNode{};
            if (!ReadNode(dindNid, dindNode)) return false;

            uint32_t indIdx = static_cast<uint32_t>(b / indirectBlks);
            uint32_t rem = static_cast<uint32_t>(b % indirectBlks);
            uint32_t indNid = dindNode.in.nid[indIdx];
            if (indNid == 0) return true;

            F2fsNode indNode{};
            if (!ReadNode(indNid, indNode)) return false;

            uint32_t dnodeIdx = rem / ADDRS_PER_BLOCK;
            uint32_t ofsInDnode = rem % ADDRS_PER_BLOCK;
            uint32_t dirNid = indNode.in.nid[dnodeIdx];
            if (dirNid == 0) return true;

            F2fsNode dirNode{};
            if (!ReadNode(dirNid, dirNode)) return false;
            outPhysicalBlock = dirNode.dn.addr[ofsInDnode];
            return true;
        }

        return false;
    }

    bool ReadDirectory(uint32_t dirIno, std::vector<F2fsDirEntryInfo>& outEntries) {
        outEntries.clear();
        F2fsNode node{};
        if (!ReadNode(dirIno, node)) {
            return false;
        }

        if ((node.inode.i_mode & F2FS_S_IFMT) != F2FS_S_IFDIR) {
            return false;
        }

        outEntries.push_back({dirIno, ".", F2FS_FT_DIR});
        uint32_t pino = node.inode.i_pino != 0 ? node.inode.i_pino : dirIno;
        outEntries.push_back({pino, "..", F2FS_FT_DIR});

        // 1. Inline dentries (F2FS_INLINE_DENTRY): mkfs.f2fs and Linux kernel default for small directories
        if (node.inode.i_inline & F2FS_INLINE_DENTRY) {
            const auto* inlineDentry = reinterpret_cast<const F2fsInlineDentry*>(node.inode.i_addr);
            for (uint32_t i = 0; i < NR_INLINE_DENTRY; ++i) {
                uint32_t byteIdx = i / 8;
                uint8_t bitMask = 1 << (i % 8);
                if (byteIdx < SIZE_OF_INLINE_BITMAP && (inlineDentry->dentry_bitmap[byteIdx] & bitMask)) {
                    const auto& de = inlineDentry->dentry[i];
                    uint16_t nameLen = de.name_len;
                    if (nameLen > 0 && nameLen <= F2FS_NAME_LEN && de.ino != 0) {
                        std::string name;
                        uint32_t slotsNeeded = (nameLen + F2FS_SLOT_LEN - 1) / F2FS_SLOT_LEN;
                        for (uint32_t s = 0; s < slotsNeeded && (i + s) < NR_INLINE_DENTRY; ++s) {
                            size_t copyBytes = std::min(size_t(F2FS_SLOT_LEN), size_t(nameLen - name.size()));
                            name.append(reinterpret_cast<const char*>(inlineDentry->filename[i + s]), copyBytes);
                        }
                        if (name != "." && name != "..") {
                            outEntries.push_back({de.ino, std::move(name), de.file_type});
                        }
                        if (slotsNeeded > 1) {
                            i += slotsNeeded - 1;
                        }
                    }
                }
            }
            return true;
        }

        // 2. Regular directory blocks (via ResolveDataBlock)
        uint32_t totalDirBlocks = static_cast<uint32_t>((node.inode.i_size + blockSize_ - 1) / blockSize_);
        if (totalDirBlocks == 0) totalDirBlocks = 10;
        totalDirBlocks = std::min(totalDirBlocks, 2048U);

        for (uint32_t b = 0; b < totalDirBlocks; ++b) {
            uint32_t blkAddr = 0;
            if (!ResolveDataBlock(node.inode, b, blkAddr) || blkAddr == 0 || blkAddr == 0xFFFFFFFFU) {
                continue;
            }

            F2fsDentryBlock dblk{};
            if (!ReadBlock(blkAddr, &dblk)) continue;

            for (uint32_t i = 0; i < NR_DENTRY_IN_BLOCK; ++i) {
                uint32_t byteIdx = i / 8;
                uint8_t bitMask = 1 << (i % 8);
                if (byteIdx < SIZE_OF_DENTRY_BITMAP && (dblk.dentry_bitmap[byteIdx] & bitMask)) {
                    const auto& de = dblk.dentry[i];
                    uint16_t nameLen = de.name_len;
                    if (nameLen > 0 && nameLen <= F2FS_NAME_LEN && de.ino != 0) {
                        std::string name;
                        uint32_t slotsNeeded = (nameLen + F2FS_SLOT_LEN - 1) / F2FS_SLOT_LEN;
                        for (uint32_t s = 0; s < slotsNeeded && (i + s) < NR_DENTRY_IN_BLOCK; ++s) {
                            size_t copyBytes = std::min(size_t(F2FS_SLOT_LEN), size_t(nameLen - name.size()));
                            name.append(reinterpret_cast<const char*>(dblk.filename[i + s]), copyBytes);
                        }
                        if (name != "." && name != "..") {
                            outEntries.push_back({de.ino, std::move(name), de.file_type});
                        }
                        if (slotsNeeded > 1) {
                            i += slotsNeeded - 1;
                        }
                    }
                }
            }
        }

        return true;
    }

    bool ReadFileData(const F2fsInode& inode, uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        outData.clear();
        uint64_t fileSize = inode.i_size;
        if (fileOffset >= fileSize) return true;

        size_t bytesToRead = std::min(static_cast<uint64_t>(size), fileSize - fileOffset);
        outData.resize(bytesToRead);

        if (inode.i_inline & F2FS_INLINE_DATA) {
            constexpr size_t maxInline = DEF_ADDRS_PER_INODE * sizeof(uint32_t);
            const uint8_t* pInline = reinterpret_cast<const uint8_t*>(inode.i_addr);
            if (fileOffset < maxInline) {
                size_t avail = std::min(bytesToRead, maxInline - static_cast<size_t>(fileOffset));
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
            uint32_t logicalBlock = static_cast<uint32_t>(curOffset / blockSize_);
            uint32_t blockOffset = static_cast<uint32_t>(curOffset % blockSize_);
            uint32_t chunk = std::min(blockSize_ - blockOffset, static_cast<uint32_t>(bytesToRead - bytesDone));

            uint32_t physicalBlock = 0;
            if (ResolveDataBlock(inode, logicalBlock, physicalBlock) && physicalBlock != 0 && physicalBlock != 0xFFFFFFFFU) {
                uint64_t diskOffset = (static_cast<uint64_t>(physicalBlock) * blockSize_) + blockOffset;
                if (!ReadBytes(diskOffset, chunk, outData.data() + bytesDone)) {
                    return false;
                }
            } else {
                std::memset(outData.data() + bytesDone, 0, chunk);
            }

            bytesDone += chunk;
            curOffset += chunk;
        }

        return true;
    }

    bool ResolvePath(const std::string& path, uint32_t& outIno) {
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
            if (!ReadDirectory(currentIno, entries)) return false;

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

    bool CheckAndScrub(F2fsScrubReport& report) {
        report = F2fsScrubReport{};
        if (!isOpen_) return false;

        report.totalBlocks = totalBlocks_;
        report.validBlocks = cp_.valid_block_count;
        report.freeBlocks = static_cast<uint64_t>(cp_.free_segment_count) * F2FS_BLOCKS_PER_SEGMENT;
        report.totalSegments = sb_.segment_count;
        report.validNodes = cp_.valid_node_count;
        report.validInodes = cp_.valid_inode_count;
        report.volumeLabel = label_;

        // 1. Verify Superblock Magic
        if (sb_.magic != F2FS_SUPER_MAGIC) {
            report.errorsDetected++;
            report.isClean = false;
            return false;
        }

        // 2. Verify Superblock Geometry Checks
        if (sb_.log_blocksize != 12 || sb_.log_sectorsize != 9) {
            report.errorsDetected++;
        }

        // 3. Inspect Checkpoint Block
        if (cp_.user_block_count == 0 || cp_.valid_block_count > totalBlocks_) {
            report.errorsDetected++;
        }

        // 4. Verify Root Inode 3
        F2fsNode rootNode{};
        if (!ReadNode(rootIno_, rootNode)) {
            report.errorsDetected++;
            report.isClean = false;
        } else {
            if ((rootNode.inode.i_mode & F2FS_S_IFMT) != F2FS_S_IFDIR) {
                report.errorsDetected++;
            }
        }

        // 5. Directory Traversal & Bit-rot Scan
        std::vector<F2fsDirEntryInfo> rootEntries;
        if (ReadDirectory(rootIno_, rootEntries)) {
            report.scannedInodes += rootEntries.size();
            for (const auto& e : rootEntries) {
                if (e.name == "." || e.name == "..") continue;
                F2fsNode childNode{};
                if (!ReadNode(e.inodeNumber, childNode)) {
                    report.errorsDetected++;
                } else {
                    report.scannedBlocks += childNode.inode.i_blocks;
                }
            }
        }

        report.isClean = (report.errorsDetected == 0);
        return true;
    }

    static bool FormatVolume(const std::string& path, uint64_t sizeBytes, const std::string& label = "Flash Storage") {
        constexpr uint32_t BLK_SIZE = F2FS_BLKSIZE;
        constexpr uint32_t BLKS_PER_SEG = F2FS_BLOCKS_PER_SEGMENT; // 512 blocks = 2 MB
        constexpr uint32_t SECTOR_SIZE = 512;

        if (sizeBytes < 38ULL * 1024 * 1024) { // Minimum ~38 MB
            sizeBytes = 38ULL * 1024 * 1024;
        }

        uint64_t totalBlocks = sizeBytes / BLK_SIZE;
        uint32_t totalSegments = static_cast<uint32_t>(totalBlocks / BLKS_PER_SEG);

        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;

        std::vector<uint8_t> zeroBlock(BLK_SIZE, 0);

        // Segment Allocation Layout:
        // Segment 0: Checkpoint Pack (blocks 512..1535 = 2 segments)
        // Segment 2: SIT (blocks 1536..2559 = 2 segments)
        // Segment 4: NAT (blocks 2560..3583 = 2 segments)
        // Segment 6: SSA (blocks 3584..4095 = 1 segment)
        // Segment 7..N: Main Area (starts at block 4096)
        uint32_t segment0Blk = 512;
        uint32_t cpBlk = 512;
        uint32_t sitBlk = 1536;
        uint32_t natBlk = 2560;
        uint32_t ssaBlk = 3584;
        uint32_t mainBlk = 4096;

        uint32_t mainSegments = (totalSegments > 8) ? (totalSegments - 8) : 16;
        uint32_t freeSegments = (mainSegments > 2) ? (mainSegments - 2) : 1;

        // 1. Superblock Setup (Offset 1024)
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
        sb.checksum_offset = 0;
        sb.block_count = totalBlocks;
        sb.section_count = mainSegments;
        sb.segment_count = totalSegments;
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

        for (int i = 0; i < 16; ++i) {
            sb.uuid[i] = static_cast<uint8_t>((std::rand() ^ (sizeBytes >> (i * 2))) & 0xFF);
        }

        // Copy label as UTF-16
        for (size_t i = 0; i < label.size() && i < 511; ++i) {
            sb.volume_name[i] = static_cast<uint16_t>(label[i]);
        }

        // 2. Checkpoint Setup
        F2fsCheckpoint cp{};
        cp.checkpoint_ver = 1;
        cp.user_block_count = static_cast<uint64_t>(mainSegments) * BLKS_PER_SEG;
        cp.valid_block_count = 2; // Root inode block + Root dentry block
        cp.rsvd_segment_count = 8;
        cp.overprov_segment_count = 10;
        cp.free_segment_count = freeSegments;
        cp.ckpt_flags = CP_UMOUNT_FLAG | CP_COMPACT_SUM_FLAG;
        cp.cp_pack_total_block_count = 6;
        cp.cp_pack_start_sum = 1;
        cp.valid_node_count = 1;  // Root inode (Node 3)
        cp.valid_inode_count = 1; // Root inode (Inode 3)
        cp.next_free_nid = 4;
        cp.sit_ver_bitmap_bytesize = 64;
        cp.nat_ver_bitmap_bytesize = 64;
        cp.checksum_offset = 0xFFC;

        // 3. Root Inode (Node 3) Setup
        F2fsNode rootNode{};
        rootNode.inode.i_mode = F2FS_S_IFDIR | 0755;
        rootNode.inode.i_links = 2;
        rootNode.inode.i_size = BLK_SIZE;
        rootNode.inode.i_blocks = 2;
        rootNode.inode.i_current_depth = 1;
        rootNode.inode.i_addr[0] = mainBlk + 1; // Data block 0 at block mainBlk + 1
        rootNode.footer.nid = F2FS_ROOT_INO;
        rootNode.footer.ino = F2FS_ROOT_INO;
        rootNode.footer.cp_ver = 1;

        // 4. Root Directory Dentry Block
        F2fsDentryBlock rootDblk{};
        // In F2FS, an empty root directory has 0 active entries in dentry_bitmap ('.' and '..' are virtual or handled in dentry)
        std::memset(rootDblk.dentry_bitmap, 0, sizeof(rootDblk.dentry_bitmap));

        // 5. NAT Entry for Root Inode (NID 3)
        F2fsNatEntry rootNat{};
        rootNat.version = 0;
        rootNat.ino = F2FS_ROOT_INO;
        rootNat.block_addr = mainBlk;

        // Write Blocks to Output:
        // Sector 0 & 1: 1024 bytes padding / boot code
        std::vector<uint8_t> preSb(F2FS_SUPER_OFFSET, 0);
        out.write(reinterpret_cast<const char*>(preSb.data()), F2FS_SUPER_OFFSET);

        // Superblock 0 (at offset 1024)
        out.write(reinterpret_cast<const char*>(&sb), sizeof(sb));

        // Pad to offset 5120 (4096 + 1024) for Superblock 1
        size_t currentPos = F2FS_SUPER_OFFSET + sizeof(sb);
        if (currentPos < F2FS_SUPER_OFFSET2) {
            std::vector<uint8_t> sbPad(F2FS_SUPER_OFFSET2 - currentPos, 0);
            out.write(reinterpret_cast<const char*>(sbPad.data()), sbPad.size());
        }

        // Superblock 1 (at offset 5120)
        out.write(reinterpret_cast<const char*>(&sb), sizeof(sb));

        // Pad to Segment 0 (block 512 = byte offset 512 * 4096 = 2,097,152)
        currentPos = F2FS_SUPER_OFFSET2 + sizeof(sb);
        uint64_t seg0Byte = static_cast<uint64_t>(segment0Blk) * BLK_SIZE;
        if (currentPos < seg0Byte) {
            uint64_t padLen = seg0Byte - currentPos;
            while (padLen > 0) {
                size_t chunk = std::min(padLen, static_cast<uint64_t>(BLK_SIZE));
                out.write(reinterpret_cast<const char*>(zeroBlock.data()), chunk);
                padLen -= chunk;
            }
        }

        // Prepare Checkpoint Block (4KB) with CRC at offset 4092 (0xFFC)
        std::vector<uint8_t> cpBlock(BLK_SIZE, 0);
        cp.checksum_offset = 4092;
        std::memcpy(cpBlock.data(), &cp, sizeof(cp));
        uint32_t cpCrc = F2fsCrc32::Calculate(std::span<const uint8_t>(cpBlock.data(), 4092), F2FS_SUPER_MAGIC);
        std::memcpy(cpBlock.data() + 4092, &cpCrc, 4);

        // CP Pack 0 (blocks 512..1023)
        // Block 512: Header CP
        out.write(reinterpret_cast<const char*>(cpBlock.data()), BLK_SIZE);
        // Blocks 513..516: Summary blocks (zeroed)
        for (int b = 1; b < 5; ++b) {
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }
        // Block 517: Footer CP
        out.write(reinterpret_cast<const char*>(cpBlock.data()), BLK_SIZE);
        // Blocks 518..1023: Remaining blocks of Segment 0
        for (uint32_t b = 6; b < BLKS_PER_SEG; ++b) {
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }

        // CP Pack 1 (blocks 1024..1535 = Segment 1)
        // Block 1024: Header CP
        out.write(reinterpret_cast<const char*>(cpBlock.data()), BLK_SIZE);
        // Blocks 1025..1028: Summary blocks
        for (int b = 1; b < 5; ++b) {
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }
        // Block 1029: Footer CP
        out.write(reinterpret_cast<const char*>(cpBlock.data()), BLK_SIZE);
        // Blocks 1030..1535: Remaining blocks of Segment 1
        for (uint32_t b = 6; b < BLKS_PER_SEG; ++b) {
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }

        // Blocks 1536..2559 (SIT Area - 2 segments = 1024 blocks)
        for (uint32_t b = 0; b < 2 * BLKS_PER_SEG; ++b) {
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }

        // Block 2560: NAT Area (Segment 4)
        std::vector<uint8_t> natBlock(BLK_SIZE, 0);
        std::memcpy(natBlock.data() + (F2FS_ROOT_INO * sizeof(F2fsNatEntry)), &rootNat, sizeof(rootNat));
        out.write(reinterpret_cast<const char*>(natBlock.data()), BLK_SIZE);
        // Blocks 2561..3583: Remaining NAT blocks (2 segments - 1 block)
        for (uint32_t b = 1; b < 2 * BLKS_PER_SEG; ++b) {
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }

        // Blocks 3584..4095: SSA Area (Segment 6 - 1 segment = 512 blocks)
        for (uint32_t b = 0; b < BLKS_PER_SEG; ++b) {
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }

        // Write Root Inode (Node 3) at block 4096
        out.write(reinterpret_cast<const char*>(&rootNode), sizeof(rootNode));

        // Write Root Dentry Block at block 4097
        out.write(reinterpret_cast<const char*>(&rootDblk), sizeof(rootDblk));

        // Pad remaining file to totalBlocks
        uint64_t writtenBlocks = mainBlk + 2;
        for (uint64_t b = writtenBlocks; b < totalBlocks; ++b) {
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }

        out.flush();
        return true;
    }

private:
    bool LoadSuperBlock() {
        // Read Superblock 0 (Offset 1024)
        if (!ReadBytes(F2FS_SUPER_OFFSET, sizeof(F2fsSuperBlock), &sb_)) {
            return false;
        }

        if (sb_.magic != F2FS_SUPER_MAGIC) {
            // Try Superblock 1 (Offset 5120)
            if (!ReadBytes(F2FS_SUPER_OFFSET2, sizeof(F2fsSuperBlock), &sb_)) {
                return false;
            }
            if (sb_.magic != F2FS_SUPER_MAGIC) {
                return false;
            }
        }

        blockSize_ = (sb_.log_blocksize >= 9 && sb_.log_blocksize <= 16) ? (1U << sb_.log_blocksize) : 4096;
        totalBlocks_ = sb_.block_count;
        rootIno_ = sb_.root_ino != 0 ? sb_.root_ino : F2FS_ROOT_INO;

        // Read Volume Label (UTF-16)
        std::wstring wLabel;
        for (int i = 0; i < 512 && sb_.volume_name[i] != 0; ++i) {
            wLabel.push_back(static_cast<wchar_t>(sb_.volume_name[i]));
        }
        label_ = std::string(wLabel.begin(), wLabel.end());
        if (label_.empty()) label_ = "Flash Storage";

        // Read Checkpoints: F2FS maintains two checkpoint packs for crash consistency
        uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        if (blksPerSeg == 0) blksPerSeg = F2FS_BLOCKS_PER_SEGMENT;

        F2fsCheckpoint cp0{};
        uint64_t cp0Offset = static_cast<uint64_t>(sb_.cp_blkaddr) * blockSize_;
        ReadBytes(cp0Offset, sizeof(F2fsCheckpoint), &cp0);

        F2fsCheckpoint cp1{};
        uint64_t cp1Offset = static_cast<uint64_t>(sb_.cp_blkaddr + blksPerSeg) * blockSize_;
        ReadBytes(cp1Offset, sizeof(F2fsCheckpoint), &cp1);

        if (cp1.checkpoint_ver > cp0.checkpoint_ver) {
            cp_ = cp1;
            activeCpBlkAddr_ = sb_.cp_blkaddr + blksPerSeg;
        } else {
            cp_ = cp0;
            activeCpBlkAddr_ = sb_.cp_blkaddr;
        }

        // Load NAT version bitmap & journal
        LoadNatBitmap();
        LoadNatJournal();

        isOpen_ = true;
        return true;
    }

    void LoadNatBitmap() {
        natBitmap_.clear();
        uint32_t natBytes = cp_.nat_ver_bitmap_bytesize;
        if (natBytes == 0) return;

        size_t totalCpHeaderBytes = blockSize_ * (1 + sb_.cp_payload);
        std::vector<uint8_t> fullCpData(totalCpHeaderBytes, 0);
        if (!ReadBytes(static_cast<uint64_t>(activeCpBlkAddr_) * blockSize_, totalCpHeaderBytes, fullCpData.data())) {
            return;
        }

        constexpr size_t bitmapStartOffset = 0xC0; // Offset of sit_nat_version_bitmap in f2fs_checkpoint
        size_t natBitmapOffset = bitmapStartOffset + cp_.sit_ver_bitmap_bytesize;

        if (natBitmapOffset + natBytes <= fullCpData.size()) {
            natBitmap_.assign(fullCpData.begin() + natBitmapOffset, fullCpData.begin() + natBitmapOffset + natBytes);
        }
    }

    void LoadNatJournal() {
        natJournalCache_.clear();
        if (cp_.cp_pack_total_block_count == 0) return;

        uint32_t startSum = cp_.cp_pack_start_sum;
        uint32_t endSum = cp_.cp_pack_total_block_count > 1 ? (cp_.cp_pack_total_block_count - 1) : 1;

        std::vector<uint8_t> blockBuf(blockSize_, 0);
        for (uint32_t blk = startSum; blk < endSum; ++blk) {
            uint32_t sumBlkAddr = activeCpBlkAddr_ + blk;
            if (!ReadBlock(sumBlkAddr, blockBuf.data())) continue;

            // Check footer at end of block
            constexpr size_t footerOffset = 4096 - 5;
            uint8_t entryType = blockBuf[footerOffset];
            if (entryType == 1) { // SUM_TYPE_NODE
                // The journal resides at byte offset 3584 (after 512 * 7-byte summary entries)
                constexpr size_t journalOffset = 3584;
                if (journalOffset + sizeof(uint16_t) <= blockBuf.size()) {
                    uint16_t nNats = *reinterpret_cast<const uint16_t*>(blockBuf.data() + journalOffset);
                    if (nNats > 0 && nNats <= 64) {
                        const uint8_t* pEntries = blockBuf.data() + journalOffset + sizeof(uint16_t);
                        constexpr size_t entrySize = 4 + sizeof(F2fsNatEntry);
                        for (uint16_t j = 0; j < nNats; ++j) {
                            if (journalOffset + sizeof(uint16_t) + (j + 1) * entrySize > footerOffset) break;
                            uint32_t nid = *reinterpret_cast<const uint32_t*>(pEntries + (j * entrySize));
                            const auto* ne = reinterpret_cast<const F2fsNatEntry*>(pEntries + (j * entrySize) + 4);
                            if (nid != 0 && ne->block_addr != 0) {
                                natJournalCache_[nid] = ne->block_addr;
                            }
                        }
                    }
                }
            }
        }
    }

    std::string path_;
    bool readOnly_{true};
    bool isOpen_{false};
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

#ifdef _WIN32
    HANDLE hFile_{INVALID_HANDLE_VALUE};
#else
    std::fstream fileStream_;
#endif
};

} // namespace titanf2fs
