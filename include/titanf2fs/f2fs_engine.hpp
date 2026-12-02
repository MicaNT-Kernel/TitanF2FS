#pragma once

#include "titanf2fs/f2fs_types.hpp"
#include "titanf2fs/crc32c.hpp"
#include "titanf2fs/device.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace titanf2fs {

class F2fsEngine {
public:
    F2fsEngine() = default;
    ~F2fsEngine() { Close(); }

    F2fsEngine(const F2fsEngine&) = delete;
    F2fsEngine& operator=(const F2fsEngine&) = delete;

    // ========================================================================
    // Device-Backed Formatting & Mounting Lifecycle
    // ========================================================================

    static bool Format(std::shared_ptr<IBlockDevice> dev, const std::string& label = "Flash Storage") {
        if (!dev || !dev->isOnline() || dev->isReadOnly()) return false;
        if (dev->getBlockSize() != F2FS_BLKSIZE) return false;

        constexpr uint32_t BLK_SIZE = F2FS_BLKSIZE;
        constexpr uint32_t BLKS_PER_SEG = F2FS_BLOCKS_PER_SEGMENT; // 512 blocks = 2 MiB
        constexpr uint32_t segment0Blk = 512U;

        const uint64_t totalBlocks = dev->getTotalBlocks();
        if (totalBlocks <= segment0Blk + 8ULL * BLKS_PER_SEG) {
            return false; // Need at least metadata (7 segs) + 2 main segments
        }

        const uint64_t usableSegments64 = (totalBlocks - segment0Blk) / BLKS_PER_SEG;
        if (usableSegments64 > (std::numeric_limits<uint32_t>::max)()) return false;
        const uint32_t usableSegments = static_cast<uint32_t>(usableSegments64);

        // Compute dynamic area segment counts (matches canonical 2+2+2+1=7 layout for <=1 GiB volumes)
        const uint32_t ckptSegs = 2U;
        const uint32_t natSegs = 2U; // 1 logical NAT seg = 512 blocks = 232,960 NIDs (shadow-buffered)

        uint32_t sitSegs = 2U;
        uint32_t ssaSegs = 1U;
        uint32_t mainSegments = 0;

        for (int iter = 0; iter < 4; ++iter) {
            const uint32_t metaSegs = ckptSegs + sitSegs + natSegs + ssaSegs;
            if (usableSegments <= metaSegs + 1U) return false;
            mainSegments = usableSegments - metaSegs;
            const uint32_t sitBlocksNeeded = (mainSegments + SIT_ENTRY_PER_BLOCK - 1U) / SIT_ENTRY_PER_BLOCK;
            const uint32_t logicalSitSegs = (sitBlocksNeeded + BLKS_PER_SEG - 1U) / BLKS_PER_SEG;
            sitSegs = std::max<uint32_t>(2U, logicalSitSegs * 2U);
            ssaSegs = std::max<uint32_t>(1U, (mainSegments + BLKS_PER_SEG - 1U) / BLKS_PER_SEG);
        }

        const uint32_t metaSegments = ckptSegs + sitSegs + natSegs + ssaSegs;
        if (usableSegments <= metaSegments + 1U) return false;
        mainSegments = usableSegments - metaSegments;
        const uint32_t segmentCount = metaSegments + mainSegments;

        const uint32_t cpBlk   = segment0Blk;
        const uint32_t sitBlk  = cpBlk  + ckptSegs * BLKS_PER_SEG;
        const uint32_t natBlk  = sitBlk + sitSegs  * BLKS_PER_SEG;
        const uint32_t ssaBlk  = natBlk + natSegs  * BLKS_PER_SEG;
        const uint32_t mainBlk = ssaBlk + ssaSegs  * BLKS_PER_SEG;

        const uint32_t logicalSitBlocks = (sitSegs / 2U) * BLKS_PER_SEG;
        const uint32_t logicalNatBlocks = (natSegs / 2U) * BLKS_PER_SEG;
        const uint32_t sitBitmapBytes = std::max<uint32_t>(64U, ((logicalSitBlocks + 7U) / 8U + 7U) & ~7U);
        const uint32_t natBitmapBytes = std::max<uint32_t>(64U, ((logicalNatBlocks + 7U) / 8U + 7U) & ~7U);
        if (0xC0U + sitBitmapBytes + natBitmapBytes > 4092U) {
            return false; // Exceeds single-block inline bitmap capacity
        }

        const uint32_t rsvdSegments = std::min<uint32_t>(4U, mainSegments / 4U);
        const uint32_t overprovSegments = std::min<uint32_t>(6U, mainSegments / 3U);
        const uint32_t freeSegments = (mainSegments >= 2U) ? (mainSegments - 2U) : 0U;

        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        const uint64_t sizeBytes = totalBlocks * static_cast<uint64_t>(BLK_SIZE);

        // Zero superblock blocks and entire metadata area cleanly (fast bulk zeroing)
        if (!dev->writeZeroBlocks(0, 2)) return false;
        if (!dev->writeZeroBlocks(segment0Blk, static_cast<uint64_t>(metaSegments) * BLKS_PER_SEG)) return false;

        // 1. Superblock Setup (SB0 @ 1024 B & Backup SB1 @ 5120 B)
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
        sb.segment_count_ckpt = ckptSegs;
        sb.segment_count_sit = sitSegs;
        sb.segment_count_nat = natSegs;
        sb.segment_count_ssa = ssaSegs;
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

        uint64_t uuidSeed = sizeBytes ^ (nowSec * 0x9E3779B97F4A7C15ULL) ^ 0xF2F5201054495441ULL;
        for (int i = 0; i < 16; ++i) {
            uuidSeed ^= uuidSeed << 13;
            uuidSeed ^= uuidSeed >> 7;
            uuidSeed ^= uuidSeed << 17;
            sb.uuid[i] = static_cast<uint8_t>(uuidSeed & 0xFFU);
        }
        sb.uuid[6] = static_cast<uint8_t>((sb.uuid[6] & 0x0FU) | 0x40U);
        sb.uuid[8] = static_cast<uint8_t>((sb.uuid[8] & 0x3FU) | 0x80U);

        uint16_t volNameBuf[512]{};
        EncodeUtf8ToUtf16Le(label, volNameBuf, 511);
        std::memcpy(sb.volume_name, volNameBuf, sizeof(sb.volume_name));

        sb.crc = F2fsCrc32::Calculate(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&sb), sb.checksum_offset),
            F2FS_SUPER_MAGIC
        );

        // 2. Root Directory Dentry Block (Main Segment 1, Block 0 = mainBlk + 512)
        const uint32_t rootNodeBlk = mainBlk;                  // Main seg 0, off 0 (HOT_NODE)
        const uint32_t rootDentryBlk = mainBlk + BLKS_PER_SEG; // Main seg 1, off 0 (HOT_DATA)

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

        const uint32_t rootDblkCrc = Crc32c::Calculate(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&rootDblk), sizeof(rootDblk)));

        // 3. Root Inode (Node 3 at Main Segment 0, Block 0 = mainBlk)
        F2fsNode rootNode{};
        rootNode.inode.i_mode = F2FS_S_IFDIR | 0755;
        rootNode.inode.i_links = 2;
        rootNode.inode.i_size = BLK_SIZE;
        rootNode.inode.i_blocks = 2; // Root inode block + Root dentry block
        rootNode.inode.i_atime = nowSec;
        rootNode.inode.i_ctime = nowSec;
        rootNode.inode.i_mtime = nowSec;
        rootNode.inode.i_current_depth = 1;
        rootNode.inode.i_pino = F2FS_ROOT_INO;
        rootNode.inode.i_addr[0] = rootDentryBlk;
        StampInodeDataCrcRaw(rootNode.inode, rootDblkCrc);
        rootNode.footer.nid = F2FS_ROOT_INO;
        rootNode.footer.ino = F2FS_ROOT_INO;
        rootNode.footer.cp_ver = 1;
        StampNodeChecksum(rootNode);

        // 4. NAT Block 0 (Version 0 at natBlk) with Root Inode entry (NID 3 -> rootNodeBlk)
        F2fsNatBlock natBlock0{};
        natBlock0.entries[F2FS_ROOT_INO].version = 0;
        natBlock0.entries[F2FS_ROOT_INO].ino = F2FS_ROOT_INO;
        natBlock0.entries[F2FS_ROOT_INO].block_addr = rootNodeBlk;

        // 5. SIT Block 0 (Version 0 at sitBlk):
        //    Segment 0 (CURSEG_HOT_NODE): bit 0 valid (rootNodeBlk), vblocks = 1
        //    Segment 1 (CURSEG_HOT_DATA): bit 0 valid (rootDentryBlk), vblocks = 1
        F2fsSitBlock sitBlock0{};
        sitBlock0.entries[0].vblocks = static_cast<uint16_t>((static_cast<uint16_t>(CURSEG_HOT_NODE) << SIT_VBLOCKS_SHIFT) | 1U);
        SetBitMsb(sitBlock0.entries[0].valid_map, SIT_VBLOCK_MAP_SIZE, 0);
        sitBlock0.entries[0].mtime = nowSec;

        sitBlock0.entries[1].vblocks = static_cast<uint16_t>((static_cast<uint16_t>(CURSEG_HOT_DATA) << SIT_VBLOCKS_SHIFT) | 1U);
        SetBitMsb(sitBlock0.entries[1].valid_map, SIT_VBLOCK_MAP_SIZE, 0);
        sitBlock0.entries[1].mtime = nowSec;

        // 6. SSA Blocks 0 (HOT_NODE) & 1 (HOT_DATA) with valid F2fsCrc32
        F2fsSummaryBlock ssaNode0{};
        ssaNode0.entries[0] = F2fsSummary{F2FS_ROOT_INO, 0, 0};
        ssaNode0.footer.entry_type = SUM_TYPE_NODE;
        StampSummaryChecksum(ssaNode0);

        F2fsSummaryBlock ssaData1{};
        ssaData1.entries[0] = F2fsSummary{F2FS_ROOT_INO, 0, 0};
        ssaData1.footer.entry_type = SUM_TYPE_DATA;
        StampSummaryChecksum(ssaData1);

        // 7. Checkpoint Setup (version = 1, active node seg 0 off 1, active data seg 1 off 1)
        F2fsCheckpoint cp{};
        cp.checkpoint_ver = 1;
        cp.user_block_count = static_cast<uint64_t>(mainSegments) * BLKS_PER_SEG;
        cp.valid_block_count = 2;
        cp.rsvd_segment_count = rsvdSegments;
        cp.overprov_segment_count = overprovSegments;
        cp.free_segment_count = freeSegments;
        for (int i = 0; i < 8; ++i) {
            cp.cur_node_segno[i] = NULL_SEGNO;
            cp.cur_data_segno[i] = NULL_SEGNO;
        }
        cp.cur_node_segno[0] = 0;
        cp.cur_node_blkoff[0] = 1;
        cp.cur_data_segno[0] = 1;
        cp.cur_data_blkoff[0] = 1;
        cp.ckpt_flags = CP_UMOUNT_FLAG | CP_COMPACT_SUM_FLAG;
        cp.cp_pack_total_block_count = 6;
        cp.cp_pack_start_sum = 1;
        cp.valid_node_count = 1;
        cp.valid_inode_count = 1;
        cp.next_free_nid = 4;
        cp.sit_ver_bitmap_bytesize = sitBitmapBytes;
        cp.nat_ver_bitmap_bytesize = natBitmapBytes;
        cp.checksum_offset = 4092;

        std::vector<uint8_t> cpBlock(BLK_SIZE, 0);
        std::memcpy(cpBlock.data(), &cp, 0xC0); // Header fields (SIT & NAT bitmaps all 0 = version 0)
        const uint32_t cpCrc = F2fsCrc32::Calculate(std::span<const uint8_t>(cpBlock.data(), 4092), F2FS_SUPER_MAGIC);
        std::memcpy(cpBlock.data() + 4092, &cpCrc, 4);

        // Write Superblocks SB0 (@ 1024) & SB1 (@ 5120)
        if (!dev->writeBytes(F2FS_SUPER_OFFSET, sizeof(sb), &sb)) return false;
        if (!dev->writeBytes(F2FS_SUPER_OFFSET2, sizeof(sb), &sb)) return false;

        // Write Data, Node, SSA, NAT, SIT blocks first
        if (!dev->writeBlock(rootNodeBlk, &rootNode)) return false;
        if (!dev->writeBlock(rootDentryBlk, &rootDblk)) return false;
        if (!dev->writeBlock(ssaBlk + 0, &ssaNode0)) return false;
        if (!dev->writeBlock(ssaBlk + 1, &ssaData1)) return false;
        if (!dev->writeBlock(natBlk, &natBlock0)) return false;
        if (!dev->writeBlock(sitBlk, &sitBlock0)) return false;

        if (!dev->flush()) return false;

        // Write both CP Pack 0 (Header + Footer) & CP Pack 1 (Header + Footer) at ver = 1
        if (!dev->writeBlock(cpBlk, cpBlock.data())) return false;
        if (!dev->writeBlock(cpBlk + cp.cp_pack_total_block_count - 1U, cpBlock.data())) return false;
        if (!dev->writeBlock(cpBlk + BLKS_PER_SEG, cpBlock.data())) return false;
        if (!dev->writeBlock(cpBlk + BLKS_PER_SEG + cp.cp_pack_total_block_count - 1U, cpBlock.data())) return false;

        return dev->flush();
    }

    static bool FormatVolume(const std::string& path, uint64_t sizeBytes, const std::string& label = "Flash Storage") {
        if (sizeBytes < 38ULL * 1024 * 1024) {
            sizeBytes = 38ULL * 1024 * 1024;
        }
        sizeBytes = (sizeBytes / F2FS_BLKSIZE) * F2FS_BLKSIZE;
        auto dev = std::make_shared<FileBlockDevice>(
            "FormatTarget", path, F2FS_BLKSIZE, sizeBytes,
            /*readOnly=*/false, /*createIfMissing=*/true, /*truncateExisting=*/true);
        if (!dev->isOnline()) return false;
        bool ok = Format(dev, label);
        dev->close();
        return ok;
    }

    // Format and immediately mount read-write on the given IBlockDevice
    bool format(std::shared_ptr<IBlockDevice> dev, const std::string& label = "Flash Storage") {
        if (!Format(dev, label)) return false;
        return mount(std::move(dev), false);
    }

    bool mount(std::shared_ptr<IBlockDevice> dev, bool readOnly = false) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
        if (!dev || !dev->isOnline()) return false;

        dev_ = std::move(dev);
        path_ = dev_->getDeviceName();
        readOnly_ = readOnly || dev_->isReadOnly();
        totalBytes_ = dev_->getTotalBytes();

        if (!LoadSuperBlockLocked()) {
            CloseLocked();
            return false;
        }
        return true;
    }

    bool Open(const std::string& path, bool readOnly = true) {
        auto dev = std::make_shared<FileBlockDevice>(
            path, path, F2FS_BLKSIZE, 0,
            readOnly, /*createIfMissing=*/false, /*truncateExisting=*/false);
        if (!dev->isOnline()) return false;
        if (!mount(std::move(dev), readOnly)) return false;
        std::lock_guard<std::mutex> lock(ioMutex_);
        path_ = path;
        return true;
    }

    void Close() {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
    }

    void unmount() { Close(); }

    // ========================================================================
    // Volume Introspection & Telemetry
    // ========================================================================

    [[nodiscard]] bool IsOpen() const noexcept { return isOpen_; }
    [[nodiscard]] bool isMounted() const noexcept { return isOpen_; }
    [[nodiscard]] bool IsReadOnly() const noexcept { return readOnly_; }
    [[nodiscard]] bool UsedBackupSuperBlock() const noexcept { return usedBackupSb_; }
    [[nodiscard]] uint32_t BlockSize() const noexcept { return blockSize_; }
    [[nodiscard]] uint64_t TotalBlocks() const noexcept { return totalBlocks_; }
    [[nodiscard]] uint64_t TotalBytes() const noexcept { return totalBytes_; }
    [[nodiscard]] const std::string& VolumeLabel() const noexcept { return label_; }
    [[nodiscard]] const F2fsSuperBlock& SuperBlock() const noexcept { return sb_; }
    [[nodiscard]] const F2fsCheckpoint& Checkpoint() const noexcept { return cp_; }
    [[nodiscard]] uint32_t RootInode() const noexcept { return rootIno_; }
    [[nodiscard]] uint32_t ActiveCheckpointBlock() const noexcept { return activeCpBlkAddr_; }
    [[nodiscard]] uint32_t ActiveCheckpointSlot() const noexcept { return activeCpSlot_; }
    [[nodiscard]] uint64_t CheckpointVersion() const noexcept { return cp_.checkpoint_ver; }

    [[nodiscard]] F2fsAllocatorStats getAllocatorStats() const {
        std::lock_guard<std::mutex> lock(ioMutex_);
        F2fsAllocatorStats st{};
        if (!isOpen_) return st;
        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        st.totalMainBlocks = static_cast<uint64_t>(sb_.segment_count_main) * blksPerSeg;
        st.validBlocks = cp_.valid_block_count;
        st.freeBlocks = (st.totalMainBlocks >= st.validBlocks) ? (st.totalMainBlocks - st.validBlocks) : 0;
        st.totalMainSegments = sb_.segment_count_main;
        st.freeSegments = cp_.free_segment_count;
        st.validNodes = cp_.valid_node_count;
        st.validInodes = cp_.valid_inode_count;
        st.nextFreeNid = cp_.next_free_nid;
        st.checkpointVer = cp_.checkpoint_ver;
        st.activeCheckpointSlot = activeCpSlot_;
        return st;
    }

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
            // F2FS formula: NR_INLINE_DENTRY = (MAX_INLINE_DATA * 8) / ((11 + 8) * 8 + 1)
            out.nrInlineDentry = static_cast<uint32_t>(
                (out.maxInlineBytes * 8ULL) / ((SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN) * 8ULL + 1ULL));
            out.inlineBitmapBytes = (out.nrInlineDentry + 7U) / 8U;
            const size_t entryBytes = static_cast<size_t>(out.nrInlineDentry) * (SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN);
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

    // ========================================================================
    // Low-Level & Read APIs (Direct IBlockDevice Reads — Zero RAM File Cache)
    // ========================================================================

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

    bool WriteBlock(uint32_t blkAddr, const void* inBuf) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return WriteBlockLocked(blkAddr, inBuf);
    }

    uint32_t CalculateNatBlockAddr(uint32_t nid) const noexcept {
        return CalculateNatBlockAddrFor(sb_, natBitmap_, nid / NAT_ENTRY_PER_BLOCK);
    }

    uint32_t CalculateSitBlockAddr(uint32_t sitBlockOff) const noexcept {
        return CalculateSitBlockAddrFor(sb_, sitBitmap_, sitBlockOff);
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

    bool listDirectory(const std::string& path, std::vector<F2fsDirEntryInfo>& outEntries) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        outEntries.clear();
        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) return false;
        return ReadDirectoryLocked(ino, outEntries);
    }

    bool ReadFileData(const F2fsInode& inode, uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadFileDataLocked(inode, fileOffset, size, outData);
    }

    bool readFile(const std::string& path, uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        outData.clear();
        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) return false;
        F2fsInode inode{};
        if (!ReadInodeLocked(ino, inode)) return false;
        if ((inode.i_mode & F2FS_S_IFMT) == F2FS_S_IFDIR) return false;
        return ReadFileDataLocked(inode, fileOffset, size, outData);
    }

    bool readFile(const std::string& path, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        outData.clear();
        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) return false;
        F2fsInode inode{};
        if (!ReadInodeLocked(ino, inode)) return false;
        if ((inode.i_mode & F2FS_S_IFMT) == F2FS_S_IFDIR) return false;
        if (inode.i_size > MAX_SINGLE_READ_SIZE) return false;
        return ReadFileDataLocked(inode, 0, static_cast<size_t>(inode.i_size), outData);
    }

    bool ResolvePath(const std::string& path, uint32_t& outIno) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ResolvePathLocked(path, outIno);
    }

    bool exists(const std::string& path) {
        uint32_t ino = 0;
        return ResolvePath(path, ino);
    }

    bool getInode(const std::string& path, F2fsInode& outInode) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) return false;
        return ReadInodeLocked(ino, outInode);
    }

    // ========================================================================
    // Persistent CoW Mutating Operations (Atomic Dual-CP Ping-Pong Commits)
    // ========================================================================

    bool mkdir(const std::string& path) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return MkdirLocked(path, true);
    }

    bool createDirectory(const std::string& path) { return mkdir(path); }

    bool createFile(const std::string& path) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return CreateFileLocked(path, true);
    }

    // Positional pwrite semantics: creates file if missing, writes at offset, extends size if needed
    bool writeFile(const std::string& path, uint64_t offset, std::span<const uint8_t> data) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return WriteFileLocked(path, offset, data, /*truncateToEnd=*/false, true);
    }

    // Full-file write/overwrite: creates file if missing, replaces entire file with data
    bool writeFile(const std::string& path, std::span<const uint8_t> data) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return WriteFileLocked(path, 0, data, /*truncateToEnd=*/true, true);
    }

    bool writeFileText(const std::string& path, const std::string& text) {
        return writeFile(path, std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    }

    bool truncate(const std::string& path, uint64_t newSize) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return TruncateLocked(path, newSize, true);
    }

    bool deleteFile(const std::string& path) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return DeleteFileLocked(path, true);
    }

    bool unlink(const std::string& path) { return deleteFile(path); }

    bool removeDirectory(const std::string& path) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return RemoveDirectoryLocked(path, true);
    }

    bool rmdir(const std::string& path) { return removeDirectory(path); }

    bool rename(const std::string& oldPath, const std::string& newPath) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return RenameLocked(oldPath, newPath, true);
    }

    bool syncCheckpoint() {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return SyncCheckpointLocked();
    }

    // ========================================================================
    // Full On-Disk Fsck / Bit-Rot Check & Self-Healing Repair
    // ========================================================================

    // Returns true if scan ran to completion (report.isClean && report.errorsDetected == 0 means healthy)
    bool CheckAndScrub(F2fsScrubReport& report) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return CheckAndScrubLocked(report);
    }

    // Returns true iff volume is 100% clean (0 errors)
    bool check(F2fsScrubReport& report) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return CheckAndScrubLocked(report) && report.isClean && report.errorsDetected == 0;
    }

    bool fsck(F2fsScrubReport& report) { return check(report); }

    static bool checkDevice(std::shared_ptr<IBlockDevice> dev, F2fsScrubReport& report) {
        F2fsEngine probe;
        if (!probe.mount(std::move(dev), true)) {
            report = F2fsScrubReport{};
            report.errorsDetected = 1;
            report.metadataErrors = 1;
            report.isClean = false;
            report.findings.push_back("Failed to mount F2FS volume (Superblocks or Checkpoints unreadable)");
            return false;
        }
        return probe.check(report);
    }

    // Self-heal redundant SB0/SB1 and damaged inactive CP Pack from intact mirror copies
    bool repair(F2fsScrubReport& report) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || !dev_ || readOnly_) return false;

        // 1. Heal Superblock SB0 <-> SB1 if one is corrupted and the other is valid
        F2fsSuperBlock sb0{};
        F2fsSuperBlock sb1{};
        const bool sb0Ok = ReadBytesLocked(F2FS_SUPER_OFFSET, sizeof(sb0), &sb0) && ValidateSuperBlockStruct(sb0);
        const bool sb1Ok = ReadBytesLocked(F2FS_SUPER_OFFSET2, sizeof(sb1), &sb1) && ValidateSuperBlockStruct(sb1);
        if (!sb0Ok && sb1Ok) {
            if (!WriteBytesLocked(F2FS_SUPER_OFFSET, sizeof(sb1), &sb1)) return false;
            usedBackupSb_ = false;
        } else if (sb0Ok && !sb1Ok) {
            if (!WriteBytesLocked(F2FS_SUPER_OFFSET2, sizeof(sb0), &sb0)) return false;
        }

        // 2. Heal damaged CP Pack slot from valid active CP Pack
        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        F2fsCheckpoint cp0{};
        F2fsCheckpoint cp1{};
        const bool cp0Ok = ValidateCheckpointPackLocked(sb_, sb_.cp_blkaddr, blksPerSeg, cp0);
        const bool cp1Ok = ValidateCheckpointPackLocked(sb_, sb_.cp_blkaddr + blksPerSeg, blksPerSeg, cp1);

        if (cp0Ok != cp1Ok) {
            const uint32_t srcBase = cp0Ok ? sb_.cp_blkaddr : (sb_.cp_blkaddr + blksPerSeg);
            const uint32_t dstBase = cp0Ok ? (sb_.cp_blkaddr + blksPerSeg) : sb_.cp_blkaddr;
            const uint32_t cp0Blks = cp0.cp_pack_total_block_count;
            const uint32_t cp1Blks = cp1.cp_pack_total_block_count;
            const uint32_t totalPackBlks = cp0Ok ? cp0Blks : cp1Blks;
            std::vector<uint8_t> blkBuf(blockSize_, 0);
            for (uint32_t i = 0; i < totalPackBlks; ++i) {
                if (!ReadBlockLocked(srcBase + i, blkBuf.data())) return false;
                if (!WriteBlockLocked(dstBase + i, blkBuf.data())) return false;
            }
        }

        if (!dev_->flush()) return false;
        return CheckAndScrubLocked(report) && report.isClean && report.errorsDetected == 0;
    }

private:
    static constexpr uint32_t MAX_CP_PAYLOAD_BLOCKS = 1024U; // 4 MiB max payload
    static constexpr size_t   MAX_BITMAP_BYTES      = 4ULL * 1024 * 1024;
    static constexpr uint64_t MAX_SINGLE_READ_SIZE  = 256ULL * 1024 * 1024;
    static constexpr uint64_t MAX_DIR_BLOCKS        = 4096ULL;
    static constexpr uint32_t MAX_MAIN_SEGMENTS     = 1048576U;

    static uint64_t BlocksForBytes(uint64_t bytes, uint32_t blkSize) noexcept {
        if (blkSize == 0 || bytes == 0) return 0;
        return (bytes / blkSize) + ((bytes % blkSize) ? 1ULL : 0ULL);
    }

    // ========================================================================
    // MSB-First Bit Helpers (F2FS NAT/SIT Bitmaps & SIT valid_map[64])
    // ========================================================================

    static bool TestBitMsb(const uint8_t* bitmap, size_t bitmapBytes, uint32_t bitIdx) noexcept {
        const size_t byteIdx = bitIdx >> 3U;
        if (byteIdx >= bitmapBytes) return false;
        return (bitmap[byteIdx] & static_cast<uint8_t>(0x80U >> (bitIdx & 7U))) != 0;
    }

    static void SetBitMsb(uint8_t* bitmap, size_t bitmapBytes, uint32_t bitIdx) noexcept {
        const size_t byteIdx = bitIdx >> 3U;
        if (byteIdx < bitmapBytes) {
            bitmap[byteIdx] |= static_cast<uint8_t>(0x80U >> (bitIdx & 7U));
        }
    }

    static void ClearBitMsb(uint8_t* bitmap, size_t bitmapBytes, uint32_t bitIdx) noexcept {
        const size_t byteIdx = bitIdx >> 3U;
        if (byteIdx < bitmapBytes) {
            bitmap[byteIdx] &= static_cast<uint8_t>(~(0x80U >> (bitIdx & 7U)));
        }
    }

    static void FlipBitMsb(uint8_t* bitmap, size_t bitmapBytes, uint32_t bitIdx) noexcept {
        const size_t byteIdx = bitIdx >> 3U;
        if (byteIdx < bitmapBytes) {
            bitmap[byteIdx] ^= static_cast<uint8_t>(0x80U >> (bitIdx & 7U));
        }
    }

    static uint16_t PopcountBitmap(const uint8_t* bitmap, size_t bitmapBytes) noexcept {
        uint16_t count = 0;
        for (size_t i = 0; i < bitmapBytes; ++i) {
            uint8_t v = bitmap[i];
            while (v) {
                v = static_cast<uint8_t>(v & (v - 1U));
                ++count;
            }
        }
        return count;
    }

    static uint16_t GetSitValidCount(const F2fsSitEntry& se) noexcept {
        return static_cast<uint16_t>(se.vblocks & SIT_VBLOCKS_MASK);
    }

    static uint8_t GetSitSegType(const F2fsSitEntry& se) noexcept {
        return static_cast<uint8_t>(se.vblocks >> SIT_VBLOCKS_SHIFT);
    }

    static void SetSitVblocks(F2fsSitEntry& se, uint8_t segType, uint16_t validCount) noexcept {
        se.vblocks = static_cast<uint16_t>(
            (static_cast<uint16_t>(segType) << SIT_VBLOCKS_SHIFT) | (validCount & SIT_VBLOCKS_MASK));
    }

    static bool IsNodeSegType(uint8_t segType) noexcept {
        return segType >= CURSEG_HOT_NODE;
    }

    static bool IsActiveCurseg(const F2fsCheckpoint& cp, uint32_t segno) noexcept {
        for (int i = 0; i < 3; ++i) {
            const uint32_t ns = cp.cur_node_segno[i];
            const uint32_t ds = cp.cur_data_segno[i];
            if (ns == segno || ds == segno) return true;
        }
        return false;
    }

    static uint32_t CountFreeSegments(const std::vector<F2fsSitEntry>& sit,
                                      const F2fsCheckpoint& cp,
                                      uint32_t mainSegs) noexcept {
        uint32_t freeSegs = 0;
        const uint32_t n = std::min<uint32_t>(mainSegs, static_cast<uint32_t>(sit.size()));
        for (uint32_t s = 0; s < n; ++s) {
            if (PopcountBitmap(sit[s].valid_map, SIT_VBLOCK_MAP_SIZE) == 0 && !IsActiveCurseg(cp, s)) {
                freeSegs++;
            }
        }
        return freeSegs;
    }

    // ========================================================================
    // Checksum & Filename Hash Helpers
    // ========================================================================

    static uint32_t HashFilename(const std::string& name) noexcept {
        if (name == "." || name == "..") return 0U;
        uint32_t h = F2fsCrc32::Calculate(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(name.data()), name.size()),
            F2FS_SUPER_MAGIC);
        h &= 0x7FFFFFFFU;
        return (h == 0U) ? 1U : h;
    }

    static uint32_t StreamCrc32cUpdate(uint32_t currentCrc, std::span<const uint8_t> chunk) noexcept {
        return Crc32c::Calculate(chunk, currentCrc ^ 0xFFFFFFFFU);
    }

    static void StampNodeChecksum(F2fsNode& node) noexcept {
        node.footer.flag |= F2FS_NODE_FLAG_CHKSUM;
        const size_t len = offsetof(F2fsNode, footer) + offsetof(F2fsNodeFooter, next_blkaddr);
        const uint32_t nid = node.footer.nid;
        node.footer.next_blkaddr = F2fsCrc32::Calculate(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&node), len),
            F2FS_SUPER_MAGIC ^ nid);
    }

    static bool VerifyNodeChecksum(const F2fsNode& node) noexcept {
        if ((node.footer.flag & F2FS_NODE_FLAG_CHKSUM) == 0U) return true;
        const size_t len = offsetof(F2fsNode, footer) + offsetof(F2fsNodeFooter, next_blkaddr);
        const uint32_t nid = node.footer.nid;
        const uint32_t calc = F2fsCrc32::Calculate(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&node), len),
            F2FS_SUPER_MAGIC ^ nid);
        const uint32_t stored = node.footer.next_blkaddr;
        return calc == stored;
    }

    static void StampSummaryChecksum(F2fsSummaryBlock& ssa) noexcept {
        const size_t len = offsetof(F2fsSummaryBlock, footer) + offsetof(F2fsSummaryFooter, check_sum);
        ssa.footer.check_sum = F2fsCrc32::Calculate(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&ssa), len),
            F2FS_SUPER_MAGIC);
    }

    static bool VerifySummaryChecksum(const F2fsSummaryBlock& ssa) noexcept {
        if (ssa.footer.check_sum == 0U) return true;
        const size_t len = offsetof(F2fsSummaryBlock, footer) + offsetof(F2fsSummaryFooter, check_sum);
        const uint32_t calc = F2fsCrc32::Calculate(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&ssa), len),
            F2FS_SUPER_MAGIC);
        return calc == ssa.footer.check_sum;
    }

    static void StampInodeDataCrcRaw(F2fsInode& inode, uint32_t dataCrc) noexcept {
        const uint32_t magic = F2FS_EXT_CRC_MAGIC;
        const uint32_t metaTag = static_cast<uint32_t>(
            (inode.i_size & 0xFFFFFFFFULL) ^ ((inode.i_size >> 32) * 2654435761U) ^ (inode.i_blocks << 16));
        std::memcpy(inode.i_ext + 0, &magic, 4);
        std::memcpy(inode.i_ext + 4, &dataCrc, 4);
        std::memcpy(inode.i_ext + 8, &metaTag, 4);
    }

    static bool ReadInodeDataCrcRaw(const F2fsInode& inode, uint32_t& outDataCrc, uint32_t& outMetaTag) noexcept {
        uint32_t magic = 0;
        std::memcpy(&magic, inode.i_ext + 0, 4);
        if (magic != F2FS_EXT_CRC_MAGIC) return false;
        std::memcpy(&outDataCrc, inode.i_ext + 4, 4);
        std::memcpy(&outMetaTag, inode.i_ext + 8, 4);
        return true;
    }

    // ========================================================================
    // UTF-8 <-> UTF-16LE Volume Label Encoding
    // ========================================================================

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

    // ========================================================================
    // Internal Close & Raw I/O Helpers
    // ========================================================================

    void CloseLocked() {
        if (dev_ && isOpen_ && !readOnly_) {
            dev_->flush();
        }
        dev_.reset();
        natBitmap_.clear();
        sitBitmap_.clear();
        natJournalCache_.clear();
        sitJournalCache_.clear();
        committedSit_.clear();
        workingSit_.clear();
        pendingNatEntries_.clear();
        dirtySitBlocks_.clear();
        dirtySsaSegs_.clear();
        isOpen_ = false;
        usedBackupSb_ = false;
        inTransaction_ = false;
    }

    bool ReadBytesLocked(uint64_t offset, size_t size, void* outBuf) {
        if (size == 0) return true;
        if (!dev_ || !outBuf) return false;
        return dev_->readBytes(offset, size, outBuf);
    }

    bool WriteBytesLocked(uint64_t offset, size_t size, const void* inBuf) {
        if (size == 0) return true;
        if (!dev_ || readOnly_ || !inBuf) return false;
        return dev_->writeBytes(offset, size, inBuf);
    }

    bool IsValidBlockAddr(uint32_t blkAddr) const noexcept {
        return blkAddr != NULL_ADDR && blkAddr != NEW_ADDR && blkAddr != COMPRESS_ADDR &&
               static_cast<uint64_t>(blkAddr) < totalBlocks_;
    }

    bool IsValidMainBlockAddr(const F2fsSuperBlock& sb, uint32_t blkAddr) const noexcept {
        const uint32_t blksPerSeg = 1U << sb.log_blocks_per_seg;
        const uint64_t mainEnd = static_cast<uint64_t>(sb.main_blkaddr) +
                                 static_cast<uint64_t>(sb.segment_count_main) * blksPerSeg;
        return blkAddr != NULL_ADDR && blkAddr != NEW_ADDR && blkAddr != COMPRESS_ADDR &&
               blkAddr >= sb.main_blkaddr && static_cast<uint64_t>(blkAddr) < mainEnd &&
               static_cast<uint64_t>(blkAddr) < totalBlocks_;
    }

    bool ReadBlockLocked(uint32_t blkAddr, void* outBuf) {
        if (!IsValidBlockAddr(blkAddr) || !outBuf || !dev_) return false;
        if (blockSize_ == dev_->getBlockSize()) {
            return dev_->readBlock(blkAddr, outBuf);
        }
        return ReadBytesLocked(static_cast<uint64_t>(blkAddr) * blockSize_, blockSize_, outBuf);
    }

    bool WriteBlockLocked(uint32_t blkAddr, const void* inBuf) {
        if (!IsValidBlockAddr(blkAddr) || !inBuf || !dev_ || readOnly_) return false;
        if (blockSize_ == dev_->getBlockSize()) {
            return dev_->writeBlock(blkAddr, inBuf);
        }
        return WriteBytesLocked(static_cast<uint64_t>(blkAddr) * blockSize_, blockSize_, inBuf);
    }

    // ========================================================================
    // Superblock, Dual-Checkpoint, SIT, & NAT Bitmap Loading
    // ========================================================================

    static uint32_t CalculateNatBlockAddrFor(const F2fsSuperBlock& sb,
                                             const std::vector<uint8_t>& natBitmap,
                                             uint32_t blockOff) noexcept {
        uint32_t logBlocksPerSeg = sb.log_blocks_per_seg;
        if (logBlocksPerSeg == 0 || logBlocksPerSeg >= 30) logBlocksPerSeg = 9;
        const uint32_t blocksPerSeg = 1U << logBlocksPerSeg;

        const uint32_t segOff = blockOff >> logBlocksPerSeg;
        uint64_t blkAddr64 = static_cast<uint64_t>(sb.nat_blkaddr) +
                             (static_cast<uint64_t>(segOff) << (logBlocksPerSeg + 1U)) +
                             (blockOff & (blocksPerSeg - 1U));

        if (!natBitmap.empty() && TestBitMsb(natBitmap.data(), natBitmap.size(), blockOff)) {
            blkAddr64 += blocksPerSeg;
        }
        if (blkAddr64 > (std::numeric_limits<uint32_t>::max)()) {
            return NEW_ADDR;
        }
        return static_cast<uint32_t>(blkAddr64);
    }

    static uint32_t CalculateSitBlockAddrFor(const F2fsSuperBlock& sb,
                                             const std::vector<uint8_t>& sitBitmap,
                                             uint32_t sitBlockOff) noexcept {
        uint32_t logBlocksPerSeg = sb.log_blocks_per_seg;
        if (logBlocksPerSeg == 0 || logBlocksPerSeg >= 30) logBlocksPerSeg = 9;
        const uint32_t blocksPerSeg = 1U << logBlocksPerSeg;

        const uint32_t segOff = sitBlockOff >> logBlocksPerSeg;
        uint64_t blkAddr64 = static_cast<uint64_t>(sb.sit_blkaddr) +
                             (static_cast<uint64_t>(segOff) << (logBlocksPerSeg + 1U)) +
                             (sitBlockOff & (blocksPerSeg - 1U));

        if (!sitBitmap.empty() && TestBitMsb(sitBitmap.data(), sitBitmap.size(), sitBlockOff)) {
            blkAddr64 += blocksPerSeg;
        }
        if (blkAddr64 > (std::numeric_limits<uint32_t>::max)()) {
            return NEW_ADDR;
        }
        return static_cast<uint32_t>(blkAddr64);
    }

    bool ValidateSuperBlockStruct(const F2fsSuperBlock& cand) const noexcept {
        if (cand.magic != F2FS_SUPER_MAGIC) return false;
        // F2FS fixed 4 KiB blocks and 512 blocks/segment (matches 4096B F2fsNode/F2fsDentryBlock & 512-entry SIT/SSA)
        if (cand.log_blocksize != 12U) return false;
        if (cand.log_blocks_per_seg != 9U) return false;
        if (cand.block_count == 0 || cand.block_count > (std::numeric_limits<uint64_t>::max)() / F2FS_BLKSIZE) {
            return false;
        }
        if (dev_ && dev_->getTotalBlocks() > 0 && cand.block_count > dev_->getTotalBlocks()) {
            return false;
        }
        if (cand.cp_payload > MAX_CP_PAYLOAD_BLOCKS) return false;
        if (cand.segment_count_ckpt < 2U || cand.segment_count_sit < 2U ||
            cand.segment_count_nat < 2U || cand.segment_count_ssa < 1U ||
            cand.segment_count_main < 1U || cand.segment_count_main > MAX_MAIN_SEGMENTS) {
            return false;
        }
        const uint64_t sumSegs = static_cast<uint64_t>(cand.segment_count_ckpt) +
                                 cand.segment_count_sit + cand.segment_count_nat +
                                 cand.segment_count_ssa + cand.segment_count_main;
        if (sumSegs != cand.segment_count) return false;
        constexpr uint64_t kBlksPerSeg = F2FS_BLOCKS_PER_SEGMENT;
        if (sumSegs > cand.block_count / kBlksPerSeg) return false;
        auto areaFits = [&](uint32_t startBlk, uint32_t segCnt) noexcept -> bool {
            const uint64_t areaBlks = static_cast<uint64_t>(segCnt) * kBlksPerSeg;
            return static_cast<uint64_t>(startBlk) <= cand.block_count &&
                   areaBlks <= cand.block_count - static_cast<uint64_t>(startBlk);
        };
        if (static_cast<uint64_t>(cand.segment0_blkaddr) > cand.block_count ||
            sumSegs * kBlksPerSeg > cand.block_count - static_cast<uint64_t>(cand.segment0_blkaddr)) {
            return false;
        }
        if (!areaFits(cand.cp_blkaddr, cand.segment_count_ckpt) ||
            !areaFits(cand.sit_blkaddr, cand.segment_count_sit) ||
            !areaFits(cand.nat_blkaddr, cand.segment_count_nat) ||
            !areaFits(cand.ssa_blkaddr, cand.segment_count_ssa) ||
            !areaFits(cand.main_blkaddr, cand.segment_count_main)) {
            return false;
        }
        if ((cand.feature & F2FS_FEATURE_SB_CHKSUM) != 0 && cand.checksum_offset == 0) {
            return false;
        }
        if (cand.checksum_offset != 0) {
            if (cand.checksum_offset != offsetof(F2fsSuperBlock, crc)) return false;
            const uint32_t calc = F2fsCrc32::Calculate(
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&cand), cand.checksum_offset),
                F2FS_SUPER_MAGIC
            );
            if (calc != cand.crc) return false;
        }
        return true;
    }

    bool ValidateCheckpointPackLocked(const F2fsSuperBlock& sb, uint32_t cpStartBlk,
                                      uint32_t blksPerSeg, F2fsCheckpoint& outCp) {
        const uint32_t bs = 1U << sb.log_blocksize;
        if (bs < sizeof(F2fsCheckpoint) + 4U) return false;
        if (static_cast<uint64_t>(cpStartBlk) >= sb.block_count) return false;

        std::vector<uint8_t> hdrBuf(bs, 0);
        if (!ReadBytesLocked(static_cast<uint64_t>(cpStartBlk) * bs, bs, hdrBuf.data())) {
            return false;
        }

        F2fsCheckpoint hdrCp{};
        std::memcpy(&hdrCp, hdrBuf.data(), sizeof(F2fsCheckpoint));

        constexpr uint32_t MIN_CHKSUM_OFF = 0xC0U;
        if (hdrCp.checksum_offset < MIN_CHKSUM_OFF || hdrCp.checksum_offset > bs - 4U ||
            (hdrCp.checksum_offset % 4U) != 0U) {
            return false;
        }
        uint32_t hdrStoredCrc = 0;
        std::memcpy(&hdrStoredCrc, hdrBuf.data() + hdrCp.checksum_offset, 4);
        const uint32_t hdrCalcCrc = F2fsCrc32::Calculate(
            std::span<const uint8_t>(hdrBuf.data(), hdrCp.checksum_offset), F2FS_SUPER_MAGIC);
        if (hdrCalcCrc != hdrStoredCrc) {
            return false;
        }

        if (hdrCp.cp_pack_total_block_count < 2U || hdrCp.cp_pack_total_block_count > blksPerSeg) {
            return false;
        }
        const uint64_t footerBlk = static_cast<uint64_t>(cpStartBlk) + (hdrCp.cp_pack_total_block_count - 1U);
        if (footerBlk >= sb.block_count) return false;

        std::vector<uint8_t> ftrBuf(bs, 0);
        if (!ReadBytesLocked(footerBlk * bs, bs, ftrBuf.data())) {
            return false;
        }

        F2fsCheckpoint ftrCp{};
        std::memcpy(&ftrCp, ftrBuf.data(), sizeof(F2fsCheckpoint));

        if (ftrCp.checksum_offset < MIN_CHKSUM_OFF || ftrCp.checksum_offset > bs - 4U ||
            (ftrCp.checksum_offset % 4U) != 0U) {
            return false;
        }
        uint32_t ftrStoredCrc = 0;
        std::memcpy(&ftrStoredCrc, ftrBuf.data() + ftrCp.checksum_offset, 4);
        const uint32_t ftrCalcCrc = F2fsCrc32::Calculate(
            std::span<const uint8_t>(ftrBuf.data(), ftrCp.checksum_offset), F2FS_SUPER_MAGIC);
        if (ftrCalcCrc != ftrStoredCrc) {
            return false;
        }

        if (hdrCp.checkpoint_ver != ftrCp.checkpoint_ver) {
            return false;
        }

        outCp = hdrCp;
        return true;
    }

    void LoadBitmapsFromCpLocked(const F2fsSuperBlock& sb, const F2fsCheckpoint& cp, uint32_t cpBlkAddr,
                                 std::vector<uint8_t>& outSitBitmap, std::vector<uint8_t>& outNatBitmap) {
        outSitBitmap.clear();
        outNatBitmap.clear();

        const uint32_t bs = 1U << sb.log_blocksize;
        if (sb.cp_payload > MAX_CP_PAYLOAD_BLOCKS) return;
        const uint32_t sitBytes = cp.sit_ver_bitmap_bytesize;
        const uint32_t natBytes = cp.nat_ver_bitmap_bytesize;
        if (sitBytes > MAX_BITMAP_BYTES || natBytes > MAX_BITMAP_BYTES) return;

        const uint64_t totalCpHeaderBytes64 = static_cast<uint64_t>(bs) * (1ULL + static_cast<uint64_t>(sb.cp_payload));
        if (totalCpHeaderBytes64 == 0 || totalCpHeaderBytes64 > MAX_BITMAP_BYTES + bs) return;

        std::vector<uint8_t> fullCpData(static_cast<size_t>(totalCpHeaderBytes64), 0);
        if (!ReadBytesLocked(static_cast<uint64_t>(cpBlkAddr) * bs, fullCpData.size(), fullCpData.data())) {
            return;
        }

        constexpr size_t bitmapStartOffset = 0xC0U;
        size_t sitBitmapOffset = 0;
        size_t natBitmapOffset = 0;

        if (cp.ckpt_flags & CP_LARGE_NAT_BITMAP_FLAG) {
            natBitmapOffset = bitmapStartOffset + sizeof(uint32_t);
            sitBitmapOffset = natBitmapOffset + natBytes;
        } else if (sb.cp_payload > 0) {
            natBitmapOffset = bitmapStartOffset;
            sitBitmapOffset = bs;
        } else {
            sitBitmapOffset = bitmapStartOffset;
            natBitmapOffset = bitmapStartOffset + sitBytes;
        }

        if (sitBytes > 0 && sitBitmapOffset <= fullCpData.size() &&
            sitBytes <= fullCpData.size() - sitBitmapOffset) {
            outSitBitmap.assign(
                fullCpData.begin() + static_cast<ptrdiff_t>(sitBitmapOffset),
                fullCpData.begin() + static_cast<ptrdiff_t>(sitBitmapOffset + sitBytes));
        }

        if (natBytes > 0 && natBitmapOffset <= fullCpData.size() &&
            natBytes <= fullCpData.size() - natBitmapOffset) {
            outNatBitmap.assign(
                fullCpData.begin() + static_cast<ptrdiff_t>(natBitmapOffset),
                fullCpData.begin() + static_cast<ptrdiff_t>(natBitmapOffset + natBytes));
        }
    }

    void ParseNatJournalRegion(const uint8_t* region, size_t regionSize,
                               std::unordered_map<uint32_t, F2fsNatEntry>& outJournal) const {
        if (regionSize < sizeof(uint16_t)) return;
        uint16_t nNats = 0;
        std::memcpy(&nNats, region, sizeof(nNats));
        if (nNats == 0 || nNats > NAT_JOURNAL_ENTRIES) return;

        const uint8_t* pEntries = region + sizeof(uint16_t);
        for (uint16_t j = 0; j < nNats; ++j) {
            const size_t entryEnd = sizeof(uint16_t) + static_cast<size_t>(j + 1U) * NAT_JOURNAL_ENTRY_SIZE;
            if (entryEnd > regionSize) break;
            uint32_t nid = 0;
            F2fsNatEntry ne{};
            std::memcpy(&nid, pEntries + static_cast<size_t>(j) * NAT_JOURNAL_ENTRY_SIZE, sizeof(nid));
            std::memcpy(&ne, pEntries + static_cast<size_t>(j) * NAT_JOURNAL_ENTRY_SIZE + sizeof(nid), sizeof(ne));
            if (nid != 0 && (ne.block_addr == NULL_ADDR || IsValidBlockAddr(ne.block_addr))) {
                outJournal[nid] = ne;
            }
        }
    }

    void LoadNatJournalFromCpLocked(const F2fsSuperBlock& sb, const F2fsCheckpoint& cp, uint32_t cpBlkAddr,
                                    std::unordered_map<uint32_t, F2fsNatEntry>& outJournal) {
        outJournal.clear();
        const uint32_t bs = 1U << sb.log_blocksize;
        if (bs != F2FS_BLKSIZE) return;

        const uint32_t blksPerSeg = 1U << sb.log_blocks_per_seg;
        if (cp.cp_pack_total_block_count < 2U || cp.cp_pack_total_block_count > blksPerSeg) return;

        const uint32_t startSum = cp.cp_pack_start_sum;
        const uint32_t endSum = cp.cp_pack_total_block_count - 1U;
        if (startSum == 0 || startSum >= endSum) return;

        std::vector<uint8_t> blockBuf(bs, 0);
        const uint64_t firstSumBlk = static_cast<uint64_t>(cpBlkAddr) + startSum;
        if (firstSumBlk >= sb.block_count) return;
        if (!ReadBytesLocked(firstSumBlk * bs, bs, blockBuf.data())) return;

        if (cp.ckpt_flags & CP_COMPACT_SUM_FLAG) {
            ParseNatJournalRegion(blockBuf.data(), SUM_JOURNAL_SIZE, outJournal);
        } else {
            constexpr size_t journalOffset = 3584U;
            constexpr size_t footerOffset = F2FS_BLKSIZE - 5U;
            if (blockBuf[footerOffset] == SUM_TYPE_DATA) {
                ParseNatJournalRegion(blockBuf.data() + journalOffset, footerOffset - journalOffset, outJournal);
            }
        }
    }

    void ParseSitJournalRegion(const uint8_t* region, size_t regionSize, uint32_t mainSegs,
                               std::unordered_map<uint32_t, F2fsSitEntry>& outJournal) const {
        if (regionSize < sizeof(uint16_t)) return;
        uint16_t nSits = 0;
        std::memcpy(&nSits, region, sizeof(nSits));
        if (nSits == 0 || nSits > SIT_JOURNAL_ENTRIES) return;

        const uint8_t* pEntries = region + sizeof(uint16_t);
        for (uint16_t j = 0; j < nSits; ++j) {
            const size_t entryEnd = sizeof(uint16_t) + static_cast<size_t>(j + 1U) * SIT_JOURNAL_ENTRY_SIZE;
            if (entryEnd > regionSize) break;
            uint32_t segno = 0;
            F2fsSitEntry se{};
            std::memcpy(&segno, pEntries + static_cast<size_t>(j) * SIT_JOURNAL_ENTRY_SIZE, sizeof(segno));
            std::memcpy(&se, pEntries + static_cast<size_t>(j) * SIT_JOURNAL_ENTRY_SIZE + sizeof(segno), sizeof(se));
            if (segno < mainSegs) {
                outJournal[segno] = se;
            }
        }
    }

    void LoadSitJournalFromCpLocked(const F2fsSuperBlock& sb, const F2fsCheckpoint& cp, uint32_t cpBlkAddr,
                                    std::unordered_map<uint32_t, F2fsSitEntry>& outJournal) {
        outJournal.clear();
        const uint32_t bs = 1U << sb.log_blocksize;
        if (bs != F2FS_BLKSIZE) return;

        const uint32_t blksPerSeg = 1U << sb.log_blocks_per_seg;
        if (cp.cp_pack_total_block_count < 2U || cp.cp_pack_total_block_count > blksPerSeg) return;

        const uint32_t startSum = cp.cp_pack_start_sum;
        const uint32_t endSum = cp.cp_pack_total_block_count - 1U;
        if (startSum == 0 || startSum >= endSum) return;

        std::vector<uint8_t> blockBuf(bs, 0);
        if (cp.ckpt_flags & CP_COMPACT_SUM_FLAG) {
            const uint64_t firstSumBlk = static_cast<uint64_t>(cpBlkAddr) + startSum;
            if (firstSumBlk >= sb.block_count) return;
            if (!ReadBytesLocked(firstSumBlk * bs, bs, blockBuf.data())) return;
            ParseSitJournalRegion(blockBuf.data() + SUM_JOURNAL_SIZE, SUM_JOURNAL_SIZE,
                                  sb.segment_count_main, outJournal);
        } else {
            if (startSum + 2U >= endSum) return;
            const uint64_t coldSumBlk = static_cast<uint64_t>(cpBlkAddr) + startSum + 2U;
            if (coldSumBlk >= sb.block_count) return;
            if (!ReadBytesLocked(coldSumBlk * bs, bs, blockBuf.data())) return;
            constexpr size_t journalOffset = 3584U;
            constexpr size_t footerOffset = F2FS_BLKSIZE - 5U;
            if (blockBuf[footerOffset] == SUM_TYPE_DATA) {
                ParseSitJournalRegion(blockBuf.data() + journalOffset, footerOffset - journalOffset,
                                      sb.segment_count_main, outJournal);
            }
        }
    }

    bool LoadSitTableFromDiskLocked(const F2fsSuperBlock& sb, const std::vector<uint8_t>& sitBitmap,
                                    std::vector<F2fsSitEntry>& outSit) {
        outSit.assign(sb.segment_count_main, F2fsSitEntry{});
        if (sb.segment_count_main == 0) return true;

        const uint32_t sitBlocksCount = (sb.segment_count_main + SIT_ENTRY_PER_BLOCK - 1U) / SIT_ENTRY_PER_BLOCK;
        const uint32_t blksPerSeg = 1U << sb.log_blocks_per_seg;
        const uint64_t sitAreaEnd = static_cast<uint64_t>(sb.sit_blkaddr) +
                                    static_cast<uint64_t>(sb.segment_count_sit) * blksPerSeg;

        for (uint32_t b = 0; b < sitBlocksCount; ++b) {
            const uint32_t sitBlkAddr = CalculateSitBlockAddrFor(sb, sitBitmap, b);
            if (sitBlkAddr < sb.sit_blkaddr || static_cast<uint64_t>(sitBlkAddr) >= sitAreaEnd ||
                !IsValidBlockAddr(sitBlkAddr)) {
                return false;
            }
            F2fsSitBlock sitBlk{};
            if (!ReadBlockLocked(sitBlkAddr, &sitBlk)) {
                return false;
            }
            const uint32_t segBase = b * SIT_ENTRY_PER_BLOCK;
            const uint32_t count = std::min<uint32_t>(SIT_ENTRY_PER_BLOCK, sb.segment_count_main - segBase);
            for (uint32_t i = 0; i < count; ++i) {
                outSit[segBase + i] = sitBlk.entries[i];
            }
        }
        return true;
    }

    bool LoadSuperBlockLocked() {
        F2fsSuperBlock cand{};
        bool sbOk = false;
        usedBackupSb_ = false;

        if (ReadBytesLocked(F2FS_SUPER_OFFSET, sizeof(F2fsSuperBlock), &cand) &&
            ValidateSuperBlockStruct(cand)) {
            sb_ = cand;
            sbOk = true;
        } else if (ReadBytesLocked(F2FS_SUPER_OFFSET2, sizeof(F2fsSuperBlock), &cand) &&
                   ValidateSuperBlockStruct(cand)) {
            sb_ = cand;
            sbOk = true;
            usedBackupSb_ = true;
        }

        if (!sbOk) return false;

        blockSize_ = 1U << sb_.log_blocksize;
        totalBlocks_ = sb_.block_count;
        const uint32_t sbRootIno = sb_.root_ino;
        rootIno_ = (sbRootIno != 0) ? sbRootIno : F2FS_ROOT_INO;

        if (totalBytes_ == 0) {
            totalBytes_ = totalBlocks_ * static_cast<uint64_t>(blockSize_);
        }

        uint16_t volNameBuf[512]{};
        std::memcpy(volNameBuf, sb_.volume_name, sizeof(volNameBuf));
        label_ = DecodeUtf16LeToUtf8(volNameBuf, 512);
        if (label_.empty()) label_ = "Flash Storage";

        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        F2fsCheckpoint cp0{};
        F2fsCheckpoint cp1{};
        const bool cp0Valid = ValidateCheckpointPackLocked(sb_, sb_.cp_blkaddr, blksPerSeg, cp0);
        const bool cp1Valid = ValidateCheckpointPackLocked(sb_, sb_.cp_blkaddr + blksPerSeg, blksPerSeg, cp1);

        if (!cp0Valid && !cp1Valid) {
            return false;
        } else if (cp0Valid && cp1Valid) {
            if (cp1.checkpoint_ver > cp0.checkpoint_ver) {
                cp_ = cp1;
                activeCpSlot_ = 1U;
                activeCpBlkAddr_ = sb_.cp_blkaddr + blksPerSeg;
            } else {
                cp_ = cp0;
                activeCpSlot_ = 0U;
                activeCpBlkAddr_ = sb_.cp_blkaddr;
            }
        } else if (cp1Valid) {
            cp_ = cp1;
            activeCpSlot_ = 1U;
            activeCpBlkAddr_ = sb_.cp_blkaddr + blksPerSeg;
        } else {
            cp_ = cp0;
            activeCpSlot_ = 0U;
            activeCpBlkAddr_ = sb_.cp_blkaddr;
        }

        LoadBitmapsFromCpLocked(sb_, cp_, activeCpBlkAddr_, sitBitmap_, natBitmap_);
        LoadNatJournalFromCpLocked(sb_, cp_, activeCpBlkAddr_, natJournalCache_);
        LoadSitJournalFromCpLocked(sb_, cp_, activeCpBlkAddr_, sitJournalCache_);

        // Ensure bitmap vectors are sized to at least logical SIT/NAT block coverage
        const uint32_t logicalSitBlocks = (sb_.segment_count_sit / 2U) * blksPerSeg;
        const uint32_t logicalNatBlocks = (sb_.segment_count_nat / 2U) * blksPerSeg;
        const size_t minSitBytes = std::max<size_t>(64U, (static_cast<size_t>(logicalSitBlocks) + 7U) / 8U);
        const size_t minNatBytes = std::max<size_t>(64U, (static_cast<size_t>(logicalNatBlocks) + 7U) / 8U);
        if (sitBitmap_.size() < minSitBytes) sitBitmap_.resize(minSitBytes, 0);
        if (natBitmap_.size() < minNatBytes) natBitmap_.resize(minNatBytes, 0);

        // Reload SIT directly from disk and overlay active CP SIT journal
        if (!LoadSitTableFromDiskLocked(sb_, sitBitmap_, committedSit_)) {
            committedSit_.assign(sb_.segment_count_main, F2fsSitEntry{});
        }
        for (const auto& kv : sitJournalCache_) {
            if (kv.first < committedSit_.size()) {
                committedSit_[kv.first] = kv.second;
            }
        }
        workingSit_ = committedSit_;
        committedCp_ = cp_;

        isOpen_ = true;
        return true;
    }

    // ========================================================================
    // NAT & Node Resolution (Reads Directly from IBlockDevice)
    // ========================================================================

    bool ResolveNatEntryFromDiskLocked(const F2fsSuperBlock& sb,
                                       const std::vector<uint8_t>& natBitmap,
                                       const std::unordered_map<uint32_t, F2fsNatEntry>& natJournal,
                                       uint32_t nid,
                                       F2fsNatEntry& outEntry,
                                       bool checkPending) {
        outEntry = F2fsNatEntry{};
        if (nid == 0) return false;

        if (checkPending) {
            auto pit = pendingNatEntries_.find(nid);
            if (pit != pendingNatEntries_.end()) {
                outEntry = pit->second;
                return IsValidBlockAddr(outEntry.block_addr);
            }
        }

        auto jit = natJournal.find(nid);
        if (jit != natJournal.end()) {
            outEntry = jit->second;
            return IsValidBlockAddr(outEntry.block_addr);
        }

        const uint32_t blockOff = nid / NAT_ENTRY_PER_BLOCK;
        const uint32_t entryIndex = nid % NAT_ENTRY_PER_BLOCK;

        const uint32_t logBlocksPerSeg = sb.log_blocks_per_seg;
        if (logBlocksPerSeg == 0 || logBlocksPerSeg >= 30) return false;
        const uint32_t blocksPerSeg = 1U << logBlocksPerSeg;

        const uint64_t natAreaBlocks = static_cast<uint64_t>(sb.segment_count_nat) * blocksPerSeg;
        const uint64_t maxLogicalNatBlocks = static_cast<uint64_t>(sb.segment_count_nat / 2U) * blocksPerSeg;
        if (maxLogicalNatBlocks == 0 || blockOff >= maxLogicalNatBlocks) {
            return false;
        }

        const uint32_t natBlk = CalculateNatBlockAddrFor(sb, natBitmap, blockOff);
        if (natBlk < sb.nat_blkaddr ||
            static_cast<uint64_t>(natBlk) >= static_cast<uint64_t>(sb.nat_blkaddr) + natAreaBlocks ||
            !IsValidBlockAddr(natBlk)) {
            return false;
        }

        const uint32_t bs = 1U << sb.log_blocksize;
        const uint64_t natOffset = static_cast<uint64_t>(natBlk) * bs +
                                   static_cast<uint64_t>(entryIndex) * sizeof(F2fsNatEntry);
        if (ReadBytesLocked(natOffset, sizeof(F2fsNatEntry), &outEntry) &&
            IsValidBlockAddr(outEntry.block_addr)) {
            return true;
        }

        return false;
    }

    bool ResolveNodeBlockLocked(uint32_t nid, uint32_t& outBlkAddr) {
        outBlkAddr = 0;
        if (!isOpen_ || nid == 0) return false;

        F2fsNatEntry ne{};
        if (ResolveNatEntryFromDiskLocked(sb_, natBitmap_, natJournalCache_, nid, ne, true)) {
            outBlkAddr = ne.block_addr;
            return true;
        }

        // Legacy fallback for root inode if omitted from NAT on minimal external images
        if (nid == rootIno_ && pendingNatEntries_.find(nid) == pendingNatEntries_.end() &&
            IsValidBlockAddr(sb_.main_blkaddr)) {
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
        if (!ReadBlockLocked(blkAddr, &outNode)) {
            return false;
        }
        return VerifyNodeChecksum(outNode);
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

        // Level 0: Direct block addresses inside inode
        if (logicalBlock < layout.addrPerInode) {
            outPhysicalBlock = inode.i_addr[layout.extraSlots + logicalBlock];
            return true;
        }

        uint32_t b = logicalBlock - layout.addrPerInode;

        // Level 1: Direct node 0 (inode.i_nid[0])
        if (b < ADDRS_PER_BLOCK) {
            const uint32_t nid = inode.i_nid[0];
            if (nid == 0) return true;
            F2fsNode node{};
            if (!ReadNodeLocked(nid, node)) return false;
            outPhysicalBlock = node.dn.addr[b];
            return true;
        }
        b -= ADDRS_PER_BLOCK;

        // Level 1: Direct node 1 (inode.i_nid[1])
        if (b < ADDRS_PER_BLOCK) {
            const uint32_t nid = inode.i_nid[1];
            if (nid == 0) return true;
            F2fsNode node{};
            if (!ReadNodeLocked(nid, node)) return false;
            outPhysicalBlock = node.dn.addr[b];
            return true;
        }
        b -= ADDRS_PER_BLOCK;

        // Level 2: Indirect node 0 (inode.i_nid[2])
        constexpr uint64_t indirectBlks = static_cast<uint64_t>(ADDRS_PER_BLOCK) * NIDS_PER_BLOCK;
        if (static_cast<uint64_t>(b) < indirectBlks) {
            const uint32_t indNid = inode.i_nid[2];
            if (indNid == 0) return true;
            F2fsNode indNode{};
            if (!ReadNodeLocked(indNid, indNode)) return false;

            const uint32_t dnodeIdx = b / ADDRS_PER_BLOCK;
            const uint32_t ofsInDnode = b % ADDRS_PER_BLOCK;
            const uint32_t dirNid = indNode.in.nid[dnodeIdx];
            if (dirNid == 0) return true;

            F2fsNode dirNode{};
            if (!ReadNodeLocked(dirNid, dirNode)) return false;
            outPhysicalBlock = dirNode.dn.addr[ofsInDnode];
            return true;
        }
        b -= static_cast<uint32_t>(indirectBlks);

        // Level 2: Indirect node 1 (inode.i_nid[3])
        if (static_cast<uint64_t>(b) < indirectBlks) {
            const uint32_t indNid = inode.i_nid[3];
            if (indNid == 0) return true;
            F2fsNode indNode{};
            if (!ReadNodeLocked(indNid, indNode)) return false;

            const uint32_t dnodeIdx = b / ADDRS_PER_BLOCK;
            const uint32_t ofsInDnode = b % ADDRS_PER_BLOCK;
            const uint32_t dirNid = indNode.in.nid[dnodeIdx];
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
            const uint32_t dindNid = inode.i_nid[4];
            if (dindNid == 0) return true;
            F2fsNode dindNode{};
            if (!ReadNodeLocked(dindNid, dindNode)) return false;

            const uint32_t indIdx = static_cast<uint32_t>(b / indirectBlks);
            const uint32_t rem = static_cast<uint32_t>(b % indirectBlks);
            const uint32_t indNid = dindNode.in.nid[indIdx];
            if (indNid == 0) return true;

            F2fsNode indNode{};
            if (!ReadNodeLocked(indNid, indNode)) return false;

            const uint32_t dnodeIdx = rem / ADDRS_PER_BLOCK;
            const uint32_t ofsInDnode = rem % ADDRS_PER_BLOCK;
            const uint32_t dirNid = indNode.in.nid[dnodeIdx];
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
            const uint32_t byteIdx = i / 8U;
            const uint8_t bitMask = static_cast<uint8_t>(1U << (i % 8U));
            if (byteIdx < bitmapSize && (bitmap[byteIdx] & bitMask)) {
                F2fsDirEntry de{};
                std::memcpy(&de, &dentries[i], sizeof(de));
                const uint16_t nameLen = de.name_len;
                const uint32_t entryIno = de.ino;
                const uint8_t fileType = de.file_type;
                if (nameLen > 0 && nameLen <= F2FS_NAME_LEN && entryIno != 0) {
                    const uint32_t slotsNeeded = (nameLen + F2FS_SLOT_LEN - 1U) / F2FS_SLOT_LEN;
                    if (slotsNeeded == 0 || i + slotsNeeded > nrDentry) {
                        break;
                    }
                    std::string name;
                    name.reserve(nameLen);
                    for (uint32_t s = 0; s < slotsNeeded; ++s) {
                        const size_t copyBytes = std::min<size_t>(
                            F2FS_SLOT_LEN, static_cast<size_t>(nameLen) - name.size());
                        name.append(reinterpret_cast<const char*>(filenames[i + s]), copyBytes);
                    }
                    if (name != "." && name != "..") {
                        outEntries.push_back({entryIno, std::move(name), fileType});
                    }
                    if (slotsNeeded > 1U) {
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
        const uint32_t rawPino = node.inode.i_pino;
        const uint32_t pino = (rawPino != 0) ? rawPino : dirIno;
        outEntries.push_back({pino, "..", F2FS_FT_DIR});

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

        uint64_t totalDirBlocks64 = BlocksForBytes(node.inode.i_size, blockSize_);
        if (totalDirBlocks64 == 0) totalDirBlocks64 = 1;
        const uint32_t totalDirBlocks = static_cast<uint32_t>(std::min<uint64_t>(totalDirBlocks64, MAX_DIR_BLOCKS));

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

        const uint64_t fileSize = inode.i_size;
        if (fileOffset >= fileSize) return true;

        const uint64_t avail64 = std::min<uint64_t>(static_cast<uint64_t>(size), fileSize - fileOffset);
        if (avail64 > MAX_SINGLE_READ_SIZE) return false;
        const size_t bytesToRead = static_cast<size_t>(avail64);
        outData.resize(bytesToRead);
        if (bytesToRead == 0) return true;

        if (inode.i_inline & F2FS_INLINE_DATA) {
            F2fsInodeLayout layout{};
            if (!ComputeInodeLayout(inode, sb_.feature, layout)) {
                return false;
            }
            const uint8_t* pInline = reinterpret_cast<const uint8_t*>(inode.i_addr) + layout.inlineOffsetBytes;
            if (fileOffset < layout.maxInlineBytes) {
                const size_t avail = std::min<size_t>(
                    bytesToRead, layout.maxInlineBytes - static_cast<size_t>(fileOffset));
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
            const uint64_t logicalBlock64 = curOffset / blockSize_;
            if (logicalBlock64 > (std::numeric_limits<uint32_t>::max)()) {
                return false;
            }
            const uint32_t logicalBlock = static_cast<uint32_t>(logicalBlock64);
            const uint32_t blockOffset = static_cast<uint32_t>(curOffset % blockSize_);
            const uint32_t chunk = static_cast<uint32_t>(
                std::min<uint64_t>(blockSize_ - blockOffset, bytesToRead - bytesDone));

            uint32_t physicalBlock = 0;
            if (!ResolveDataBlockLocked(inode, logicalBlock, physicalBlock)) {
                return false;
            }

            if (physicalBlock == NULL_ADDR || physicalBlock == NEW_ADDR) {
                std::memset(outData.data() + bytesDone, 0, chunk);
            } else if (physicalBlock == COMPRESS_ADDR || static_cast<uint64_t>(physicalBlock) >= totalBlocks_) {
                return false;
            } else {
                const uint64_t diskOffset = (static_cast<uint64_t>(physicalBlock) * blockSize_) + blockOffset;
                if (!ReadBytesLocked(diskOffset, chunk, outData.data() + bytesDone)) {
                    return false;
                }
            }

            bytesDone += chunk;
            curOffset += chunk;
        }

        return true;
    }

    static std::vector<std::string> SplitPath(const std::string& path) {
        std::vector<std::string> parts;
        std::string cur;
        for (char c : path) {
            if (c == '/' || c == '\\') {
                if (!cur.empty()) {
                    if (cur != ".") parts.push_back(cur);
                    cur.clear();
                }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty() && cur != ".") parts.push_back(cur);
        return parts;
    }

    bool ResolvePathLocked(const std::string& path, uint32_t& outIno) {
        if (!isOpen_) return false;
        const auto parts = SplitPath(path);
        if (parts.empty()) {
            outIno = rootIno_;
            return true;
        }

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

    bool ResolveParentPathLocked(const std::string& path, uint32_t& outParentIno, std::string& outName) {
        if (!isOpen_) return false;
        const auto parts = SplitPath(path);
        if (parts.empty()) return false;

        outName = parts.back();
        if (outName.empty() || outName.size() > F2FS_NAME_LEN || outName == "." || outName == "..") {
            return false;
        }

        uint32_t currentIno = rootIno_;
        for (size_t i = 0; i + 1 < parts.size(); ++i) {
            std::vector<F2fsDirEntryInfo> entries;
            if (!ReadDirectoryLocked(currentIno, entries)) return false;
            bool found = false;
            for (const auto& e : entries) {
                if (e.name == parts[i] && e.fileType == F2FS_FT_DIR) {
                    currentIno = e.inodeNumber;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }

        outParentIno = currentIno;
        return true;
    }

    // ========================================================================
    // Log-Structured CoW Allocator, SIT/SSA Tracking, & Ping-Pong Checkpointing
    // ========================================================================

    struct TxGuard {
        F2fsEngine* self;
        bool active{false};
        bool committed{false};

        explicit TxGuard(F2fsEngine* e) : self(e) {
            if (!self->inTransaction_) {
                self->BeginTransactionLocked();
                active = true;
            }
        }
        ~TxGuard() {
            if (active && !committed) {
                self->RollbackTransactionLocked();
            }
        }
        void markCommitted() noexcept { committed = true; }
    };

    void BeginTransactionLocked() {
        inTransaction_ = true;
        workingSit_ = committedSit_;
        cp_ = committedCp_;
        pendingNatEntries_.clear();
        dirtySitBlocks_.clear();
        dirtySsaSegs_.clear();
    }

    void RollbackTransactionLocked() {
        workingSit_ = committedSit_;
        cp_ = committedCp_;
        pendingNatEntries_.clear();
        dirtySitBlocks_.clear();
        dirtySsaSegs_.clear();
        inTransaction_ = false;
    }

    bool IsBlockCommittedLocked(uint32_t blkAddr) const noexcept {
        if (!IsValidMainBlockAddr(sb_, blkAddr)) return false;
        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        const uint32_t rel = blkAddr - sb_.main_blkaddr;
        const uint32_t segno = rel / blksPerSeg;
        const uint32_t blkoff = rel % blksPerSeg;
        if (segno >= committedSit_.size()) return false;
        return TestBitMsb(committedSit_[segno].valid_map, SIT_VBLOCK_MAP_SIZE, blkoff);
    }

    bool IsBlockFreeForAllocLocked(uint32_t segno, uint32_t blkoff) const noexcept {
        if (segno >= workingSit_.size() || segno >= committedSit_.size()) return false;
        return !TestBitMsb(workingSit_[segno].valid_map, SIT_VBLOCK_MAP_SIZE, blkoff) &&
               !TestBitMsb(committedSit_[segno].valid_map, SIT_VBLOCK_MAP_SIZE, blkoff);
    }

    bool AllocMainBlockLocked(bool isNode, uint32_t ownerNid, uint8_t version, uint16_t ofsInNode,
                              uint32_t& outBlkAddr) {
        outBlkAddr = 0;
        const uint32_t mainSegs = sb_.segment_count_main;
        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        if (mainSegs == 0 || workingSit_.size() != mainSegs) return false;

        const uint8_t segType = isNode ? CURSEG_HOT_NODE : CURSEG_HOT_DATA;
        const uint8_t sumType = isNode ? SUM_TYPE_NODE : SUM_TYPE_DATA;
        const uint32_t nodeSeg0 = cp_.cur_node_segno[0];
        const uint32_t dataSeg0 = cp_.cur_data_segno[0];
        const uint16_t nodeOff0 = cp_.cur_node_blkoff[0];
        const uint16_t dataOff0 = cp_.cur_data_blkoff[0];
        const uint32_t curSeg = isNode ? nodeSeg0 : dataSeg0;
        const uint16_t curOff = isNode ? nodeOff0 : dataOff0;
        const uint32_t otherSeg = isNode ? dataSeg0 : nodeSeg0;

        auto segTypeMatches = [&](uint32_t s) -> bool {
            const bool emptyBoth = (GetSitValidCount(workingSit_[s]) == 0 && GetSitValidCount(committedSit_[s]) == 0);
            if (emptyBoth) return true;
            const uint8_t existingType = (GetSitValidCount(committedSit_[s]) > 0)
                                             ? GetSitSegType(committedSit_[s])
                                             : GetSitSegType(workingSit_[s]);
            return IsNodeSegType(existingType) == isNode;
        };

        uint32_t chosenSeg = mainSegs;
        uint32_t chosenOff = blksPerSeg;
        bool freshEmptySeg = false;

        // 1. Sequential append in current active segment
        if (curSeg < mainSegs && segTypeMatches(curSeg)) {
            for (uint32_t o = curOff; o < blksPerSeg; ++o) {
                if (IsBlockFreeForAllocLocked(curSeg, o)) {
                    chosenSeg = curSeg;
                    chosenOff = o;
                    freshEmptySeg = (GetSitValidCount(workingSit_[curSeg]) == 0 &&
                                     GetSitValidCount(committedSit_[curSeg]) == 0);
                    break;
                }
            }
        }

        // 2. Pick a completely free segment (empty in BOTH workingSit_ and committedSit_)
        const uint32_t baseSeg = (curSeg < mainSegs) ? curSeg : 0U;
        if (chosenSeg == mainSegs) {
            for (uint32_t pass = 0; pass < 2 && chosenSeg == mainSegs; ++pass) {
                for (uint32_t i = 0; i < mainSegs; ++i) {
                    const uint32_t s = (baseSeg + 1U + i) % mainSegs;
                    if (pass == 0 && (s == otherSeg || IsActiveCurseg(cp_, s))) continue;
                    if (GetSitValidCount(workingSit_[s]) == 0 && GetSitValidCount(committedSit_[s]) == 0) {
                        chosenSeg = s;
                        chosenOff = 0;
                        freshEmptySeg = true;
                        break;
                    }
                }
            }
        }

        // 3. Threaded logging (SSR): reuse freed slots in existing same-type segments
        if (chosenSeg == mainSegs) {
            for (uint32_t i = 0; i < mainSegs && chosenSeg == mainSegs; ++i) {
                const uint32_t s = (baseSeg + i) % mainSegs;
                if (!segTypeMatches(s)) continue;
                for (uint32_t o = 0; o < blksPerSeg; ++o) {
                    if (IsBlockFreeForAllocLocked(s, o)) {
                        chosenSeg = s;
                        chosenOff = o;
                        break;
                    }
                }
            }
        }

        if (chosenSeg >= mainSegs || chosenOff >= blksPerSeg) {
            return false; // No space left on device
        }

        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        auto& se = workingSit_[chosenSeg];
        const uint16_t prevCount = GetSitValidCount(se);
        SetBitMsb(se.valid_map, SIT_VBLOCK_MAP_SIZE, chosenOff);
        SetSitVblocks(se, segType, static_cast<uint16_t>(prevCount + 1U));
        se.mtime = nowSec;
        dirtySitBlocks_.insert(chosenSeg / SIT_ENTRY_PER_BLOCK);

        // Load or initialize SSA summary block for chosenSeg
        auto ssaIt = dirtySsaSegs_.find(chosenSeg);
        if (ssaIt == dirtySsaSegs_.end()) {
            F2fsSummaryBlock ssaBlk{};
            if (!freshEmptySeg && chosenSeg < sb_.segment_count_ssa * blksPerSeg) {
                ReadBlockLocked(sb_.ssa_blkaddr + chosenSeg, &ssaBlk);
            }
            ssaBlk.footer.entry_type = sumType;
            ssaIt = dirtySsaSegs_.emplace(chosenSeg, ssaBlk).first;
        }
        ssaIt->second.entries[chosenOff] = F2fsSummary{ownerNid, version, ofsInNode};
        ssaIt->second.footer.entry_type = sumType;

        if (isNode) {
            cp_.cur_node_segno[0] = chosenSeg;
            cp_.cur_node_blkoff[0] = static_cast<uint16_t>(chosenOff + 1U);
        } else {
            cp_.cur_data_segno[0] = chosenSeg;
            cp_.cur_data_blkoff[0] = static_cast<uint16_t>(chosenOff + 1U);
        }
        cp_.valid_block_count++;
        outBlkAddr = sb_.main_blkaddr + chosenSeg * blksPerSeg + chosenOff;
        return true;
    }

    void FreeMainBlockLocked(uint32_t blkAddr) {
        if (!IsValidMainBlockAddr(sb_, blkAddr)) return;
        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        const uint32_t rel = blkAddr - sb_.main_blkaddr;
        const uint32_t segno = rel / blksPerSeg;
        const uint32_t blkoff = rel % blksPerSeg;
        if (segno >= workingSit_.size()) return;

        auto& se = workingSit_[segno];
        if (TestBitMsb(se.valid_map, SIT_VBLOCK_MAP_SIZE, blkoff)) {
            ClearBitMsb(se.valid_map, SIT_VBLOCK_MAP_SIZE, blkoff);
            const uint16_t cnt = GetSitValidCount(se);
            const uint8_t stype = GetSitSegType(se);
            SetSitVblocks(se, stype, (cnt > 0) ? static_cast<uint16_t>(cnt - 1U) : 0U);
            se.mtime = static_cast<uint64_t>(std::time(nullptr));
            dirtySitBlocks_.insert(segno / SIT_ENTRY_PER_BLOCK);
            if (cp_.valid_block_count > 0) cp_.valid_block_count--;
        }
    }

    bool IsNidUsedLocked(uint32_t nid) {
        if (nid < 4U) return true;
        auto pit = pendingNatEntries_.find(nid);
        if (pit != pendingNatEntries_.end()) {
            // Do not reuse a NID touched in the same uncommitted transaction
            return true;
        }
        F2fsNatEntry ne{};
        if (ResolveNatEntryFromDiskLocked(sb_, natBitmap_, natJournalCache_, nid, ne, false)) {
            return true;
        }
        return false;
    }

    bool AllocNidLocked(uint32_t& outNid) {
        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;
        const uint64_t logicalNatBlocks = static_cast<uint64_t>(sb_.segment_count_nat / 2U) * blksPerSeg;
        const uint64_t maxNids64 = std::min<uint64_t>(logicalNatBlocks * NAT_ENTRY_PER_BLOCK, 0x00FFFFFFULL);
        if (maxNids64 <= 4ULL) return false;
        const uint32_t maxNids = static_cast<uint32_t>(maxNids64);

        const uint32_t cpNextNid = cp_.next_free_nid;
        uint32_t start = std::max<uint32_t>(cpNextNid, 4U);
        if (start >= maxNids) start = 4U;

        for (uint32_t cand = start; cand < maxNids; ++cand) {
            if (!IsNidUsedLocked(cand)) {
                outNid = cand;
                cp_.next_free_nid = (cand + 1U < maxNids) ? (cand + 1U) : 4U;
                return true;
            }
        }
        for (uint32_t cand = 4U; cand < start; ++cand) {
            if (!IsNidUsedLocked(cand)) {
                outNid = cand;
                cp_.next_free_nid = (cand + 1U < maxNids) ? (cand + 1U) : 4U;
                return true;
            }
        }
        return false;
    }

    bool WriteNodeCowLocked(uint32_t nid, F2fsNode& node, bool isNewInode) {
        F2fsNatEntry prevNat{};
        const bool hadExisting = ResolveNatEntryFromDiskLocked(
            sb_, natBitmap_, natJournalCache_, nid, prevNat, true);
        const uint32_t prevBlk = prevNat.block_addr;
        const uint32_t oldBlk = hadExisting ? prevBlk : NULL_ADDR;
        const uint8_t ver = prevNat.version;

        uint32_t targetBlk = NULL_ADDR;
        if (IsValidMainBlockAddr(sb_, oldBlk) && !IsBlockCommittedLocked(oldBlk)) {
            // Freshly allocated within THIS uncommitted transaction: safe to update in-place
            targetBlk = oldBlk;
        } else {
            // Brand-new node or old block belongs to committed checkpoint: strict CoW allocation!
            if (!AllocMainBlockLocked(true, nid, ver, 0, targetBlk)) {
                return false;
            }
            if (IsValidMainBlockAddr(sb_, oldBlk)) {
                FreeMainBlockLocked(oldBlk);
            }
        }

        node.footer.nid = nid;
        node.footer.cp_ver = cp_.checkpoint_ver + 1ULL;
        StampNodeChecksum(node);

        if (!WriteBlockLocked(targetBlk, &node)) {
            return false;
        }

        pendingNatEntries_[nid] = F2fsNatEntry{ver, node.footer.ino, targetBlk};
        if (!hadExisting) {
            cp_.valid_node_count++;
            if (isNewInode) cp_.valid_inode_count++;
        }
        return true;
    }

    void FreeNodeLocked(uint32_t nid, bool isInode) {
        F2fsNatEntry prevNat{};
        if (!ResolveNatEntryFromDiskLocked(sb_, natBitmap_, natJournalCache_, nid, prevNat, true)) {
            return;
        }
        if (IsValidMainBlockAddr(sb_, prevNat.block_addr)) {
            FreeMainBlockLocked(prevNat.block_addr);
        }
        pendingNatEntries_[nid] = F2fsNatEntry{static_cast<uint8_t>(prevNat.version + 1U), 0U, NULL_ADDR};
        if (cp_.valid_node_count > 0) cp_.valid_node_count--;
        if (isInode && cp_.valid_inode_count > 0) cp_.valid_inode_count--;
    }

    bool WriteDataBlockCowLocked(uint32_t oldBlk, uint32_t ownerNid, uint16_t ofsInNode,
                                 const void* data, uint32_t& outNewBlk) {
        if (IsValidMainBlockAddr(sb_, oldBlk) && !IsBlockCommittedLocked(oldBlk)) {
            outNewBlk = oldBlk;
            return WriteBlockLocked(outNewBlk, data);
        }
        if (!AllocMainBlockLocked(false, ownerNid, 0, ofsInNode, outNewBlk)) {
            return false;
        }
        if (!WriteBlockLocked(outNewBlk, data)) {
            FreeMainBlockLocked(outNewBlk);
            return false;
        }
        if (IsValidMainBlockAddr(sb_, oldBlk)) {
            FreeMainBlockLocked(oldBlk);
        }
        return true;
    }

    // Atomic Dual-Checkpoint Ping-Pong Commit (Shadow NAT + Shadow SIT + SSA + Alternate CP Pack)
    bool SyncCheckpointLocked() {
        if (!isOpen_ || !dev_ || readOnly_) return false;

        const uint32_t blksPerSeg = 1U << sb_.log_blocks_per_seg;

        // Fold any external NAT/SIT journal entries before emitting a clean CP summary
        if (!natJournalCache_.empty()) {
            for (const auto& kv : natJournalCache_) {
                if (pendingNatEntries_.find(kv.first) == pendingNatEntries_.end()) {
                    pendingNatEntries_[kv.first] = kv.second;
                }
            }
        }
        if (!sitJournalCache_.empty()) {
            for (const auto& kv : sitJournalCache_) {
                dirtySitBlocks_.insert(kv.first / SIT_ENTRY_PER_BLOCK);
            }
        }

        // 1. Recompute exact valid_block_count and free_segment_count from workingSit_
        uint64_t exactValidBlks = 0;
        for (const auto& se : workingSit_) {
            exactValidBlks += GetSitValidCount(se);
        }
        cp_.valid_block_count = exactValidBlks;
        cp_.free_segment_count = CountFreeSegments(workingSit_, cp_, sb_.segment_count_main);

        // 2. Write dirty SSA blocks with F2fsCrc32
        const uint32_t maxSsaBlks = sb_.segment_count_ssa * blksPerSeg;
        for (auto& kv : dirtySsaSegs_) {
            const uint32_t segno = kv.first;
            if (segno >= maxSsaBlks) return false;
            StampSummaryChecksum(kv.second);
            if (!WriteBlockLocked(sb_.ssa_blkaddr + segno, &kv.second)) {
                return false;
            }
        }

        // 3. Write dirty NAT blocks to OPPOSITE shadow half (flipping MSB-first bit in newNatBitmap)
        std::vector<uint8_t> newNatBitmap = natBitmap_;
        std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, F2fsNatEntry>>> natByBlock;
        for (const auto& kv : pendingNatEntries_) {
            const uint32_t blkOff = kv.first / NAT_ENTRY_PER_BLOCK;
            natByBlock[blkOff].push_back(kv);
        }
        for (const auto& kv : natByBlock) {
            const uint32_t blkOff = kv.first;
            const uint32_t oldNatBlkAddr = CalculateNatBlockAddrFor(sb_, natBitmap_, blkOff);
            F2fsNatBlock natBlock{};
            if (!ReadBlockLocked(oldNatBlkAddr, &natBlock)) {
                return false;
            }
            for (const auto& item : kv.second) {
                const uint32_t idx = item.first % NAT_ENTRY_PER_BLOCK;
                natBlock.entries[idx] = item.second;
            }
            FlipBitMsb(newNatBitmap.data(), newNatBitmap.size(), blkOff);
            const uint32_t shadowNatBlkAddr = CalculateNatBlockAddrFor(sb_, newNatBitmap, blkOff);
            if (!WriteBlockLocked(shadowNatBlkAddr, &natBlock)) {
                return false;
            }
        }

        // 4. Write dirty SIT blocks to OPPOSITE shadow half (flipping MSB-first bit in newSitBitmap)
        std::vector<uint8_t> newSitBitmap = sitBitmap_;
        for (uint32_t sitBlkOff : dirtySitBlocks_) {
            F2fsSitBlock sitBlock{};
            const uint32_t segBase = sitBlkOff * SIT_ENTRY_PER_BLOCK;
            const uint32_t count = (segBase < workingSit_.size())
                                       ? std::min<uint32_t>(SIT_ENTRY_PER_BLOCK,
                                                            static_cast<uint32_t>(workingSit_.size()) - segBase)
                                       : 0U;
            for (uint32_t i = 0; i < count; ++i) {
                sitBlock.entries[i] = workingSit_[segBase + i];
            }
            FlipBitMsb(newSitBitmap.data(), newSitBitmap.size(), sitBlkOff);
            const uint32_t shadowSitBlkAddr = CalculateSitBlockAddrFor(sb_, newSitBitmap, sitBlkOff);
            if (!WriteBlockLocked(shadowSitBlkAddr, &sitBlock)) {
                return false;
            }
        }

        // 5. Flush Barrier #1: guarantee all data, nodes, SSA, shadow NAT, shadow SIT hit storage first!
        if (!dev_->flush()) return false;

        // 6. Write INACTIVE Checkpoint Pack (ping-pong Pack 0 <-> Pack 1) with monotonic checkpoint_ver!
        const uint32_t nextCpSlot = (activeCpSlot_ == 0U) ? 1U : 0U;
        const uint32_t nextCpBlkAddr = sb_.cp_blkaddr + nextCpSlot * blksPerSeg;

        if (0xC0U + newSitBitmap.size() + newNatBitmap.size() > 4092U) {
            return false;
        }

        F2fsCheckpoint nextCp = cp_;
        nextCp.checkpoint_ver = cp_.checkpoint_ver + 1ULL;
        nextCp.ckpt_flags = CP_UMOUNT_FLAG | CP_COMPACT_SUM_FLAG;
        nextCp.cp_pack_total_block_count = 6U;
        nextCp.cp_pack_start_sum = 1U;
        nextCp.sit_ver_bitmap_bytesize = static_cast<uint32_t>(newSitBitmap.size());
        nextCp.nat_ver_bitmap_bytesize = static_cast<uint32_t>(newNatBitmap.size());
        nextCp.checksum_offset = 4092U;
        nextCp.elapsed_time = static_cast<uint64_t>(std::time(nullptr));

        std::vector<uint8_t> cpBlock(blockSize_, 0);
        std::memcpy(cpBlock.data(), &nextCp, 0xC0U);
        std::memcpy(cpBlock.data() + 0xC0U, newSitBitmap.data(), newSitBitmap.size());
        std::memcpy(cpBlock.data() + 0xC0U + newSitBitmap.size(), newNatBitmap.data(), newNatBitmap.size());

        const uint32_t cpCrc = F2fsCrc32::Calculate(
            std::span<const uint8_t>(cpBlock.data(), 4092U), F2FS_SUPER_MAGIC);
        std::memcpy(cpBlock.data() + 4092U, &cpCrc, 4);

        // Write Header (+0), Clean Summary (+1..+4), and Footer (+5)
        std::vector<uint8_t> zeroSum(blockSize_, 0);
        if (!WriteBlockLocked(nextCpBlkAddr, cpBlock.data())) return false;
        for (uint32_t s = 1U; s + 1U < nextCp.cp_pack_total_block_count; ++s) {
            if (!WriteBlockLocked(nextCpBlkAddr + s, zeroSum.data())) return false;
        }
        if (!WriteBlockLocked(nextCpBlkAddr + nextCp.cp_pack_total_block_count - 1U, cpBlock.data())) {
            return false;
        }

        // 7. Flush Barrier #2: durably commit the new Checkpoint Pack!
        if (!dev_->flush()) return false;

        // 8. Advance active checkpoint state and release previous checkpoint's deferred-free blocks
        cp_ = nextCp;
        committedCp_ = nextCp;
        activeCpSlot_ = nextCpSlot;
        activeCpBlkAddr_ = nextCpBlkAddr;
        natBitmap_ = std::move(newNatBitmap);
        sitBitmap_ = std::move(newSitBitmap);
        natJournalCache_.clear();
        sitJournalCache_.clear();
        committedSit_ = workingSit_;
        pendingNatEntries_.clear();
        dirtySitBlocks_.clear();
        dirtySsaSegs_.clear();
        inTransaction_ = false;
        return true;
    }

    // ========================================================================
    // Multi-Level Node Block Setter & Tree Reclamation
    // ========================================================================

    bool UpdateDirectNodeSlotLocked(uint32_t ino, uint32_t& dnodeNid, uint32_t ofs,
                                    uint32_t newPhysBlk, uint32_t& outOldPhysBlk, int64_t& deltaNodeBlks) {
        outOldPhysBlk = NULL_ADDR;
        if (dnodeNid == 0) {
            if (newPhysBlk == NULL_ADDR) return true;
            if (!AllocNidLocked(dnodeNid)) return false;
            F2fsNode dnode{};
            dnode.footer.nid = dnodeNid;
            dnode.footer.ino = ino;
            dnode.dn.addr[ofs] = newPhysBlk;
            if (!WriteNodeCowLocked(dnodeNid, dnode, false)) return false;
            deltaNodeBlks += 1;
            return true;
        }

        F2fsNode dnode{};
        if (!ReadNodeLocked(dnodeNid, dnode)) return false;
        outOldPhysBlk = dnode.dn.addr[ofs];
        if (outOldPhysBlk == newPhysBlk) return true;
        dnode.dn.addr[ofs] = newPhysBlk;

        if (newPhysBlk == NULL_ADDR) {
            bool anyNonZero = false;
            for (uint32_t i = 0; i < ADDRS_PER_BLOCK; ++i) {
                if (dnode.dn.addr[i] != NULL_ADDR) {
                    anyNonZero = true;
                    break;
                }
            }
            if (!anyNonZero) {
                FreeNodeLocked(dnodeNid, false);
                dnodeNid = 0;
                deltaNodeBlks -= 1;
                return true;
            }
        }

        return WriteNodeCowLocked(dnodeNid, dnode, false);
    }

    bool UpdateIndirectNodeSlotLocked(uint32_t ino, uint32_t& indNid, uint32_t subBlock,
                                      uint32_t newPhysBlk, uint32_t& outOldPhysBlk, int64_t& deltaNodeBlks) {
        outOldPhysBlk = NULL_ADDR;
        const uint32_t dnodeIdx = subBlock / ADDRS_PER_BLOCK;
        const uint32_t ofs = subBlock % ADDRS_PER_BLOCK;
        if (dnodeIdx >= NIDS_PER_BLOCK) return false;

        bool newlyCreated = false;
        F2fsNode indNode{};
        if (indNid == 0) {
            if (newPhysBlk == NULL_ADDR) return true;
            if (!AllocNidLocked(indNid)) return false;
            indNode.footer.nid = indNid;
            indNode.footer.ino = ino;
            newlyCreated = true;
            deltaNodeBlks += 1;
        } else {
            if (!ReadNodeLocked(indNid, indNode)) return false;
        }

        uint32_t childDnodeNid = indNode.in.nid[dnodeIdx];
        const uint32_t prevChild = childDnodeNid;
        if (!UpdateDirectNodeSlotLocked(ino, childDnodeNid, ofs, newPhysBlk, outOldPhysBlk, deltaNodeBlks)) {
            return false;
        }

        if (newlyCreated || childDnodeNid != prevChild) {
            indNode.in.nid[dnodeIdx] = childDnodeNid;
            if (newPhysBlk == NULL_ADDR) {
                bool anyNonZero = false;
                for (uint32_t i = 0; i < NIDS_PER_BLOCK; ++i) {
                    if (indNode.in.nid[i] != 0U) {
                        anyNonZero = true;
                        break;
                    }
                }
                if (!anyNonZero) {
                    if (!newlyCreated) {
                        FreeNodeLocked(indNid, false);
                    }
                    indNid = 0;
                    deltaNodeBlks -= 1;
                    return true;
                }
            }
            if (!WriteNodeCowLocked(indNid, indNode, false)) return false;
        }
        return true;
    }

    bool SetDataBlockLocked(F2fsNode& inodeNode, uint32_t ino, uint32_t logicalBlock,
                            uint32_t newPhysBlk, uint32_t& outOldPhysBlk, int64_t& deltaNodeBlks) {
        outOldPhysBlk = NULL_ADDR;
        deltaNodeBlks = 0;

        F2fsInodeLayout layout{};
        if (!ComputeInodeLayout(inodeNode.inode, sb_.feature, layout)) return false;

        // Level 0: Direct in inode
        if (logicalBlock < layout.addrPerInode) {
            outOldPhysBlk = inodeNode.inode.i_addr[layout.extraSlots + logicalBlock];
            inodeNode.inode.i_addr[layout.extraSlots + logicalBlock] = newPhysBlk;
            return true;
        }

        uint32_t b = logicalBlock - layout.addrPerInode;

        // Level 1: Direct node 0 & 1
        if (b < ADDRS_PER_BLOCK) {
            uint32_t nid = inodeNode.inode.i_nid[0];
            bool ok = UpdateDirectNodeSlotLocked(ino, nid, b, newPhysBlk, outOldPhysBlk, deltaNodeBlks);
            inodeNode.inode.i_nid[0] = nid;
            return ok;
        }
        b -= ADDRS_PER_BLOCK;

        if (b < ADDRS_PER_BLOCK) {
            uint32_t nid = inodeNode.inode.i_nid[1];
            bool ok = UpdateDirectNodeSlotLocked(ino, nid, b, newPhysBlk, outOldPhysBlk, deltaNodeBlks);
            inodeNode.inode.i_nid[1] = nid;
            return ok;
        }
        b -= ADDRS_PER_BLOCK;

        // Level 2: Indirect node 0 & 1
        constexpr uint64_t indirectBlks = static_cast<uint64_t>(ADDRS_PER_BLOCK) * NIDS_PER_BLOCK;
        if (static_cast<uint64_t>(b) < indirectBlks) {
            uint32_t nid = inodeNode.inode.i_nid[2];
            bool ok = UpdateIndirectNodeSlotLocked(ino, nid, b, newPhysBlk, outOldPhysBlk, deltaNodeBlks);
            inodeNode.inode.i_nid[2] = nid;
            return ok;
        }
        b -= static_cast<uint32_t>(indirectBlks);

        if (static_cast<uint64_t>(b) < indirectBlks) {
            uint32_t nid = inodeNode.inode.i_nid[3];
            bool ok = UpdateIndirectNodeSlotLocked(ino, nid, b, newPhysBlk, outOldPhysBlk, deltaNodeBlks);
            inodeNode.inode.i_nid[3] = nid;
            return ok;
        }
        b -= static_cast<uint32_t>(indirectBlks);

        // Level 3: Double indirect node (i_nid[4])
        constexpr uint64_t dindirectBlks = indirectBlks * NIDS_PER_BLOCK;
        if (static_cast<uint64_t>(b) < dindirectBlks) {
            const uint32_t indIdx = static_cast<uint32_t>(b / indirectBlks);
            const uint32_t rem = static_cast<uint32_t>(b % indirectBlks);
            uint32_t dindNid = inodeNode.inode.i_nid[4];
            bool newlyCreated = false;
            F2fsNode dindNode{};

            if (dindNid == 0) {
                if (newPhysBlk == NULL_ADDR) return true;
                if (!AllocNidLocked(dindNid)) return false;
                dindNode.footer.nid = dindNid;
                dindNode.footer.ino = ino;
                newlyCreated = true;
                deltaNodeBlks += 1;
            } else {
                if (!ReadNodeLocked(dindNid, dindNode)) return false;
            }

            uint32_t childIndNid = dindNode.in.nid[indIdx];
            const uint32_t prevChild = childIndNid;
            if (!UpdateIndirectNodeSlotLocked(ino, childIndNid, rem, newPhysBlk, outOldPhysBlk, deltaNodeBlks)) {
                return false;
            }

            if (newlyCreated || childIndNid != prevChild) {
                dindNode.in.nid[indIdx] = childIndNid;
                if (newPhysBlk == NULL_ADDR) {
                    bool anyNonZero = false;
                    for (uint32_t i = 0; i < NIDS_PER_BLOCK; ++i) {
                        if (dindNode.in.nid[i] != 0U) {
                            anyNonZero = true;
                            break;
                        }
                    }
                    if (!anyNonZero) {
                        if (!newlyCreated) FreeNodeLocked(dindNid, false);
                        dindNid = 0;
                        deltaNodeBlks -= 1;
                        inodeNode.inode.i_nid[4] = 0;
                        return true;
                    }
                }
                if (!WriteNodeCowLocked(dindNid, dindNode, false)) return false;
            }
            inodeNode.inode.i_nid[4] = dindNid;
            return true;
        }

        return false;
    }

    void FreeDirectNodeTreeLocked(uint32_t dnodeNid) {
        if (dnodeNid == 0) return;
        F2fsNode dnode{};
        if (ReadNodeLocked(dnodeNid, dnode)) {
            for (uint32_t i = 0; i < ADDRS_PER_BLOCK; ++i) {
                if (IsValidMainBlockAddr(sb_, dnode.dn.addr[i])) {
                    FreeMainBlockLocked(dnode.dn.addr[i]);
                }
            }
        }
        FreeNodeLocked(dnodeNid, false);
    }

    void FreeIndirectNodeTreeLocked(uint32_t indNid) {
        if (indNid == 0) return;
        F2fsNode indNode{};
        if (ReadNodeLocked(indNid, indNode)) {
            for (uint32_t i = 0; i < NIDS_PER_BLOCK; ++i) {
                if (indNode.in.nid[i] != 0U) {
                    FreeDirectNodeTreeLocked(indNode.in.nid[i]);
                }
            }
        }
        FreeNodeLocked(indNid, false);
    }

    void FreeInodeBlocksAndNodeLocked(uint32_t ino, const F2fsInode& inode) {
        if ((inode.i_inline & (F2FS_INLINE_DATA | F2FS_INLINE_DENTRY)) == 0U) {
            F2fsInodeLayout layout{};
            if (ComputeInodeLayout(inode, sb_.feature, layout)) {
                for (uint32_t i = 0; i < layout.addrPerInode; ++i) {
                    const uint32_t blk = inode.i_addr[layout.extraSlots + i];
                    if (IsValidMainBlockAddr(sb_, blk)) {
                        FreeMainBlockLocked(blk);
                    }
                }
            }
            if (inode.i_nid[0] != 0) FreeDirectNodeTreeLocked(inode.i_nid[0]);
            if (inode.i_nid[1] != 0) FreeDirectNodeTreeLocked(inode.i_nid[1]);
            if (inode.i_nid[2] != 0) FreeIndirectNodeTreeLocked(inode.i_nid[2]);
            if (inode.i_nid[3] != 0) FreeIndirectNodeTreeLocked(inode.i_nid[3]);
            if (inode.i_nid[4] != 0) {
                F2fsNode dind{};
                if (ReadNodeLocked(inode.i_nid[4], dind)) {
                    for (uint32_t i = 0; i < NIDS_PER_BLOCK; ++i) {
                        if (dind.in.nid[i] != 0U) FreeIndirectNodeTreeLocked(dind.in.nid[i]);
                    }
                }
                FreeNodeLocked(inode.i_nid[4], false);
            }
        }
        FreeNodeLocked(ino, true);
    }

    // Compute exact streaming CRC32C of an inode's logical payload (regular file or non-inline dir)
    bool ComputeInodeDataCrcLocked(const F2fsInode& inode, uint32_t& outCrc) {
        outCrc = 0U;
        const bool isDir = (inode.i_mode & F2FS_S_IFMT) == F2FS_S_IFDIR;
        F2fsInodeLayout layout{};
        if (!ComputeInodeLayout(inode, sb_.feature, layout)) return false;

        if (isDir) {
            if (inode.i_inline & F2FS_INLINE_DENTRY) {
                const uint8_t* base = reinterpret_cast<const uint8_t*>(inode.i_addr) + layout.inlineOffsetBytes;
                outCrc = Crc32c::Calculate(std::span<const uint8_t>(base, layout.maxInlineBytes));
                return true;
            }
            uint64_t totalDirBlks = BlocksForBytes(inode.i_size, blockSize_);
            if (totalDirBlks == 0) totalDirBlks = 1;
            if (totalDirBlks > MAX_DIR_BLOCKS) return false;
            std::vector<uint8_t> blkBuf(blockSize_, 0);
            uint32_t crc = 0U;
            for (uint64_t b = 0; b < totalDirBlks; ++b) {
                uint32_t physBlk = 0;
                if (!ResolveDataBlockLocked(inode, static_cast<uint32_t>(b), physBlk)) return false;
                if (physBlk == NULL_ADDR || physBlk == NEW_ADDR) {
                    std::fill(blkBuf.begin(), blkBuf.end(), 0);
                } else {
                    if (!ReadBlockLocked(physBlk, blkBuf.data())) return false;
                }
                crc = StreamCrc32cUpdate(crc, blkBuf);
            }
            outCrc = crc;
            return true;
        }

        // Regular file
        if (inode.i_size == 0) {
            outCrc = 0U;
            return true;
        }
        if (inode.i_inline & F2FS_INLINE_DATA) {
            const uint8_t* pInline = reinterpret_cast<const uint8_t*>(inode.i_addr) + layout.inlineOffsetBytes;
            const uint64_t fsz = inode.i_size;
            const size_t len = static_cast<size_t>(std::min<uint64_t>(fsz, layout.maxInlineBytes));
            outCrc = Crc32c::Calculate(std::span<const uint8_t>(pInline, len));
            return true;
        }

        std::vector<uint8_t> blkBuf(blockSize_, 0);
        const std::vector<uint8_t> zeroBuf(blockSize_, 0);
        uint32_t crc = 0U;
        uint64_t remaining = inode.i_size;
        uint32_t logicalBlk = 0;

        while (remaining > 0) {
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, blockSize_));
            uint32_t physBlk = 0;
            if (!ResolveDataBlockLocked(inode, logicalBlk, physBlk)) return false;
            if (physBlk == NULL_ADDR || physBlk == NEW_ADDR) {
                crc = StreamCrc32cUpdate(crc, std::span<const uint8_t>(zeroBuf.data(), chunk));
            } else {
                if (!ReadBlockLocked(physBlk, blkBuf.data())) return false;
                crc = StreamCrc32cUpdate(crc, std::span<const uint8_t>(blkBuf.data(), chunk));
            }
            remaining -= chunk;
            ++logicalBlk;
        }
        outCrc = crc;
        return true;
    }

    // ========================================================================
    // Directory Entry Manipulation (Inline + Multi-Block + Automatic Promotion)
    // ========================================================================

    static bool FindContiguousFreeDentrySlots(const uint8_t* bitmap, uint32_t nrDentry,
                                              uint32_t slotsNeeded, uint32_t& outStart) noexcept {
        uint32_t run = 0;
        for (uint32_t i = 0; i < nrDentry; ++i) {
            const bool used = (bitmap[i / 8U] & static_cast<uint8_t>(1U << (i % 8U))) != 0;
            if (!used) {
                if (++run == slotsNeeded) {
                    outStart = i + 1U - slotsNeeded;
                    return true;
                }
            } else {
                run = 0;
            }
        }
        return false;
    }

    static void WriteDentryIntoSlots(uint8_t* bitmap, F2fsDirEntry* dentries,
                                     uint8_t (*filenames)[F2FS_SLOT_LEN],
                                     uint32_t startSlot, const std::string& name,
                                     uint32_t childIno, uint8_t fileType) noexcept {
        const uint32_t slotsNeeded = (static_cast<uint32_t>(name.size()) + F2FS_SLOT_LEN - 1U) / F2FS_SLOT_LEN;
        for (uint32_t s = 0; s < slotsNeeded; ++s) {
            const uint32_t idx = startSlot + s;
            bitmap[idx / 8U] |= static_cast<uint8_t>(1U << (idx % 8U));
            std::memset(&dentries[idx], 0, sizeof(F2fsDirEntry));
            std::memset(filenames[idx], 0, F2FS_SLOT_LEN);
        }
        F2fsDirEntry head{};
        head.hash_code = HashFilename(name);
        head.ino = childIno;
        head.name_len = static_cast<uint16_t>(name.size());
        head.file_type = fileType;
        std::memcpy(&dentries[startSlot], &head, sizeof(head));

        for (uint32_t s = 0; s < slotsNeeded; ++s) {
            const size_t offset = static_cast<size_t>(s) * F2FS_SLOT_LEN;
            const size_t copyLen = std::min<size_t>(F2FS_SLOT_LEN, name.size() - offset);
            std::memcpy(filenames[startSlot + s], name.data() + offset, copyLen);
        }
    }

    static bool RemoveDentryFromSlots(uint8_t* bitmap, size_t bitmapSize,
                                      F2fsDirEntry* dentries, uint8_t (*filenames)[F2FS_SLOT_LEN],
                                      uint32_t nrDentry, const std::string& targetName) {
        for (uint32_t i = 0; i < nrDentry; ++i) {
            const uint32_t byteIdx = i / 8U;
            const uint8_t bitMask = static_cast<uint8_t>(1U << (i % 8U));
            if (byteIdx < bitmapSize && (bitmap[byteIdx] & bitMask)) {
                F2fsDirEntry de{};
                std::memcpy(&de, &dentries[i], sizeof(de));
                const uint16_t nameLen = de.name_len;
                if (nameLen > 0 && nameLen <= F2FS_NAME_LEN && de.ino != 0) {
                    const uint32_t slotsNeeded = (nameLen + F2FS_SLOT_LEN - 1U) / F2FS_SLOT_LEN;
                    if (slotsNeeded == 0 || i + slotsNeeded > nrDentry) break;
                    std::string name;
                    name.reserve(nameLen);
                    for (uint32_t s = 0; s < slotsNeeded; ++s) {
                        const size_t copyBytes = std::min<size_t>(
                            F2FS_SLOT_LEN, static_cast<size_t>(nameLen) - name.size());
                        name.append(reinterpret_cast<const char*>(filenames[i + s]), copyBytes);
                    }
                    if (name == targetName) {
                        for (uint32_t s = 0; s < slotsNeeded; ++s) {
                            const uint32_t idx = i + s;
                            bitmap[idx / 8U] &= static_cast<uint8_t>(~(1U << (idx % 8U)));
                            std::memset(&dentries[idx], 0, sizeof(F2fsDirEntry));
                            std::memset(filenames[idx], 0, F2FS_SLOT_LEN);
                        }
                        return true;
                    }
                    if (slotsNeeded > 1U) i += slotsNeeded - 1U;
                }
            }
        }
        return false;
    }

    bool InsertIntoMultiBlockDirLocked(F2fsNode& dirNode, uint32_t dirIno,
                                       const std::string& name, uint32_t childIno, uint8_t fileType) {
        const uint32_t slotsNeeded = (static_cast<uint32_t>(name.size()) + F2FS_SLOT_LEN - 1U) / F2FS_SLOT_LEN;
        uint64_t totalDirBlocks64 = BlocksForBytes(dirNode.inode.i_size, blockSize_);
        if (totalDirBlocks64 == 0) totalDirBlocks64 = 1;
        if (totalDirBlocks64 >= MAX_DIR_BLOCKS) return false;
        const uint32_t totalDirBlocks = static_cast<uint32_t>(totalDirBlocks64);

        for (uint32_t b = 0; b < totalDirBlocks; ++b) {
            uint32_t oldBlk = NULL_ADDR;
            if (!ResolveDataBlockLocked(dirNode.inode, b, oldBlk)) return false;

            F2fsDentryBlock dblk{};
            bool existed = false;
            if (IsValidBlockAddr(oldBlk)) {
                if (!ReadBlockLocked(oldBlk, &dblk)) return false;
                existed = true;
            }

            uint32_t startSlot = 0;
            if (FindContiguousFreeDentrySlots(dblk.dentry_bitmap, NR_DENTRY_IN_BLOCK, slotsNeeded, startSlot)) {
                WriteDentryIntoSlots(dblk.dentry_bitmap, dblk.dentry, dblk.filename,
                                     startSlot, name, childIno, fileType);
                uint32_t newBlk = NULL_ADDR;
                if (!WriteDataBlockCowLocked(oldBlk, dirIno, static_cast<uint16_t>(b & 0xFFFFU), &dblk, newBlk)) {
                    return false;
                }
                uint32_t prevSlotBlk = NULL_ADDR;
                int64_t deltaNodes = 0;
                if (!SetDataBlockLocked(dirNode, dirIno, b, newBlk, prevSlotBlk, deltaNodes)) return false;
                dirNode.inode.i_blocks = static_cast<uint64_t>(
                    static_cast<int64_t>(dirNode.inode.i_blocks) + deltaNodes + (existed ? 0 : 1));
                return true;
            }
        }

        // All existing directory blocks full -> append a new dentry block!
        const uint32_t newLogicalBlk = totalDirBlocks;
        F2fsDentryBlock newDblk{};
        WriteDentryIntoSlots(newDblk.dentry_bitmap, newDblk.dentry, newDblk.filename,
                             0, name, childIno, fileType);
        uint32_t newBlk = NULL_ADDR;
        if (!WriteDataBlockCowLocked(NULL_ADDR, dirIno, static_cast<uint16_t>(newLogicalBlk & 0xFFFFU),
                                     &newDblk, newBlk)) {
            return false;
        }
        uint32_t prevSlotBlk = NULL_ADDR;
        int64_t deltaNodes = 0;
        if (!SetDataBlockLocked(dirNode, dirIno, newLogicalBlk, newBlk, prevSlotBlk, deltaNodes)) return false;
        dirNode.inode.i_size = static_cast<uint64_t>(newLogicalBlk + 1U) * blockSize_;
        dirNode.inode.i_blocks = static_cast<uint64_t>(
            static_cast<int64_t>(dirNode.inode.i_blocks) + deltaNodes + 1);
        return true;
    }

    bool PromoteInlineDirLocked(F2fsNode& dirNode, uint32_t dirIno) {
        if ((dirNode.inode.i_inline & F2FS_INLINE_DENTRY) == 0U) return true;

        std::vector<F2fsDirEntryInfo> existing;
        F2fsInodeLayout layout{};
        if (!ComputeInodeLayout(dirNode.inode, sb_.feature, layout) || layout.nrInlineDentry == 0) {
            return false;
        }
        const uint8_t* base = reinterpret_cast<const uint8_t*>(dirNode.inode.i_addr) + layout.inlineOffsetBytes;
        const uint8_t* bitmap = base;
        const auto* dentries = reinterpret_cast<const F2fsDirEntry*>(
            base + layout.inlineBitmapBytes + layout.inlineReservedBytes);
        const auto* filenames = reinterpret_cast<const uint8_t(*)[F2FS_SLOT_LEN]>(
            base + layout.inlineBitmapBytes + layout.inlineReservedBytes +
            static_cast<size_t>(layout.nrInlineDentry) * sizeof(F2fsDirEntry));
        ParseDentrySlots(bitmap, layout.inlineBitmapBytes, dentries, filenames, layout.nrInlineDentry, existing);

        // Convert inode to multi-block directory
        dirNode.inode.i_inline &= static_cast<uint8_t>(~(F2FS_INLINE_DENTRY | F2FS_INLINE_XATTR | F2FS_INLINE_DOTS));
        std::memset(dirNode.inode.i_addr, 0, sizeof(dirNode.inode.i_addr));
        std::memset(dirNode.inode.i_nid, 0, sizeof(dirNode.inode.i_nid));

        // Create block 0 with '.' and '..'
        F2fsDentryBlock blk0{};
        blk0.dentry_bitmap[0] = 0x03;
        blk0.dentry[0] = F2fsDirEntry{0, dirIno, 1, F2FS_FT_DIR};
        blk0.filename[0][0] = '.';
        const uint32_t rawPino = dirNode.inode.i_pino;
        const uint32_t pino = rawPino ? rawPino : dirIno;
        blk0.dentry[1] = F2fsDirEntry{0, pino, 2, F2FS_FT_DIR};
        blk0.filename[1][0] = '.';
        blk0.filename[1][1] = '.';

        uint32_t newBlk0 = NULL_ADDR;
        if (!WriteDataBlockCowLocked(NULL_ADDR, dirIno, 0, &blk0, newBlk0)) return false;
        dirNode.inode.i_addr[0] = newBlk0;
        dirNode.inode.i_size = blockSize_;
        dirNode.inode.i_blocks = 2; // Inode block + block 0

        for (const auto& e : existing) {
            if (!InsertIntoMultiBlockDirLocked(dirNode, dirIno, e.name, e.inodeNumber, e.fileType)) {
                return false;
            }
        }
        return true;
    }

    bool AddDirEntryLocked(uint32_t dirIno, const std::string& name, uint32_t childIno,
                           uint8_t fileType, int32_t linksDelta = 0) {
        F2fsNode dirNode{};
        if (!ReadNodeLocked(dirIno, dirNode)) return false;
        if ((dirNode.inode.i_mode & F2FS_S_IFMT) != F2FS_S_IFDIR) return false;

        // Check duplicate name
        std::vector<F2fsDirEntryInfo> curEntries;
        if (!ReadDirectoryLocked(dirIno, curEntries)) return false;
        for (const auto& e : curEntries) {
            if (e.name == name) return false;
        }

        const uint32_t slotsNeeded = (static_cast<uint32_t>(name.size()) + F2FS_SLOT_LEN - 1U) / F2FS_SLOT_LEN;

        if (dirNode.inode.i_inline & F2FS_INLINE_DENTRY) {
            F2fsInodeLayout layout{};
            if (!ComputeInodeLayout(dirNode.inode, sb_.feature, layout) || layout.nrInlineDentry == 0) {
                return false;
            }
            uint8_t* base = reinterpret_cast<uint8_t*>(dirNode.inode.i_addr) + layout.inlineOffsetBytes;
            uint8_t* bitmap = base;
            auto* dentries = reinterpret_cast<F2fsDirEntry*>(
                base + layout.inlineBitmapBytes + layout.inlineReservedBytes);
            auto* filenames = reinterpret_cast<uint8_t(*)[F2FS_SLOT_LEN]>(
                base + layout.inlineBitmapBytes + layout.inlineReservedBytes +
                static_cast<size_t>(layout.nrInlineDentry) * sizeof(F2fsDirEntry));

            uint32_t startSlot = 0;
            if (FindContiguousFreeDentrySlots(bitmap, layout.nrInlineDentry, slotsNeeded, startSlot)) {
                WriteDentryIntoSlots(bitmap, dentries, filenames, startSlot, name, childIno, fileType);
            } else {
                // Inline directory full -> promote seamlessly to multi-block directory!
                if (!PromoteInlineDirLocked(dirNode, dirIno)) return false;
                if (!InsertIntoMultiBlockDirLocked(dirNode, dirIno, name, childIno, fileType)) return false;
            }
        } else {
            if (!InsertIntoMultiBlockDirLocked(dirNode, dirIno, name, childIno, fileType)) return false;
        }

        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        if (linksDelta > 0) dirNode.inode.i_links += static_cast<uint32_t>(linksDelta);
        else if (linksDelta < 0 && dirNode.inode.i_links >= static_cast<uint32_t>(-linksDelta)) {
            dirNode.inode.i_links -= static_cast<uint32_t>(-linksDelta);
        }
        dirNode.inode.i_mtime = nowSec;
        dirNode.inode.i_ctime = nowSec;

        uint32_t dataCrc = 0;
        if (!ComputeInodeDataCrcLocked(dirNode.inode, dataCrc)) return false;
        StampInodeDataCrcRaw(dirNode.inode, dataCrc);

        return WriteNodeCowLocked(dirIno, dirNode, false);
    }

    bool RemoveDirEntryLocked(uint32_t dirIno, const std::string& name, int32_t linksDelta = 0) {
        F2fsNode dirNode{};
        if (!ReadNodeLocked(dirIno, dirNode)) return false;
        if ((dirNode.inode.i_mode & F2FS_S_IFMT) != F2FS_S_IFDIR) return false;

        bool removed = false;
        if (dirNode.inode.i_inline & F2FS_INLINE_DENTRY) {
            F2fsInodeLayout layout{};
            if (!ComputeInodeLayout(dirNode.inode, sb_.feature, layout) || layout.nrInlineDentry == 0) {
                return false;
            }
            uint8_t* base = reinterpret_cast<uint8_t*>(dirNode.inode.i_addr) + layout.inlineOffsetBytes;
            uint8_t* bitmap = base;
            auto* dentries = reinterpret_cast<F2fsDirEntry*>(
                base + layout.inlineBitmapBytes + layout.inlineReservedBytes);
            auto* filenames = reinterpret_cast<uint8_t(*)[F2FS_SLOT_LEN]>(
                base + layout.inlineBitmapBytes + layout.inlineReservedBytes +
                static_cast<size_t>(layout.nrInlineDentry) * sizeof(F2fsDirEntry));
            removed = RemoveDentryFromSlots(bitmap, layout.inlineBitmapBytes, dentries, filenames,
                                            layout.nrInlineDentry, name);
        } else {
            uint64_t totalDirBlocks64 = BlocksForBytes(dirNode.inode.i_size, blockSize_);
            if (totalDirBlocks64 == 0) totalDirBlocks64 = 1;
            const uint32_t totalDirBlocks = static_cast<uint32_t>(std::min<uint64_t>(totalDirBlocks64, MAX_DIR_BLOCKS));

            for (uint32_t b = 0; b < totalDirBlocks; ++b) {
                uint32_t oldBlk = NULL_ADDR;
                if (!ResolveDataBlockLocked(dirNode.inode, b, oldBlk) || !IsValidBlockAddr(oldBlk)) {
                    continue;
                }
                F2fsDentryBlock dblk{};
                if (!ReadBlockLocked(oldBlk, &dblk)) return false;
                if (RemoveDentryFromSlots(dblk.dentry_bitmap, SIZE_OF_DENTRY_BITMAP,
                                          dblk.dentry, dblk.filename, NR_DENTRY_IN_BLOCK, name)) {
                    if (b > 0 && PopcountBitmap(dblk.dentry_bitmap, SIZE_OF_DENTRY_BITMAP) == 0) {
                        // Reclaim completely empty non-zero dentry block (preserves 1-CP deferred free)
                        uint32_t prevSlotBlk = NULL_ADDR;
                        int64_t deltaNodes = 0;
                        if (!SetDataBlockLocked(dirNode, dirIno, b, NULL_ADDR, prevSlotBlk, deltaNodes)) return false;
                        FreeMainBlockLocked(oldBlk);
                        if (dirNode.inode.i_blocks > 1) dirNode.inode.i_blocks--;
                        dirNode.inode.i_blocks = static_cast<uint64_t>(
                            static_cast<int64_t>(dirNode.inode.i_blocks) + deltaNodes);

                        // Trim trailing empty dentry blocks from directory i_size down to minimum 1 block
                        uint32_t newTotalBlks = totalDirBlocks;
                        while (newTotalBlks > 1U) {
                            uint32_t tailBlk = NULL_ADDR;
                            if (!ResolveDataBlockLocked(dirNode.inode, newTotalBlks - 1U, tailBlk)) break;
                            if (IsValidBlockAddr(tailBlk)) break;
                            --newTotalBlks;
                        }
                        dirNode.inode.i_size = static_cast<uint64_t>(newTotalBlks) * blockSize_;
                    } else {
                        uint32_t newBlk = NULL_ADDR;
                        if (!WriteDataBlockCowLocked(oldBlk, dirIno, static_cast<uint16_t>(b & 0xFFFFU),
                                                     &dblk, newBlk)) {
                            return false;
                        }
                        uint32_t prevSlotBlk = NULL_ADDR;
                        int64_t deltaNodes = 0;
                        if (!SetDataBlockLocked(dirNode, dirIno, b, newBlk, prevSlotBlk, deltaNodes)) return false;
                        dirNode.inode.i_blocks = static_cast<uint64_t>(
                            static_cast<int64_t>(dirNode.inode.i_blocks) + deltaNodes);
                    }
                    removed = true;
                    break;
                }
            }
        }

        if (!removed) return false;

        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        if (linksDelta > 0) dirNode.inode.i_links += static_cast<uint32_t>(linksDelta);
        else if (linksDelta < 0 && dirNode.inode.i_links >= static_cast<uint32_t>(-linksDelta)) {
            dirNode.inode.i_links -= static_cast<uint32_t>(-linksDelta);
        }
        dirNode.inode.i_mtime = nowSec;
        dirNode.inode.i_ctime = nowSec;

        uint32_t dataCrc = 0;
        if (!ComputeInodeDataCrcLocked(dirNode.inode, dataCrc)) return false;
        StampInodeDataCrcRaw(dirNode.inode, dataCrc);

        return WriteNodeCowLocked(dirIno, dirNode, false);
    }

    // ========================================================================
    // Core Filesystem Mutation Implementations
    // ========================================================================

    bool MkdirLocked(const std::string& path, bool commit) {
        if (!isOpen_ || readOnly_) return false;
        TxGuard tx(this);

        uint32_t parentIno = 0;
        std::string name;
        if (!ResolveParentPathLocked(path, parentIno, name)) return false;

        // Allocate fresh NID for new inline directory
        uint32_t newIno = 0;
        if (!AllocNidLocked(newIno)) return false;

        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        F2fsNode dirNode{};
        dirNode.inode.i_mode = F2FS_S_IFDIR | 0755;
        dirNode.inode.i_inline = F2FS_INLINE_DENTRY | F2FS_INLINE_XATTR;
        dirNode.inode.i_links = 2;
        dirNode.inode.i_size = sizeof(F2fsInlineDentry); // 3488 bytes
        dirNode.inode.i_blocks = 1; // Inline directory lives entirely inside its inode block
        dirNode.inode.i_atime = nowSec;
        dirNode.inode.i_ctime = nowSec;
        dirNode.inode.i_mtime = nowSec;
        dirNode.inode.i_current_depth = 1;
        dirNode.inode.i_pino = parentIno;
        dirNode.inode.i_namelen = static_cast<uint32_t>(name.size());
        std::memcpy(dirNode.inode.i_name, name.data(), name.size());
        dirNode.footer.nid = newIno;
        dirNode.footer.ino = newIno;

        uint32_t dataCrc = 0;
        if (!ComputeInodeDataCrcLocked(dirNode.inode, dataCrc)) return false;
        StampInodeDataCrcRaw(dirNode.inode, dataCrc);

        if (!WriteNodeCowLocked(newIno, dirNode, /*isNewInode=*/true)) return false;
        if (!AddDirEntryLocked(parentIno, name, newIno, F2FS_FT_DIR, /*linksDelta=*/+1)) return false;

        if (commit) {
            if (!SyncCheckpointLocked()) return false;
            tx.markCommitted();
        } else {
            tx.markCommitted();
        }
        return true;
    }

    bool CreateFileInternalLocked(const std::string& path, uint32_t& outIno) {
        uint32_t parentIno = 0;
        std::string name;
        if (!ResolveParentPathLocked(path, parentIno, name)) return false;

        uint32_t newIno = 0;
        if (!AllocNidLocked(newIno)) return false;

        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        F2fsNode fileNode{};
        fileNode.inode.i_mode = F2FS_S_IFREG | 0644;
        fileNode.inode.i_inline = F2FS_INLINE_DATA;
        fileNode.inode.i_links = 1;
        fileNode.inode.i_size = 0;
        fileNode.inode.i_blocks = 1;
        fileNode.inode.i_atime = nowSec;
        fileNode.inode.i_ctime = nowSec;
        fileNode.inode.i_mtime = nowSec;
        fileNode.inode.i_pino = parentIno;
        fileNode.inode.i_namelen = static_cast<uint32_t>(name.size());
        std::memcpy(fileNode.inode.i_name, name.data(), name.size());
        fileNode.footer.nid = newIno;
        fileNode.footer.ino = newIno;
        StampInodeDataCrcRaw(fileNode.inode, 0U);

        if (!WriteNodeCowLocked(newIno, fileNode, /*isNewInode=*/true)) return false;
        if (!AddDirEntryLocked(parentIno, name, newIno, F2FS_FT_REG_FILE, 0)) return false;
        outIno = newIno;
        return true;
    }

    bool CreateFileLocked(const std::string& path, bool commit) {
        if (!isOpen_ || readOnly_) return false;
        TxGuard tx(this);

        uint32_t existingIno = 0;
        if (ResolvePathLocked(path, existingIno)) return false;

        uint32_t newIno = 0;
        if (!CreateFileInternalLocked(path, newIno)) return false;

        if (commit) {
            if (!SyncCheckpointLocked()) return false;
        }
        tx.markCommitted();
        return true;
    }

    bool PromoteInlineFileLocked(F2fsNode& fileNode, uint32_t ino) {
        if ((fileNode.inode.i_inline & F2FS_INLINE_DATA) == 0U) return true;

        F2fsInodeLayout layout{};
        if (!ComputeInodeLayout(fileNode.inode, sb_.feature, layout)) return false;

        std::vector<uint8_t> blk0(blockSize_, 0);
        const uint64_t fsz = fileNode.inode.i_size;
        const size_t copyLen = static_cast<size_t>(std::min<uint64_t>(fsz, layout.maxInlineBytes));
        if (copyLen > 0) {
            const uint8_t* pInline = reinterpret_cast<const uint8_t*>(fileNode.inode.i_addr) + layout.inlineOffsetBytes;
            std::memcpy(blk0.data(), pInline, copyLen);
        }

        fileNode.inode.i_inline &= static_cast<uint8_t>(~(F2FS_INLINE_DATA | F2FS_DATA_EXIST));
        std::memset(fileNode.inode.i_addr, 0, sizeof(fileNode.inode.i_addr));
        std::memset(fileNode.inode.i_nid, 0, sizeof(fileNode.inode.i_nid));

        if (copyLen > 0) {
            uint32_t newBlk0 = NULL_ADDR;
            if (!WriteDataBlockCowLocked(NULL_ADDR, ino, 0, blk0.data(), newBlk0)) return false;
            fileNode.inode.i_addr[0] = newBlk0;
            fileNode.inode.i_blocks = 2; // Inode + data block 0
        } else {
            fileNode.inode.i_blocks = 1;
        }
        return true;
    }

    bool ShrinkFileInodeLocked(F2fsNode& fileNode, uint32_t ino, uint64_t newSize) {
        if (newSize >= fileNode.inode.i_size) return true;

        if (fileNode.inode.i_inline & F2FS_INLINE_DATA) {
            F2fsInodeLayout layout{};
            if (!ComputeInodeLayout(fileNode.inode, sb_.feature, layout)) return false;
            uint8_t* pInline = reinterpret_cast<uint8_t*>(fileNode.inode.i_addr) + layout.inlineOffsetBytes;
            const uint64_t fsz = fileNode.inode.i_size;
            const size_t oldCap = static_cast<size_t>(std::min<uint64_t>(fsz, layout.maxInlineBytes));
            const size_t newCap = static_cast<size_t>(std::min<uint64_t>(newSize, layout.maxInlineBytes));
            if (oldCap > newCap) {
                std::memset(pInline + newCap, 0, oldCap - newCap);
            }
            fileNode.inode.i_size = newSize;
            if (newSize == 0) {
                fileNode.inode.i_inline &= static_cast<uint8_t>(~F2FS_DATA_EXIST);
            }
            return true;
        }

        const uint64_t oldBlocks = BlocksForBytes(fileNode.inode.i_size, blockSize_);
        const uint64_t newBlocks = BlocksForBytes(newSize, blockSize_);

        // Zero trailing bytes in last kept partial block
        if (newSize > 0 && (newSize % blockSize_) != 0U) {
            const uint32_t lastBlkIdx = static_cast<uint32_t>(newBlocks - 1ULL);
            uint32_t oldPhysBlk = NULL_ADDR;
            if (!ResolveDataBlockLocked(fileNode.inode, lastBlkIdx, oldPhysBlk)) return false;
            if (IsValidBlockAddr(oldPhysBlk)) {
                std::vector<uint8_t> blkBuf(blockSize_, 0);
                if (!ReadBlockLocked(oldPhysBlk, blkBuf.data())) return false;
                const size_t tailOff = static_cast<size_t>(newSize % blockSize_);
                std::memset(blkBuf.data() + tailOff, 0, blockSize_ - tailOff);
                uint32_t newPhysBlk = NULL_ADDR;
                if (!WriteDataBlockCowLocked(oldPhysBlk, ino, static_cast<uint16_t>(lastBlkIdx & 0xFFFFU),
                                             blkBuf.data(), newPhysBlk)) {
                    return false;
                }
                uint32_t prevBlk = NULL_ADDR;
                int64_t deltaNodes = 0;
                if (!SetDataBlockLocked(fileNode, ino, lastBlkIdx, newPhysBlk, prevBlk, deltaNodes)) return false;
                fileNode.inode.i_blocks = static_cast<uint64_t>(
                    static_cast<int64_t>(fileNode.inode.i_blocks) + deltaNodes);
            }
        }

        // Free all blocks beyond newBlocks (iterating backwards cleanly prunes empty nodes!)
        for (uint64_t b = oldBlocks; b > newBlocks; --b) {
            const uint32_t blkIdx = static_cast<uint32_t>(b - 1ULL);
            uint32_t prevBlk = NULL_ADDR;
            int64_t deltaNodes = 0;
            if (!SetDataBlockLocked(fileNode, ino, blkIdx, NULL_ADDR, prevBlk, deltaNodes)) return false;
            if (IsValidMainBlockAddr(sb_, prevBlk)) {
                FreeMainBlockLocked(prevBlk);
                if (fileNode.inode.i_blocks > 1) fileNode.inode.i_blocks--;
            }
            fileNode.inode.i_blocks = static_cast<uint64_t>(
                static_cast<int64_t>(fileNode.inode.i_blocks) + deltaNodes);
        }

        fileNode.inode.i_size = newSize;
        return true;
    }

    bool WriteFileLocked(const std::string& path, uint64_t offset, std::span<const uint8_t> data,
                         bool truncateToEnd, bool commit) {
        if (!isOpen_ || readOnly_) return false;
        TxGuard tx(this);

        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) {
            if (!CreateFileInternalLocked(path, ino)) return false;
        }

        F2fsNode fileNode{};
        if (!ReadNodeLocked(ino, fileNode)) return false;
        if ((fileNode.inode.i_mode & F2FS_S_IFMT) != F2FS_S_IFREG) return false;

        if (offset > (std::numeric_limits<uint64_t>::max)() - data.size()) return false;
        const uint64_t endOffset = offset + data.size();

        if (truncateToEnd && endOffset < fileNode.inode.i_size) {
            if (!ShrinkFileInodeLocked(fileNode, ino, endOffset)) return false;
        }

        const uint64_t curSize = fileNode.inode.i_size;
        const uint64_t targetSize = truncateToEnd ? endOffset : std::max<uint64_t>(curSize, endOffset);

        F2fsInodeLayout layout{};
        if (!ComputeInodeLayout(fileNode.inode, sb_.feature, layout)) return false;

        if ((fileNode.inode.i_inline & F2FS_INLINE_DATA) && targetSize <= layout.maxInlineBytes) {
            // Fast inline write directly into inode.i_addr + inlineOffsetBytes
            uint8_t* pInline = reinterpret_cast<uint8_t*>(fileNode.inode.i_addr) + layout.inlineOffsetBytes;
            if (offset > fileNode.inode.i_size) {
                std::memset(pInline + fileNode.inode.i_size, 0,
                            static_cast<size_t>(offset - fileNode.inode.i_size));
            }
            if (!data.empty()) {
                std::memcpy(pInline + offset, data.data(), data.size());
            }
            fileNode.inode.i_size = targetSize;
            fileNode.inode.i_blocks = 1;
            if (targetSize > 0) {
                fileNode.inode.i_inline |= F2FS_DATA_EXIST;
            } else {
                fileNode.inode.i_inline &= static_cast<uint8_t>(~F2FS_DATA_EXIST);
            }
        } else {
            // Promote inline file to block-backed if needed
            if (fileNode.inode.i_inline & F2FS_INLINE_DATA) {
                if (!PromoteInlineFileLocked(fileNode, ino)) return false;
            }

            size_t written = 0;
            uint64_t curOff = offset;
            std::vector<uint8_t> blkBuf(blockSize_, 0);

            while (written < data.size()) {
                const uint64_t logicalBlk64 = curOff / blockSize_;
                if (logicalBlk64 > (std::numeric_limits<uint32_t>::max)()) return false;
                const uint32_t logicalBlk = static_cast<uint32_t>(logicalBlk64);
                const uint32_t blkOff = static_cast<uint32_t>(curOff % blockSize_);
                const size_t chunk = std::min<size_t>(blockSize_ - blkOff, data.size() - written);

                uint32_t oldPhysBlk = NULL_ADDR;
                if (!ResolveDataBlockLocked(fileNode.inode, logicalBlk, oldPhysBlk)) return false;

                const bool hadOldBlk = IsValidBlockAddr(oldPhysBlk);
                if (blkOff == 0 && chunk == blockSize_) {
                    std::memcpy(blkBuf.data(), data.data() + written, blockSize_);
                } else {
                    if (hadOldBlk) {
                        if (!ReadBlockLocked(oldPhysBlk, blkBuf.data())) return false;
                    } else {
                        std::fill(blkBuf.begin(), blkBuf.end(), 0);
                    }
                    std::memcpy(blkBuf.data() + blkOff, data.data() + written, chunk);
                }

                uint32_t newPhysBlk = NULL_ADDR;
                if (!WriteDataBlockCowLocked(oldPhysBlk, ino, static_cast<uint16_t>(logicalBlk & 0xFFFFU),
                                             blkBuf.data(), newPhysBlk)) {
                    return false;
                }

                uint32_t prevSlotBlk = NULL_ADDR;
                int64_t deltaNodes = 0;
                if (!SetDataBlockLocked(fileNode, ino, logicalBlk, newPhysBlk, prevSlotBlk, deltaNodes)) {
                    return false;
                }
                fileNode.inode.i_blocks = static_cast<uint64_t>(
                    static_cast<int64_t>(fileNode.inode.i_blocks) + deltaNodes + (hadOldBlk ? 0 : 1));

                written += chunk;
                curOff += chunk;
            }

            fileNode.inode.i_size = targetSize;
        }

        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        fileNode.inode.i_mtime = nowSec;
        fileNode.inode.i_ctime = nowSec;

        uint32_t dataCrc = 0;
        if (!ComputeInodeDataCrcLocked(fileNode.inode, dataCrc)) return false;
        StampInodeDataCrcRaw(fileNode.inode, dataCrc);

        if (!WriteNodeCowLocked(ino, fileNode, false)) return false;

        if (commit) {
            if (!SyncCheckpointLocked()) return false;
        }
        tx.markCommitted();
        return true;
    }

    bool TruncateLocked(const std::string& path, uint64_t newSize, bool commit) {
        if (!isOpen_ || readOnly_) return false;
        TxGuard tx(this);

        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) return false;
        F2fsNode fileNode{};
        if (!ReadNodeLocked(ino, fileNode)) return false;
        if ((fileNode.inode.i_mode & F2FS_S_IFMT) != F2FS_S_IFREG) return false;

        if (newSize < fileNode.inode.i_size) {
            if (!ShrinkFileInodeLocked(fileNode, ino, newSize)) return false;
        } else if (newSize > fileNode.inode.i_size) {
            F2fsInodeLayout layout{};
            if (!ComputeInodeLayout(fileNode.inode, sb_.feature, layout)) return false;
            if ((fileNode.inode.i_inline & F2FS_INLINE_DATA) && newSize <= layout.maxInlineBytes) {
                uint8_t* pInline = reinterpret_cast<uint8_t*>(fileNode.inode.i_addr) + layout.inlineOffsetBytes;
                std::memset(pInline + fileNode.inode.i_size, 0,
                            static_cast<size_t>(newSize - fileNode.inode.i_size));
                fileNode.inode.i_size = newSize;
                fileNode.inode.i_inline |= F2FS_DATA_EXIST;
            } else {
                if (fileNode.inode.i_inline & F2FS_INLINE_DATA) {
                    if (!PromoteInlineFileLocked(fileNode, ino)) return false;
                }
                fileNode.inode.i_size = newSize;
            }
        }

        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        fileNode.inode.i_mtime = nowSec;
        fileNode.inode.i_ctime = nowSec;

        uint32_t dataCrc = 0;
        if (!ComputeInodeDataCrcLocked(fileNode.inode, dataCrc)) return false;
        StampInodeDataCrcRaw(fileNode.inode, dataCrc);

        if (!WriteNodeCowLocked(ino, fileNode, false)) return false;

        if (commit) {
            if (!SyncCheckpointLocked()) return false;
        }
        tx.markCommitted();
        return true;
    }

    bool DeleteFileLocked(const std::string& path, bool commit) {
        if (!isOpen_ || readOnly_) return false;
        TxGuard tx(this);

        uint32_t parentIno = 0;
        std::string name;
        if (!ResolveParentPathLocked(path, parentIno, name)) return false;

        uint32_t childIno = 0;
        if (!ResolvePathLocked(path, childIno)) return false;
        if (childIno == rootIno_) return false;

        F2fsNode childNode{};
        if (!ReadNodeLocked(childIno, childNode)) return false;
        if ((childNode.inode.i_mode & F2FS_S_IFMT) == F2FS_S_IFDIR) return false;

        if (!RemoveDirEntryLocked(parentIno, name, 0)) return false;

        if (childNode.inode.i_links <= 1U) {
            FreeInodeBlocksAndNodeLocked(childIno, childNode.inode);
        } else {
            childNode.inode.i_links--;
            childNode.inode.i_ctime = static_cast<uint64_t>(std::time(nullptr));
            if (!WriteNodeCowLocked(childIno, childNode, false)) return false;
        }

        if (commit) {
            if (!SyncCheckpointLocked()) return false;
        }
        tx.markCommitted();
        return true;
    }

    bool RemoveDirectoryLocked(const std::string& path, bool commit) {
        if (!isOpen_ || readOnly_) return false;
        TxGuard tx(this);

        uint32_t parentIno = 0;
        std::string name;
        if (!ResolveParentPathLocked(path, parentIno, name)) return false;

        uint32_t childIno = 0;
        if (!ResolvePathLocked(path, childIno)) return false;
        if (childIno == rootIno_) return false;

        F2fsNode childNode{};
        if (!ReadNodeLocked(childIno, childNode)) return false;
        if ((childNode.inode.i_mode & F2FS_S_IFMT) != F2FS_S_IFDIR) return false;

        std::vector<F2fsDirEntryInfo> childEntries;
        if (!ReadDirectoryLocked(childIno, childEntries)) return false;
        for (const auto& e : childEntries) {
            if (e.name != "." && e.name != "..") return false; // Directory not empty
        }

        if (!RemoveDirEntryLocked(parentIno, name, /*linksDelta=*/-1)) return false;
        FreeInodeBlocksAndNodeLocked(childIno, childNode.inode);

        if (commit) {
            if (!SyncCheckpointLocked()) return false;
        }
        tx.markCommitted();
        return true;
    }

    bool IsDescendantDirLocked(uint32_t candidateChild, uint32_t ancestorIno) {
        uint32_t cur = candidateChild;
        for (int depth = 0; depth < 256; ++depth) {
            if (cur == ancestorIno) return true;
            if (cur == rootIno_ || cur == 0) return false;
            F2fsInode in{};
            if (!ReadInodeLocked(cur, in)) return false;
            if (in.i_pino == cur) return false;
            cur = in.i_pino;
        }
        return false;
    }

    bool RenameLocked(const std::string& oldPath, const std::string& newPath, bool commit) {
        if (!isOpen_ || readOnly_) return false;
        TxGuard tx(this);

        uint32_t oldParentIno = 0;
        std::string oldName;
        if (!ResolveParentPathLocked(oldPath, oldParentIno, oldName)) return false;

        uint32_t newParentIno = 0;
        std::string newName;
        if (!ResolveParentPathLocked(newPath, newParentIno, newName)) return false;

        uint32_t srcIno = 0;
        if (!ResolvePathLocked(oldPath, srcIno) || srcIno == rootIno_) return false;

        if (oldParentIno == newParentIno && oldName == newName) {
            tx.markCommitted();
            return true;
        }

        F2fsNode srcNode{};
        if (!ReadNodeLocked(srcIno, srcNode)) return false;
        const bool srcIsDir = (srcNode.inode.i_mode & F2FS_S_IFMT) == F2FS_S_IFDIR;
        const uint8_t srcType = srcIsDir ? F2FS_FT_DIR : F2FS_FT_REG_FILE;

        // Prevent moving a directory inside itself
        if (srcIsDir && IsDescendantDirLocked(newParentIno, srcIno)) return false;

        // Handle existing destination (POSIX atomic replace semantics)
        uint32_t dstIno = 0;
        if (ResolvePathLocked(newPath, dstIno)) {
            if (dstIno == srcIno) {
                tx.markCommitted();
                return true;
            }
            if (dstIno == rootIno_) return false;
            F2fsNode dstNode{};
            if (!ReadNodeLocked(dstIno, dstNode)) return false;
            const bool dstIsDir = (dstNode.inode.i_mode & F2FS_S_IFMT) == F2FS_S_IFDIR;
            if (srcIsDir != dstIsDir) return false;

            if (dstIsDir) {
                std::vector<F2fsDirEntryInfo> dstEntries;
                if (!ReadDirectoryLocked(dstIno, dstEntries)) return false;
                for (const auto& e : dstEntries) {
                    if (e.name != "." && e.name != "..") return false;
                }
                if (!RemoveDirEntryLocked(newParentIno, newName, -1)) return false;
                FreeInodeBlocksAndNodeLocked(dstIno, dstNode.inode);
            } else {
                if (!RemoveDirEntryLocked(newParentIno, newName, 0)) return false;
                if (dstNode.inode.i_links <= 1U) {
                    FreeInodeBlocksAndNodeLocked(dstIno, dstNode.inode);
                } else {
                    dstNode.inode.i_links--;
                    if (!WriteNodeCowLocked(dstIno, dstNode, false)) return false;
                }
            }
        }

        const int32_t oldParentLinkDelta = (srcIsDir && oldParentIno != newParentIno) ? -1 : 0;
        const int32_t newParentLinkDelta = (srcIsDir && oldParentIno != newParentIno) ? +1 : 0;

        if (!RemoveDirEntryLocked(oldParentIno, oldName, oldParentLinkDelta)) return false;
        if (!AddDirEntryLocked(newParentIno, newName, srcIno, srcType, newParentLinkDelta)) return false;

        // Re-read srcNode (in case anything changed) and update parent pointer & SPOR name
        if (!ReadNodeLocked(srcIno, srcNode)) return false;
        srcNode.inode.i_pino = newParentIno;
        srcNode.inode.i_namelen = static_cast<uint32_t>(newName.size());
        std::memset(srcNode.inode.i_name, 0, sizeof(srcNode.inode.i_name));
        std::memcpy(srcNode.inode.i_name, newName.data(), newName.size());
        srcNode.inode.i_ctime = static_cast<uint64_t>(std::time(nullptr));

        // If non-inline directory moved to a new parent, update its '..' entry in block 0
        if (srcIsDir && oldParentIno != newParentIno && (srcNode.inode.i_inline & F2FS_INLINE_DENTRY) == 0U) {
            uint32_t blk0Addr = NULL_ADDR;
            if (ResolveDataBlockLocked(srcNode.inode, 0, blk0Addr) && IsValidBlockAddr(blk0Addr)) {
                F2fsDentryBlock dblk{};
                if (!ReadBlockLocked(blk0Addr, &dblk)) return false;
                if ((dblk.dentry_bitmap[0] & 0x02U) && dblk.dentry[1].name_len == 2 &&
                    dblk.filename[1][0] == '.' && dblk.filename[1][1] == '.') {
                    dblk.dentry[1].ino = newParentIno;
                    uint32_t newBlk0 = NULL_ADDR;
                    if (!WriteDataBlockCowLocked(blk0Addr, srcIno, 0, &dblk, newBlk0)) return false;
                    uint32_t prevSlot = NULL_ADDR;
                    int64_t deltaNodes = 0;
                    if (!SetDataBlockLocked(srcNode, srcIno, 0, newBlk0, prevSlot, deltaNodes)) return false;
                    srcNode.inode.i_blocks = static_cast<uint64_t>(
                        static_cast<int64_t>(srcNode.inode.i_blocks) + deltaNodes);
                    uint32_t dataCrc = 0;
                    if (!ComputeInodeDataCrcLocked(srcNode.inode, dataCrc)) return false;
                    StampInodeDataCrcRaw(srcNode.inode, dataCrc);
                }
            }
        }

        if (!WriteNodeCowLocked(srcIno, srcNode, false)) return false;

        if (commit) {
            if (!SyncCheckpointLocked()) return false;
        }
        tx.markCommitted();
        return true;
    }

    // ========================================================================
    // Full On-Disk Fsck / Bit-Rot Scrubber (Reads Directly From IBlockDevice!)
    // ========================================================================

    bool CheckAndScrubLocked(F2fsScrubReport& report) {
        report = F2fsScrubReport{};
        if (!isOpen_ || !dev_) return false;

        auto addMetaErr = [&](const std::string& msg) {
            report.metadataErrors++;
            report.errorsDetected++;
            report.findings.push_back(msg);
        };
        auto addDataErr = [&](const std::string& msg) {
            report.dataErrors++;
            report.errorsDetected++;
            report.findings.push_back(msg);
        };

        // 1. Read and verify BOTH Superblocks (SB0 @ 1024 B & Backup SB1 @ 5120 B) directly from IBlockDevice
        F2fsSuperBlock sb0{};
        F2fsSuperBlock sb1{};
        report.sb0Valid = ReadBytesLocked(F2FS_SUPER_OFFSET, sizeof(sb0), &sb0) && ValidateSuperBlockStruct(sb0);
        report.sb1Valid = ReadBytesLocked(F2FS_SUPER_OFFSET2, sizeof(sb1), &sb1) && ValidateSuperBlockStruct(sb1);

        F2fsSuperBlock fsckSb{};
        if (report.sb0Valid) {
            fsckSb = sb0;
            if (!report.sb1Valid) {
                addMetaErr("Backup Superblock (SB1 @ 5120B) failed validation/CRC32");
            }
        } else if (report.sb1Valid) {
            fsckSb = sb1;
            report.usedBackupSb = true;
            addMetaErr("Primary Superblock (SB0 @ 1024B) corrupted; recovered via backup SB1");
        } else {
            addMetaErr("Both Primary (SB0) and Backup (SB1) Superblocks are corrupted");
            report.isClean = false;
            return false;
        }

        const uint32_t bs = 1U << fsckSb.log_blocksize;
        const uint32_t blksPerSeg = 1U << fsckSb.log_blocks_per_seg;
        const uint32_t fsckRoot = fsckSb.root_ino;
        const uint32_t rootIno = (fsckRoot != 0) ? fsckRoot : F2FS_ROOT_INO;

        report.totalBlocks = fsckSb.block_count;
        report.totalSegments = fsckSb.segment_count;
        uint16_t volNameBuf[512]{};
        std::memcpy(volNameBuf, fsckSb.volume_name, sizeof(volNameBuf));
        report.volumeLabel = DecodeUtf16LeToUtf8(volNameBuf, 512);
        if (report.volumeLabel.empty()) report.volumeLabel = "Flash Storage";

        if (fsckSb.log_blocksize != 12 || fsckSb.log_sectorsize != 9) {
            addMetaErr("Superblock block/sector geometry mismatch");
        }
        const uint64_t sumSegs = static_cast<uint64_t>(fsckSb.segment_count_ckpt) +
                                 fsckSb.segment_count_sit + fsckSb.segment_count_nat +
                                 fsckSb.segment_count_ssa + fsckSb.segment_count_main;
        if (fsckSb.segment_count != sumSegs) {
            addMetaErr("Superblock segment_count does not equal sum of area segments");
        }

        // 2. Read and verify BOTH Checkpoint Packs (CP Pack 0 & CP Pack 1) directly from IBlockDevice
        F2fsCheckpoint cp0{};
        F2fsCheckpoint cp1{};
        report.cp0Valid = ValidateCheckpointPackLocked(fsckSb, fsckSb.cp_blkaddr, blksPerSeg, cp0);
        report.cp1Valid = ValidateCheckpointPackLocked(fsckSb, fsckSb.cp_blkaddr + blksPerSeg, blksPerSeg, cp1);

        F2fsCheckpoint fsckCp{};
        uint32_t fsckCpSlot = 0;
        uint32_t fsckCpBlkAddr = fsckSb.cp_blkaddr;

        if (!report.cp0Valid && !report.cp1Valid) {
            addMetaErr("Both Checkpoint Pack 0 and Checkpoint Pack 1 are corrupted/torn");
            report.isClean = false;
            return false;
        } else if (report.cp0Valid && report.cp1Valid) {
            if (cp1.checkpoint_ver > cp0.checkpoint_ver) {
                fsckCp = cp1;
                fsckCpSlot = 1U;
                fsckCpBlkAddr = fsckSb.cp_blkaddr + blksPerSeg;
            } else {
                fsckCp = cp0;
                fsckCpSlot = 0U;
                fsckCpBlkAddr = fsckSb.cp_blkaddr;
            }
        } else if (report.cp1Valid) {
            fsckCp = cp1;
            fsckCpSlot = 1U;
            fsckCpBlkAddr = fsckSb.cp_blkaddr + blksPerSeg;
            addMetaErr("Checkpoint Pack 0 is torn or corrupted; active fallback is CP Pack 1");
        } else {
            fsckCp = cp0;
            fsckCpSlot = 0U;
            fsckCpBlkAddr = fsckSb.cp_blkaddr;
            addMetaErr("Checkpoint Pack 1 is torn or corrupted; active fallback is CP Pack 0");
        }

        report.activeCheckpointVer = fsckCp.checkpoint_ver;
        report.activeCheckpointSlot = fsckCpSlot;
        report.validBlocks = fsckCp.valid_block_count;
        report.freeBlocks = static_cast<uint64_t>(fsckCp.free_segment_count) * blksPerSeg;
        report.validNodes = fsckCp.valid_node_count;
        report.validInodes = fsckCp.valid_inode_count;

        if (fsckCp.user_block_count == 0 || fsckCp.valid_block_count > fsckSb.block_count) {
            addMetaErr("Checkpoint block count bounds invalid");
        }

        // 3. Load SIT bitmap, NAT bitmap, NAT/SIT journals, SIT entries, & SSA blocks directly from disk
        std::vector<uint8_t> fsckSitBitmap;
        std::vector<uint8_t> fsckNatBitmap;
        std::unordered_map<uint32_t, F2fsNatEntry> fsckNatJournal;
        std::unordered_map<uint32_t, F2fsSitEntry> fsckSitJournal;
        LoadBitmapsFromCpLocked(fsckSb, fsckCp, fsckCpBlkAddr, fsckSitBitmap, fsckNatBitmap);
        LoadNatJournalFromCpLocked(fsckSb, fsckCp, fsckCpBlkAddr, fsckNatJournal);
        LoadSitJournalFromCpLocked(fsckSb, fsckCp, fsckCpBlkAddr, fsckSitJournal);

        std::vector<F2fsSitEntry> fsckSit;
        if (!LoadSitTableFromDiskLocked(fsckSb, fsckSitBitmap, fsckSit)) {
            addMetaErr("Failed to read SIT area from backing block device");
            report.isClean = false;
            return true;
        }
        for (const auto& kv : fsckSitJournal) {
            if (kv.first < fsckSit.size()) {
                fsckSit[kv.first] = kv.second;
            }
        }
        report.sitBlocksVerified = (fsckSb.segment_count_main + SIT_ENTRY_PER_BLOCK - 1U) / SIT_ENTRY_PER_BLOCK;

        std::unordered_map<uint32_t, F2fsSummaryBlock> fsckSsaMap;
        uint64_t sitTotalValid = 0;
        const uint32_t maxSsaBlks = fsckSb.segment_count_ssa * blksPerSeg;

        for (uint32_t s = 0; s < fsckSb.segment_count_main; ++s) {
            const uint16_t storedCnt = GetSitValidCount(fsckSit[s]);
            const uint16_t popCnt = PopcountBitmap(fsckSit[s].valid_map, SIT_VBLOCK_MAP_SIZE);
            if (storedCnt != popCnt || storedCnt > blksPerSeg) {
                addMetaErr("SIT segment " + std::to_string(s) + " vblocks mismatch (stored=" +
                           std::to_string(storedCnt) + ", bitmap=" + std::to_string(popCnt) + ")");
            }
            sitTotalValid += popCnt;
            if (popCnt > 0 && s < maxSsaBlks) {
                F2fsSummaryBlock ssaBlk{};
                if (!ReadBlockLocked(fsckSb.ssa_blkaddr + s, &ssaBlk)) {
                    addMetaErr("Failed to read SSA block for segment " + std::to_string(s));
                } else {
                    if (!VerifySummaryChecksum(ssaBlk)) {
                        addMetaErr("SSA block CRC32 bit-rot detected in segment " + std::to_string(s));
                    }
                    const uint8_t expectedType = IsNodeSegType(GetSitSegType(fsckSit[s]))
                                                     ? SUM_TYPE_NODE
                                                     : SUM_TYPE_DATA;
                    if (ssaBlk.footer.check_sum != 0 && ssaBlk.footer.entry_type != expectedType) {
                        addMetaErr("SSA entry_type mismatch with SIT segment type in segment " + std::to_string(s));
                    }
                    fsckSsaMap.emplace(s, ssaBlk);
                    report.ssaBlocksVerified++;
                }
            }
        }
        const uint32_t sitFreeSegs = CountFreeSegments(fsckSit, fsckCp, fsckSb.segment_count_main);

        if (sitTotalValid != fsckCp.valid_block_count) {
            addMetaErr("SIT valid block sum (" + std::to_string(sitTotalValid) +
                       ") != Checkpoint valid_block_count (" + std::to_string(fsckCp.valid_block_count) + ")");
        }
        if (sitFreeSegs != fsckCp.free_segment_count) {
            addMetaErr("SIT free segment count (" + std::to_string(sitFreeSegs) +
                       ") != Checkpoint free_segment_count (" + std::to_string(fsckCp.free_segment_count) + ")");
        }

        // 4. Full recursive filesystem walk directly from IBlockDevice
        std::unordered_set<uint32_t> visitedInodes;
        std::unordered_set<uint32_t> visitedNodes;
        std::unordered_set<uint32_t> referencedBlocks;

        auto verifySitAndSsaForBlock = [&](uint32_t blkAddr, bool expectNode, uint32_t expectOwnerNid,
                                           const std::string& ctx) -> bool {
            if (!IsValidMainBlockAddr(fsckSb, blkAddr)) {
                addMetaErr(ctx + ": block address " + std::to_string(blkAddr) + " out of main area bounds");
                return false;
            }
            if (!referencedBlocks.insert(blkAddr).second) {
                addMetaErr(ctx + ": cross-linked duplicate ownership of block " + std::to_string(blkAddr));
                return false;
            }
            const uint32_t rel = blkAddr - fsckSb.main_blkaddr;
            const uint32_t s = rel / blksPerSeg;
            const uint32_t o = rel % blksPerSeg;
            if (s >= fsckSit.size() || !TestBitMsb(fsckSit[s].valid_map, SIT_VBLOCK_MAP_SIZE, o)) {
                addMetaErr(ctx + ": block " + std::to_string(blkAddr) + " not marked valid in SIT");
            }
            auto sit = fsckSsaMap.find(s);
            if (sit != fsckSsaMap.end() && sit->second.footer.check_sum != 0) {
                const uint8_t wantType = expectNode ? SUM_TYPE_NODE : SUM_TYPE_DATA;
                if (sit->second.footer.entry_type != wantType) {
                    addMetaErr(ctx + ": SSA block type mismatch for block " + std::to_string(blkAddr));
                }
                if (sit->second.entries[o].nid != expectOwnerNid) {
                    addMetaErr(ctx + ": SSA owner NID mismatch for block " + std::to_string(blkAddr));
                }
            }
            return true;
        };

        auto readAndVerifyNode = [&](uint32_t nid, uint32_t expectedIno, F2fsNode& outNode,
                                     const std::string& ctx) -> bool {
            F2fsNatEntry ne{};
            if (!ResolveNatEntryFromDiskLocked(fsckSb, fsckNatBitmap, fsckNatJournal, nid, ne, false)) {
                addMetaErr(ctx + ": NAT failed to resolve NID " + std::to_string(nid));
                return false;
            }
            if (ne.ino != 0 && ne.ino != expectedIno) {
                addMetaErr(ctx + ": NAT ino mismatch for NID " + std::to_string(nid));
            }
            verifySitAndSsaForBlock(ne.block_addr, true, nid, ctx);
            if (!ReadBlockLocked(ne.block_addr, &outNode)) {
                addMetaErr(ctx + ": failed to read node block " + std::to_string(ne.block_addr));
                return false;
            }
            if (outNode.footer.nid != nid || outNode.footer.ino != expectedIno) {
                addMetaErr(ctx + ": node footer nid/ino mismatch at block " + std::to_string(ne.block_addr));
            }
            if (!VerifyNodeChecksum(outNode)) {
                addMetaErr(ctx + ": node CRC32 bit-rot detected in NID " + std::to_string(nid));
            }
            visitedNodes.insert(nid);
            report.nodeBlocksVerified++;
            report.scannedBlocks++;
            return true;
        };

        auto verifyDirectNode = [&](uint32_t dnodeNid, uint32_t ownerIno, uint64_t& blockCounter) {
            if (dnodeNid == 0) return;
            F2fsNode dnode{};
            if (!readAndVerifyNode(dnodeNid, ownerIno, dnode, "DirectNode(" + std::to_string(dnodeNid) + ")")) {
                return;
            }
            blockCounter++;
            for (uint32_t i = 0; i < ADDRS_PER_BLOCK; ++i) {
                const uint32_t blk = dnode.dn.addr[i];
                if (blk == NULL_ADDR || blk == NEW_ADDR) continue;
                verifySitAndSsaForBlock(blk, false, ownerIno, "DataBlock(ino=" + std::to_string(ownerIno) + ")");
                blockCounter++;
                report.dataBlocksVerified++;
                report.scannedBlocks++;
            }
        };

        auto verifyIndirectNode = [&](uint32_t indNid, uint32_t ownerIno, uint64_t& blockCounter) {
            if (indNid == 0) return;
            F2fsNode indNode{};
            if (!readAndVerifyNode(indNid, ownerIno, indNode, "IndirectNode(" + std::to_string(indNid) + ")")) {
                return;
            }
            blockCounter++;
            for (uint32_t i = 0; i < NIDS_PER_BLOCK; ++i) {
                if (indNode.in.nid[i] != 0U) {
                    verifyDirectNode(indNode.in.nid[i], ownerIno, blockCounter);
                }
            }
        };

        auto resolveFsckDataBlock = [&](const F2fsInode& inode, uint32_t logicalBlock, uint32_t& outPhys) -> bool {
            outPhys = NULL_ADDR;
            F2fsInodeLayout layout{};
            if (!ComputeInodeLayout(inode, fsckSb.feature, layout)) return false;
            if (logicalBlock < layout.addrPerInode) {
                outPhys = inode.i_addr[layout.extraSlots + logicalBlock];
                return true;
            }
            uint32_t b = logicalBlock - layout.addrPerInode;
            auto readRawNode = [&](uint32_t nid, F2fsNode& n) -> bool {
                F2fsNatEntry ne{};
                if (!ResolveNatEntryFromDiskLocked(fsckSb, fsckNatBitmap, fsckNatJournal, nid, ne, false)) return false;
                return ReadBlockLocked(ne.block_addr, &n);
            };
            if (b < ADDRS_PER_BLOCK) {
                if (inode.i_nid[0] == 0) return true;
                F2fsNode dn{};
                if (!readRawNode(inode.i_nid[0], dn)) return false;
                outPhys = dn.dn.addr[b];
                return true;
            }
            b -= ADDRS_PER_BLOCK;
            if (b < ADDRS_PER_BLOCK) {
                if (inode.i_nid[1] == 0) return true;
                F2fsNode dn{};
                if (!readRawNode(inode.i_nid[1], dn)) return false;
                outPhys = dn.dn.addr[b];
                return true;
            }
            b -= ADDRS_PER_BLOCK;
            constexpr uint64_t indBlks = static_cast<uint64_t>(ADDRS_PER_BLOCK) * NIDS_PER_BLOCK;
            if (b < indBlks) {
                if (inode.i_nid[2] == 0) return true;
                F2fsNode in{};
                if (!readRawNode(inode.i_nid[2], in)) return false;
                const uint32_t dnNid = in.in.nid[b / ADDRS_PER_BLOCK];
                if (dnNid == 0) return true;
                F2fsNode dn{};
                if (!readRawNode(dnNid, dn)) return false;
                outPhys = dn.dn.addr[b % ADDRS_PER_BLOCK];
                return true;
            }
            b -= static_cast<uint32_t>(indBlks);
            if (b < indBlks) {
                if (inode.i_nid[3] == 0) return true;
                F2fsNode in{};
                if (!readRawNode(inode.i_nid[3], in)) return false;
                const uint32_t dnNid = in.in.nid[b / ADDRS_PER_BLOCK];
                if (dnNid == 0) return true;
                F2fsNode dn{};
                if (!readRawNode(dnNid, dn)) return false;
                outPhys = dn.dn.addr[b % ADDRS_PER_BLOCK];
                return true;
            }
            b -= static_cast<uint32_t>(indBlks);
            constexpr uint64_t dindBlks = indBlks * NIDS_PER_BLOCK;
            if (b < dindBlks) {
                if (inode.i_nid[4] == 0) return true;
                F2fsNode din{};
                if (!readRawNode(inode.i_nid[4], din)) return false;
                const uint32_t inNid = din.in.nid[b / indBlks];
                if (inNid == 0) return true;
                F2fsNode in{};
                if (!readRawNode(inNid, in)) return false;
                const uint32_t rem = static_cast<uint32_t>(b % indBlks);
                const uint32_t dnNid = in.in.nid[rem / ADDRS_PER_BLOCK];
                if (dnNid == 0) return true;
                F2fsNode dn{};
                if (!readRawNode(dnNid, dn)) return false;
                outPhys = dn.dn.addr[rem % ADDRS_PER_BLOCK];
                return true;
            }
            return false;
        };

        std::vector<uint32_t> dirQueue;
        auto inspectInode = [&](uint32_t ino, bool expectDir) {
            if (!visitedInodes.insert(ino).second) return;
            F2fsNode node{};
            if (!readAndVerifyNode(ino, ino, node, "Inode(" + std::to_string(ino) + ")")) {
                return;
            }
            report.scannedInodes++;

            const uint16_t modeType = node.inode.i_mode & F2FS_S_IFMT;
            const bool isDir = (modeType == F2FS_S_IFDIR);
            if (expectDir && !isDir) {
                addMetaErr("Inode " + std::to_string(ino) + " expected to be directory");
            }

            uint64_t countedBlocks = 1; // Self inode block
            F2fsInodeLayout layout{};
            if (!ComputeInodeLayout(node.inode, fsckSb.feature, layout)) {
                addMetaErr("Invalid inline layout in inode " + std::to_string(ino));
                return;
            }

            if ((node.inode.i_inline & (F2FS_INLINE_DATA | F2FS_INLINE_DENTRY)) == 0U) {
                for (uint32_t i = 0; i < layout.addrPerInode; ++i) {
                    const uint32_t blk = node.inode.i_addr[layout.extraSlots + i];
                    if (blk == NULL_ADDR || blk == NEW_ADDR) continue;
                    verifySitAndSsaForBlock(blk, false, ino, "DataBlock(ino=" + std::to_string(ino) + ")");
                    countedBlocks++;
                    report.dataBlocksVerified++;
                    report.scannedBlocks++;
                }
                verifyDirectNode(node.inode.i_nid[0], ino, countedBlocks);
                verifyDirectNode(node.inode.i_nid[1], ino, countedBlocks);
                verifyIndirectNode(node.inode.i_nid[2], ino, countedBlocks);
                verifyIndirectNode(node.inode.i_nid[3], ino, countedBlocks);
                if (node.inode.i_nid[4] != 0) {
                    F2fsNode dind{};
                    if (readAndVerifyNode(node.inode.i_nid[4], ino, dind,
                                          "DoubleIndirectNode(" + std::to_string(node.inode.i_nid[4]) + ")")) {
                        countedBlocks++;
                        for (uint32_t i = 0; i < NIDS_PER_BLOCK; ++i) {
                            if (dind.in.nid[i] != 0U) {
                                verifyIndirectNode(dind.in.nid[i], ino, countedBlocks);
                            }
                        }
                    }
                }
            }

            if ((node.footer.flag & F2FS_NODE_FLAG_CHKSUM) && node.inode.i_blocks != countedBlocks) {
                addMetaErr("Inode " + std::to_string(ino) + " i_blocks mismatch (stored=" +
                           std::to_string(node.inode.i_blocks) + ", actual=" + std::to_string(countedBlocks) + ")");
            }

            // Verify raw-disk data CRC32C if stamped on inode
            uint32_t storedDataCrc = 0;
            uint32_t storedMetaTag = 0;
            if (ReadInodeDataCrcRaw(node.inode, storedDataCrc, storedMetaTag)) {
                const uint32_t expectMetaTag = static_cast<uint32_t>(
                    (node.inode.i_size & 0xFFFFFFFFULL) ^
                    ((node.inode.i_size >> 32) * 2654435761U) ^
                    (node.inode.i_blocks << 16));
                if (storedMetaTag != expectMetaTag) {
                    addMetaErr("Inode " + std::to_string(ino) + " metadata tag mismatch");
                }

                uint32_t calcCrc = 0U;
                bool readOk = true;
                if (isDir) {
                    if (node.inode.i_inline & F2FS_INLINE_DENTRY) {
                        const uint8_t* base = reinterpret_cast<const uint8_t*>(node.inode.i_addr) +
                                              layout.inlineOffsetBytes;
                        calcCrc = Crc32c::Calculate(std::span<const uint8_t>(base, layout.maxInlineBytes));
                    } else {
                        uint64_t totalDirBlks = BlocksForBytes(node.inode.i_size, bs);
                        if (totalDirBlks == 0) totalDirBlks = 1;
                        if (totalDirBlks > MAX_DIR_BLOCKS) {
                            addMetaErr("Directory inode " + std::to_string(ino) + " i_size exceeds maximum directory blocks");
                            readOk = false;
                        } else {
                            std::vector<uint8_t> blkBuf(bs, 0);
                            for (uint64_t b = 0; b < totalDirBlks; ++b) {
                                uint32_t physBlk = NULL_ADDR;
                                if (!resolveFsckDataBlock(node.inode, static_cast<uint32_t>(b), physBlk)) {
                                    readOk = false;
                                    break;
                                }
                                if (physBlk == NULL_ADDR || physBlk == NEW_ADDR) {
                                    std::fill(blkBuf.begin(), blkBuf.end(), 0);
                                } else if (!ReadBlockLocked(physBlk, blkBuf.data())) {
                                    readOk = false;
                                    break;
                                }
                                calcCrc = StreamCrc32cUpdate(calcCrc, blkBuf);
                            }
                        }
                    }
                } else {
                    const uint64_t maxCrcScanSize = std::max<uint64_t>(
                        MAX_SINGLE_READ_SIZE,
                        static_cast<uint64_t>(fsckSb.segment_count_main) * blksPerSeg * bs);
                    if (node.inode.i_size == 0) {
                        calcCrc = 0U;
                    } else if (node.inode.i_inline & F2FS_INLINE_DATA) {
                        const uint8_t* pInline = reinterpret_cast<const uint8_t*>(node.inode.i_addr) +
                                                 layout.inlineOffsetBytes;
                        const uint64_t fsz = node.inode.i_size;
                        const size_t len = static_cast<size_t>(
                            std::min<uint64_t>(fsz, layout.maxInlineBytes));
                        calcCrc = Crc32c::Calculate(std::span<const uint8_t>(pInline, len));
                    } else if (node.inode.i_size > maxCrcScanSize) {
                        addMetaErr("File inode " + std::to_string(ino) + " i_size exceeds fsck CRC scan limit");
                        readOk = false;
                    } else {
                        std::vector<uint8_t> blkBuf(bs, 0);
                        const std::vector<uint8_t> zeroBuf(bs, 0);
                        uint64_t remaining = node.inode.i_size;
                        uint32_t lb = 0;
                        while (remaining > 0) {
                            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, bs));
                            uint32_t physBlk = NULL_ADDR;
                            if (!resolveFsckDataBlock(node.inode, lb, physBlk)) {
                                readOk = false;
                                break;
                            }
                            if (physBlk == NULL_ADDR || physBlk == NEW_ADDR) {
                                calcCrc = StreamCrc32cUpdate(calcCrc, std::span<const uint8_t>(zeroBuf.data(), chunk));
                            } else if (!ReadBlockLocked(physBlk, blkBuf.data())) {
                                readOk = false;
                                break;
                            } else {
                                calcCrc = StreamCrc32cUpdate(calcCrc, std::span<const uint8_t>(blkBuf.data(), chunk));
                            }
                            remaining -= chunk;
                            ++lb;
                        }
                    }
                }

                if (!readOk || calcCrc != storedDataCrc) {
                    addDataErr("Raw-disk data bit-rot detected in inode " + std::to_string(ino) +
                               " (CRC32C mismatch)");
                }
            }

            if (isDir) {
                dirQueue.push_back(ino);
            }
        };

        inspectInode(rootIno, true);

        size_t qIdx = 0;
        while (qIdx < dirQueue.size()) {
            const uint32_t curDirIno = dirQueue[qIdx++];
            F2fsNatEntry dirNe{};
            F2fsNode dirNode{};
            if (!ResolveNatEntryFromDiskLocked(fsckSb, fsckNatBitmap, fsckNatJournal, curDirIno, dirNe, false) ||
                !ReadBlockLocked(dirNe.block_addr, &dirNode)) {
                continue;
            }

            std::vector<F2fsDirEntryInfo> children;
            if (dirNode.inode.i_inline & F2FS_INLINE_DENTRY) {
                F2fsInodeLayout layout{};
                if (ComputeInodeLayout(dirNode.inode, fsckSb.feature, layout) && layout.nrInlineDentry > 0) {
                    const uint8_t* base = reinterpret_cast<const uint8_t*>(dirNode.inode.i_addr) +
                                          layout.inlineOffsetBytes;
                    const uint8_t* bitmap = base;
                    const auto* dentries = reinterpret_cast<const F2fsDirEntry*>(
                        base + layout.inlineBitmapBytes + layout.inlineReservedBytes);
                    const auto* filenames = reinterpret_cast<const uint8_t(*)[F2FS_SLOT_LEN]>(
                        base + layout.inlineBitmapBytes + layout.inlineReservedBytes +
                        static_cast<size_t>(layout.nrInlineDentry) * sizeof(F2fsDirEntry));
                    ParseDentrySlots(bitmap, layout.inlineBitmapBytes, dentries, filenames,
                                     layout.nrInlineDentry, children);
                }
            } else {
                uint64_t totalDirBlks = BlocksForBytes(dirNode.inode.i_size, bs);
                if (totalDirBlks == 0) totalDirBlks = 1;
                if (totalDirBlks > MAX_DIR_BLOCKS) {
                    addMetaErr("Directory inode " + std::to_string(curDirIno) + " exceeds MAX_DIR_BLOCKS");
                    totalDirBlks = MAX_DIR_BLOCKS;
                }
                for (uint64_t b = 0; b < totalDirBlks; ++b) {
                    uint32_t blkAddr = NULL_ADDR;
                    if (!resolveFsckDataBlock(dirNode.inode, static_cast<uint32_t>(b), blkAddr) ||
                        !IsValidBlockAddr(blkAddr)) {
                        continue;
                    }
                    F2fsDentryBlock dblk{};
                    if (ReadBlockLocked(blkAddr, &dblk)) {
                        ParseDentrySlots(dblk.dentry_bitmap, SIZE_OF_DENTRY_BITMAP,
                                         dblk.dentry, dblk.filename, NR_DENTRY_IN_BLOCK, children);
                    }
                }
            }

            for (const auto& e : children) {
                if (e.name == "." || e.name == "..") continue;
                inspectInode(e.inodeNumber, e.fileType == F2FS_FT_DIR);
            }
        }

        // 5. Cross-check active NAT area against reachable nodes (detects orphaned/corrupted NAT entries)
        const uint32_t logicalNatBlocks = (fsckSb.segment_count_nat / 2U) * blksPerSeg;
        const uint32_t natScanBlocks = std::min<uint32_t>(logicalNatBlocks, 512U);
        uint64_t liveNatCount = 0;
        for (uint32_t nb = 0; nb < natScanBlocks; ++nb) {
            const uint32_t natBlkAddr = CalculateNatBlockAddrFor(fsckSb, fsckNatBitmap, nb);
            F2fsNatBlock natBlock{};
            if (!ReadBlockLocked(natBlkAddr, &natBlock)) {
                addMetaErr("Failed to read NAT block " + std::to_string(nb));
                continue;
            }
            for (uint32_t e = 0; e < NAT_ENTRY_PER_BLOCK; ++e) {
                const uint32_t nid = nb * NAT_ENTRY_PER_BLOCK + e;
                // Skip reserved virtual NIDs (0, node_ino=1, meta_ino=2) initialized by mkfs.f2fs
                if (nid == 0 || nid == fsckSb.node_ino || nid == fsckSb.meta_ino) continue;
                F2fsNatEntry ne = natBlock.entries[e];
                auto jit = fsckNatJournal.find(nid);
                if (jit != fsckNatJournal.end()) ne = jit->second;
                if (ne.block_addr != NULL_ADDR) {
                    liveNatCount++;
                    report.natEntriesChecked++;
                    if (visitedNodes.find(nid) == visitedNodes.end()) {
                        addMetaErr("Orphaned or corrupted NAT entry for unreachable NID " + std::to_string(nid));
                    }
                }
            }
        }

        if (visitedNodes.size() != fsckCp.valid_node_count) {
            addMetaErr("Reachable node count (" + std::to_string(visitedNodes.size()) +
                       ") != Checkpoint valid_node_count (" + std::to_string(fsckCp.valid_node_count) + ")");
        }
        if (visitedInodes.size() != fsckCp.valid_inode_count) {
            addMetaErr("Reachable inode count (" + std::to_string(visitedInodes.size()) +
                       ") != Checkpoint valid_inode_count (" + std::to_string(fsckCp.valid_inode_count) + ")");
        }
        if (liveNatCount != visitedNodes.size()) {
            addMetaErr("Active NAT entry count (" + std::to_string(liveNatCount) +
                       ") != Reachable node count (" + std::to_string(visitedNodes.size()) + ")");
        }

        // 6. Verify exact 1:1 correspondence between SIT valid_map bits and reachable referenced blocks
        if (referencedBlocks.size() != sitTotalValid) {
            addMetaErr("SIT valid blocks (" + std::to_string(sitTotalValid) +
                       ") != Reachable block count (" + std::to_string(referencedBlocks.size()) + ")");
        }

        report.isClean = (report.errorsDetected == 0);
        return true;
    }

    // ========================================================================
    // Member State (Device Handle, Active Metadata & Active-Tx Staging ONLY)
    // ========================================================================

    std::shared_ptr<IBlockDevice> dev_;
    std::string path_;
    bool readOnly_{true};
    bool isOpen_{false};
    bool usedBackupSb_{false};
    bool inTransaction_{false};
    uint32_t blockSize_{4096};
    uint64_t totalBlocks_{0};
    uint64_t totalBytes_{0};
    uint32_t rootIno_{F2FS_ROOT_INO};
    std::string label_;

    F2fsSuperBlock sb_{};
    F2fsCheckpoint cp_{};
    F2fsCheckpoint committedCp_{};
    uint32_t activeCpSlot_{0};
    uint32_t activeCpBlkAddr_{512};

    std::vector<uint8_t> natBitmap_;
    std::vector<uint8_t> sitBitmap_;
    std::unordered_map<uint32_t, F2fsNatEntry> natJournalCache_;
    std::unordered_map<uint32_t, F2fsSitEntry> sitJournalCache_;

    // SIT allocation state loaded strictly from disk on mount (1-checkpoint deferred free)
    std::vector<F2fsSitEntry> committedSit_;
    std::vector<F2fsSitEntry> workingSit_;

    // Intra-transaction staging buffers ONLY (flushed & cleared on every SyncCheckpointLocked!)
    std::unordered_map<uint32_t, F2fsNatEntry> pendingNatEntries_;
    std::unordered_set<uint32_t> dirtySitBlocks_;
    std::unordered_map<uint32_t, F2fsSummaryBlock> dirtySsaSegs_;

    mutable std::mutex ioMutex_;
};

// High-level persistent on-disk volume alias matching Titan sibling repos
using F2fsVolume = F2fsEngine;

} // namespace titanf2fs
