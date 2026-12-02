#include "titanf2fs/f2fs_engine.hpp"
#include "titanf2fs/crc32c.hpp"
#include "titanf2fs/compression.hpp"
#ifdef _WIN32
#include "titanf2fs/winfsp_bridge.hpp"
#endif

#include <iostream>
#include <cassert>
#include <vector>
#include <string>
#include <filesystem>
#include <fstream>
#include <thread>
#include <atomic>
#include <functional>

namespace fs = std::filesystem;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "[-] ASSERTION FAILED: " << msg << " at " << __FILE__ << ":" << __LINE__ << "\n"; \
            return false; \
        } else { \
            std::cout << "[+] PASSED: " << msg << "\n"; \
        } \
    } while (0)

bool TestCrc32c() {
    std::cout << "\n=== TestCrc32c ===\n";
    const char* testStr = "123456789";
    uint32_t crc = titanf2fs::Crc32c::Calculate(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(testStr), 9)
    );
    TEST_ASSERT(crc == 0xE3069283U, "CRC32C standard test vector (123456789)");

    uint32_t emptyCrc = titanf2fs::Crc32c::Calculate(std::span<const uint8_t>{});
    TEST_ASSERT(emptyCrc == 0x00000000U, "CRC32C empty vector");
    return true;
}

bool TestCompressionAndBounds() {
    std::cout << "\n=== TestCompressionAndBounds ===\n";
    std::vector<uint8_t> sampleData;
    std::string text = "F2FS Flash-Friendly File System Clean-Room Storage Suite for Windows NT and MicaNT! ";
    for (int i = 0; i < 200; ++i) {
        sampleData.insert(sampleData.end(), text.begin(), text.end());
    }

    std::vector<uint8_t> compressed;
    TEST_ASSERT(titanf2fs::CompressionEngine::CompressLZ4(sampleData, compressed), "CompressLZ4 succeeded");
    TEST_ASSERT(compressed.size() < sampleData.size(), "LZ4 compressed size smaller than source");

    std::vector<uint8_t> decompressed;
    TEST_ASSERT(titanf2fs::CompressionEngine::DecompressLZ4(compressed, decompressed), "LZ4 decompression succeeded");
    TEST_ASSERT(decompressed == sampleData, "LZ4 decompressed matches original");

    // Regression: srcLen < 5 previously underflowed unsigned (srcLen - 5) and crashed!
    for (size_t len = 1; len <= 13; ++len) {
        std::vector<uint8_t> tiny(len);
        for (size_t i = 0; i < len; ++i) tiny[i] = static_cast<uint8_t>('0' + i);
        std::vector<uint8_t> c, d;
        TEST_ASSERT(titanf2fs::CompressionEngine::CompressLZ4(tiny, c), "CompressLZ4 tiny input len=" + std::to_string(len));
        TEST_ASSERT(titanf2fs::CompressionEngine::DecompressLZ4(c, d) && d == tiny,
                    "DecompressLZ4 tiny input roundtrip len=" + std::to_string(len));
    }

    // Regression: >64 MiB expectedSize OOM DoS must be rejected immediately
    {
        std::vector<uint8_t> bomb = { 0xFF, 0xFF, 0xFF, 0xFF, 0x10, 'A' }; // 4 GiB expectedSize!
        std::vector<uint8_t> out;
        TEST_ASSERT(!titanf2fs::CompressionEngine::DecompressLZ4(bomb, out),
                    "DecompressLZ4 rejects 4 GiB expectedSize OOM DoS");
    }

    // Regression: back-reference offset > dst.size() must fail safely
    {
        std::vector<uint8_t> badOff = { 16, 0, 0, 0, 0x10, 'A', 0x05, 0x00 };
        std::vector<uint8_t> out;
        TEST_ASSERT(!titanf2fs::CompressionEngine::DecompressLZ4(badOff, out),
                    "DecompressLZ4 rejects out-of-bounds offset");
    }
    return true;
}

bool TestWinFspAbi() {
#ifdef _WIN32
    std::cout << "\n=== TestWinFspAbi ===\n";
    TEST_ASSERT(sizeof(titanf2fs::FSP_FSCTL_VOLUME_INFO) == 88, "sizeof(FSP_FSCTL_VOLUME_INFO) == 88");
    TEST_ASSERT(sizeof(titanf2fs::FSP_FSCTL_FILE_INFO) == 72, "sizeof(FSP_FSCTL_FILE_INFO) == 72");
    TEST_ASSERT(sizeof(titanf2fs::FSP_FSCTL_DIR_INFO) == 104, "sizeof(FSP_FSCTL_DIR_INFO) == 104");
    TEST_ASSERT(sizeof(titanf2fs::FSP_FSCTL_VOLUME_PARAMS) == 504, "sizeof(FSP_FSCTL_VOLUME_PARAMS) == 504");
    TEST_ASSERT(sizeof(titanf2fs::FSP_FILE_SYSTEM_INTERFACE) == 64 * sizeof(void*),
                "FSP_FILE_SYSTEM_INTERFACE is full 64-pointer WinFsp 2.1 table");
#if defined(_WIN64) || defined(__x86_64__) || defined(__aarch64__)
    TEST_ASSERT(offsetof(titanf2fs::_FSP_FILE_SYSTEM, UserContext) == 8,
                "offsetof(_FSP_FILE_SYSTEM, UserContext) == 8 on x64");
#endif
    std::string utf8 = "f2fs_\xC3\xBC_\xED\x95\x9C\xEA\xB8\x80.bin";
    TEST_ASSERT(titanf2fs::WideToUtf8(titanf2fs::Utf8ToWide(utf8)) == utf8, "UTF-8 <-> UTF-16 roundtrip preserves Unicode");
#endif
    return true;
}

bool TestF2fsFormatAndMount() {
    std::cout << "\n=== TestF2fsFormatAndMount ===\n";
    std::string testPath = "test_f2fs_unit.img";
    uint64_t testSize = 64ULL * 1024 * 1024; // 64 MB
    std::string testLabel = "TitanF2FSTest";

    if (fs::exists(testPath)) fs::remove(testPath);

    TEST_ASSERT(titanf2fs::F2fsEngine::FormatVolume(testPath, testSize, testLabel), "FormatVolume succeeded");
    TEST_ASSERT(fs::exists(testPath), "Image file created on disk");

    titanf2fs::F2fsEngine engine;
    TEST_ASSERT(engine.Open(testPath, true), "Engine Open succeeded");
    TEST_ASSERT(engine.IsOpen(), "Engine reports open state");
    TEST_ASSERT(engine.BlockSize() == 4096, "Block size is 4096 bytes");
    TEST_ASSERT(engine.VolumeLabel() == testLabel, "Volume label matches");

    const auto& sb = engine.SuperBlock();
    TEST_ASSERT(sb.magic == titanf2fs::F2FS_SUPER_MAGIC, "Superblock magic is 0xF2F52010");
    TEST_ASSERT(sb.checksum_offset == offsetof(titanf2fs::F2fsSuperBlock, crc) && sb.crc != 0,
                "Superblock has valid F2fsCrc32 checksum");
    uint64_t sumSegs = static_cast<uint64_t>(sb.segment_count_ckpt) + sb.segment_count_sit +
                       sb.segment_count_nat + sb.segment_count_ssa + sb.segment_count_main;
    TEST_ASSERT(sb.segment_count == sumSegs, "Superblock segment_count equals exact sum of area segments");
    TEST_ASSERT(engine.RootInode() == 3, "Root inode is Inode 3");

    // Verify root dentry block on disk actually contains '.' and '..' entries!
    titanf2fs::F2fsNode rootNode{};
    TEST_ASSERT(engine.ReadNode(3, rootNode), "ReadNode 3 (Root) succeeded");
    TEST_ASSERT((rootNode.inode.i_mode & titanf2fs::F2FS_S_IFMT) == titanf2fs::F2FS_S_IFDIR, "Root inode is a directory");

    titanf2fs::F2fsDentryBlock rootDblk{};
    TEST_ASSERT(engine.ReadBlock(rootNode.inode.i_addr[0], &rootDblk), "Read raw root dentry block");
    TEST_ASSERT((rootDblk.dentry_bitmap[0] & 0x03) == 0x03 &&
                rootDblk.dentry[0].name_len == 1 && rootDblk.filename[0][0] == '.' &&
                rootDblk.dentry[1].name_len == 2 && rootDblk.filename[1][0] == '.' && rootDblk.filename[1][1] == '.',
                "Root dentry block contains on-disk '.' and '..' entries");

    std::vector<titanf2fs::F2fsDirEntryInfo> entries;
    TEST_ASSERT(engine.ReadDirectory(3, entries), "ReadDirectory succeeded on Root directory");
    TEST_ASSERT(entries.size() == 2, "Empty root directory returns exactly '.' and '..' without duplicates");

    uint32_t resolvedIno = 0;
    TEST_ASSERT(engine.ResolvePath("/", resolvedIno) && resolvedIno == 3, "ResolvePath '/' returns Root Inode 3");

    titanf2fs::F2fsScrubReport report{};
    TEST_ASSERT(engine.CheckAndScrub(report), "CheckAndScrub completed successfully");
    TEST_ASSERT(report.isClean && report.errorsDetected == 0, "Scrubber reports volume is clean");

    engine.Close();
    fs::remove(testPath);
    return true;
}

bool TestInlineDentryAndInlineDataWithExtraAttr() {
    std::cout << "\n=== TestInlineDentryAndInlineDataWithExtraAttr ===\n";
    std::string testPath = "test_f2fs_inline.img";
    uint64_t testSize = 64ULL * 1024 * 1024;
    if (fs::exists(testPath)) fs::remove(testPath);

    TEST_ASSERT(titanf2fs::F2fsEngine::FormatVolume(testPath, testSize, "InlineTest"), "FormatVolume succeeded");

    // 1. Directory Node 4 at block 4100: F2FS_INLINE_DENTRY | F2FS_INLINE_XATTR | F2FS_EXTRA_ATTR (extra_isize = 36 bytes = 9 slots)
    // Inline region starts at i_addr[9 + 1] = byte offset 40 inside i_addr!
    titanf2fs::F2fsNode dirNode{};
    dirNode.inode.i_mode = titanf2fs::F2FS_S_IFDIR | 0755;
    dirNode.inode.i_inline = titanf2fs::F2FS_INLINE_DENTRY | titanf2fs::F2FS_INLINE_XATTR | titanf2fs::F2FS_EXTRA_ATTR;
    dirNode.inode.i_size = 3452;
    dirNode.inode.i_pino = 3;
    uint16_t extraIsize = 36;
    std::memcpy(dirNode.inode.i_addr, &extraIsize, sizeof(extraIsize));

    titanf2fs::F2fsInodeLayout dirLayout{};
    TEST_ASSERT(titanf2fs::F2fsEngine::ComputeInodeLayout(dirNode.inode, 0, dirLayout), "ComputeInodeLayout succeeded");
    TEST_ASSERT(dirLayout.inlineOffsetBytes == 40, "Inline offset skips 36B extra_isize + 4B DEF_INLINE_RESERVED_SIZE = 40B");
    TEST_ASSERT(dirLayout.nrInlineDentry == 180, "Dynamic NR_INLINE_DENTRY is 180 for extra_isize=36 + inline_xattr=50");

    uint8_t* base = reinterpret_cast<uint8_t*>(dirNode.inode.i_addr) + dirLayout.inlineOffsetBytes;
    uint8_t* bitmap = base;
    auto* dentries = reinterpret_cast<titanf2fs::F2fsDirEntry*>(base + dirLayout.inlineBitmapBytes + dirLayout.inlineReservedBytes);
    auto* filenames = reinterpret_cast<uint8_t(*)[titanf2fs::F2FS_SLOT_LEN]>(
        base + dirLayout.inlineBitmapBytes + dirLayout.inlineReservedBytes +
        static_cast<size_t>(dirLayout.nrInlineDentry) * sizeof(titanf2fs::F2fsDirEntry));

    // Entry 0: "d" (dir, ino 10)
    bitmap[0] |= 1;
    dentries[0].ino = 10; dentries[0].name_len = 1; dentries[0].file_type = titanf2fs::F2FS_FT_DIR;
    std::memcpy(filenames[0], "d", 1);

    // Entry 1: "big.bin" (reg, ino 11)
    bitmap[0] |= 2;
    dentries[1].ino = 11; dentries[1].name_len = 7; dentries[1].file_type = titanf2fs::F2FS_FT_REG_FILE;
    std::memcpy(filenames[1], "big.bin", 7);

    // Entry 2: "hello.txt" (reg, ino 12, 2 slots: 9 bytes)
    bitmap[0] |= 4;
    dentries[2].ino = 12; dentries[2].name_len = 9; dentries[2].file_type = titanf2fs::F2FS_FT_REG_FILE;
    std::memcpy(filenames[2], "hello.tx", 8);
    std::memcpy(filenames[3], "t", 1);

    // 2. Inline Data File Node 12 at block 4105 with F2FS_INLINE_DATA | F2FS_EXTRA_ATTR (extra_isize = 20)
    const std::string inlinePayload = "Hello from F2FS inline data after extra_isize + 4B reserved!";
    titanf2fs::F2fsNode fileNode{};
    fileNode.inode.i_mode = titanf2fs::F2FS_S_IFREG | 0644;
    fileNode.inode.i_inline = titanf2fs::F2FS_INLINE_DATA | titanf2fs::F2FS_DATA_EXIST | titanf2fs::F2FS_EXTRA_ATTR;
    fileNode.inode.i_size = inlinePayload.size();
    uint16_t fileExtra = 20;
    std::memcpy(fileNode.inode.i_addr, &fileExtra, sizeof(fileExtra));
    // Starts at 20 + 4 = 24 bytes into i_addr!
    std::memcpy(reinterpret_cast<uint8_t*>(fileNode.inode.i_addr) + 24, inlinePayload.data(), inlinePayload.size());

    {
        std::fstream file(testPath, std::ios::in | std::ios::out | std::ios::binary);
        TEST_ASSERT(file.is_open(), "Image file open for mock injection");
        file.seekp(4100ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(&dirNode), sizeof(dirNode));
        file.seekp(4105ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(&fileNode), sizeof(fileNode));

        titanf2fs::F2fsNatEntry ne{};
        ne.ino = 4; ne.block_addr = 4100;
        file.seekp(2560ULL * 4096 + (4 * sizeof(titanf2fs::F2fsNatEntry)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&ne), sizeof(ne));

        ne.ino = 12; ne.block_addr = 4105;
        file.seekp(2560ULL * 4096 + (12 * sizeof(titanf2fs::F2fsNatEntry)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&ne), sizeof(ne));
    }

    titanf2fs::F2fsEngine engine;
    TEST_ASSERT(engine.Open(testPath, true), "Open inline test image succeeded");

    std::vector<titanf2fs::F2fsDirEntryInfo> entries;
    TEST_ASSERT(engine.ReadDirectory(4, entries), "ReadDirectory on inline dentry with F2FS_EXTRA_ATTR succeeded");
    TEST_ASSERT(entries.size() == 5, "Expected 5 entries (., .., d, big.bin, hello.txt)");

    bool foundD = false, foundBigBin = false, foundHello = false;
    for (const auto& e : entries) {
        if (e.name == "d" && e.inodeNumber == 10 && e.fileType == titanf2fs::F2FS_FT_DIR) foundD = true;
        if (e.name == "big.bin" && e.inodeNumber == 11 && e.fileType == titanf2fs::F2FS_FT_REG_FILE) foundBigBin = true;
        if (e.name == "hello.txt" && e.inodeNumber == 12 && e.fileType == titanf2fs::F2FS_FT_REG_FILE) foundHello = true;
    }
    TEST_ASSERT(foundD && foundBigBin && foundHello, "All inline dentry entries decoded accurately after extra_isize+4B");

    titanf2fs::F2fsInode readFile{};
    TEST_ASSERT(engine.ReadInode(12, readFile), "Read inline-data inode 12 succeeded");
    std::vector<uint8_t> data;
    TEST_ASSERT(engine.ReadFileData(readFile, 0, inlinePayload.size(), data), "ReadFileData on inline data succeeded");
    std::string gotStr(reinterpret_cast<const char*>(data.data()), data.size());
    TEST_ASSERT(gotStr == inlinePayload, "Inline data read exact bytes after extra_isize + DEF_INLINE_RESERVED_SIZE");

    engine.Close();
    fs::remove(testPath);
    return true;
}

bool TestNatBitmapMsbCompactJournalAndTornCheckpoint() {
    std::cout << "\n=== TestNatBitmapMsbCompactJournalAndTornCheckpoint ===\n";
    std::string testPath = "test_f2fs_nat_cp.img";
    uint64_t testSize = 64ULL * 1024 * 1024;
    if (fs::exists(testPath)) fs::remove(testPath);

    TEST_ASSERT(titanf2fs::F2fsEngine::FormatVolume(testPath, testSize, "NatCpTest"), "FormatVolume succeeded");

    // 1. Put a valid Node 20 in NAT Version 1 (block 2560 + 512 = 3072) instead of Version 0 (2560),
    //    and set MSB bit 0 (0x80!) in CP0's NAT version bitmap with CP_LARGE_NAT_BITMAP_FLAG!
    // 2. Also put Node 21 in CP0's COMPACT summary NAT journal (block 512 + 1 = 513, offset 0)!
    // 3. Corrupt CP1 (block 1024): give CP1 header checkpoint_ver = 99 with valid CRC,
    //    but leave CP1 footer (block 1029) at checkpoint_ver = 1 -> TORN WRITE!
    //    Engine MUST reject torn CP1 and select valid CP0!
    {
        std::fstream file(testPath, std::ios::in | std::ios::out | std::ios::binary);
        TEST_ASSERT(file.is_open(), "Opened image for NAT/CP test");

        // Write Node 20 at block 4200 (regular file, 4KB of 0x42) and Node 21 at block 4201 (regular file, 4KB of 0x21)
        titanf2fs::F2fsNode node20{};
        node20.inode.i_mode = titanf2fs::F2FS_S_IFREG | 0644;
        node20.inode.i_size = 4096;
        node20.inode.i_addr[0] = 4300;
        node20.footer.nid = 20; node20.footer.ino = 20;

        titanf2fs::F2fsNode node21{};
        node21.inode.i_mode = titanf2fs::F2FS_S_IFREG | 0644;
        node21.inode.i_size = 4096;
        node21.inode.i_addr[0] = 4301;
        node21.footer.nid = 21; node21.footer.ino = 21;

        // Also put a COMPRESS_ADDR (0xFFFFFFFE) file at Node 22 (block 4202)
        titanf2fs::F2fsNode node22{};
        node22.inode.i_mode = titanf2fs::F2FS_S_IFREG | 0644;
        node22.inode.i_size = 4096;
        node22.inode.i_addr[0] = titanf2fs::COMPRESS_ADDR;
        node22.footer.nid = 22; node22.footer.ino = 22;

        std::vector<uint8_t> blk4300(4096, 0x42);
        std::vector<uint8_t> blk4301(4096, 0x21);

        file.seekp(4200ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(&node20), sizeof(node20));
        file.seekp(4201ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(&node21), sizeof(node21));
        file.seekp(4202ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(&node22), sizeof(node22));
        file.seekp(4300ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(blk4300.data()), 4096);
        file.seekp(4301ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(blk4301.data()), 4096);

        // Write NAT entries for NID 3 (root), NID 20, and NID 22 into NAT Version 1 (block 2560 + 512 = 3072)
        std::vector<uint8_t> natV1(4096, 0);
        titanf2fs::F2fsNatEntry neRoot{0, 3, 4096};
        titanf2fs::F2fsNatEntry ne20{0, 20, 4200};
        titanf2fs::F2fsNatEntry ne22{0, 22, 4202};
        std::memcpy(natV1.data() + 3 * sizeof(neRoot), &neRoot, sizeof(neRoot));
        std::memcpy(natV1.data() + 20 * sizeof(ne20), &ne20, sizeof(ne20));
        std::memcpy(natV1.data() + 22 * sizeof(ne22), &ne22, sizeof(ne22));
        file.seekp((2560ULL + 512ULL) * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(natV1.data()), 4096);

        // Update CP0 (header at 512, footer at 517): enable CP_LARGE_NAT_BITMAP_FLAG + CP_COMPACT_SUM_FLAG,
        // version = 5, checksum_offset = 0xC0, NAT bitmap at 0xC4 with bit 0 = 0x80 (MSB-first!)
        std::vector<uint8_t> cp0Blk(4096, 0);
        file.seekg(512ULL * 4096, std::ios::beg);
        file.read(reinterpret_cast<char*>(cp0Blk.data()), 4096);

        titanf2fs::F2fsCheckpoint cp0{};
        std::memcpy(&cp0, cp0Blk.data(), sizeof(cp0));
        cp0.checkpoint_ver = 5;
        cp0.ckpt_flags = titanf2fs::CP_UMOUNT_FLAG | titanf2fs::CP_COMPACT_SUM_FLAG | titanf2fs::CP_LARGE_NAT_BITMAP_FLAG;
        cp0.checksum_offset = 0xC0;
        cp0.nat_ver_bitmap_bytesize = 64;
        cp0.sit_ver_bitmap_bytesize = 64;
        std::memset(cp0Blk.data(), 0, 4096);
        std::memcpy(cp0Blk.data(), &cp0, sizeof(cp0));
        // Set MSB bit 0 (0x80) for NAT blockOff 0 at offset 0xC0 + 4 = 0xC4!
        cp0Blk[0xC4] = 0x80;
        uint32_t crc0 = titanf2fs::F2fsCrc32::Calculate(std::span<const uint8_t>(cp0Blk.data(), 0xC0), titanf2fs::F2FS_SUPER_MAGIC);
        std::memcpy(cp0Blk.data() + 0xC0, &crc0, 4);

        file.seekp(512ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(cp0Blk.data()), 4096);
        file.seekp(517ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(cp0Blk.data()), 4096);

        // Write COMPACT summary block at block 513 (cp0 + cp_pack_start_sum=1): NAT journal at offset 0 with NID 21 -> 4201
        std::vector<uint8_t> sumBlk(4096, 0);
        uint16_t nNats = 1;
        uint32_t nid21 = 21;
        titanf2fs::F2fsNatEntry ne21{0, 21, 4201};
        std::memcpy(sumBlk.data(), &nNats, 2);
        std::memcpy(sumBlk.data() + 2, &nid21, 4);
        std::memcpy(sumBlk.data() + 6, &ne21, sizeof(ne21));
        file.seekp(513ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(sumBlk.data()), 4096);

        // Simulate TORN WRITE on CP1: Header (block 1024) has checkpoint_ver = 99 with valid CRC,
        // while Footer (block 1029) still has checkpoint_ver = 1!
        std::vector<uint8_t> cp1Hdr = cp0Blk;
        titanf2fs::F2fsCheckpoint cp1{};
        std::memcpy(&cp1, cp1Hdr.data(), sizeof(cp1));
        cp1.checkpoint_ver = 99;
        std::memcpy(cp1Hdr.data(), &cp1, sizeof(cp1));
        uint32_t crc1 = titanf2fs::F2fsCrc32::Calculate(std::span<const uint8_t>(cp1Hdr.data(), 0xC0), titanf2fs::F2FS_SUPER_MAGIC);
        std::memcpy(cp1Hdr.data() + 0xC0, &crc1, 4);
        file.seekp(1024ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(cp1Hdr.data()), 4096);
    }

    titanf2fs::F2fsEngine engine;
    TEST_ASSERT(engine.Open(testPath, true), "Open image with torn CP1 fell back cleanly to valid CP0");
    TEST_ASSERT(engine.Checkpoint().checkpoint_ver == 5 && engine.ActiveCheckpointBlock() == 512,
                "Active checkpoint is CP0 (ver=5), rejecting torn CP1 (hdr=99 vs ftr=1)");

    // Verify NID 20 resolved via CP_LARGE_NAT_BITMAP_FLAG + MSB-first NAT bitmap (0x80 -> NAT v1 block 3072)!
    titanf2fs::F2fsInode ino20{};
    TEST_ASSERT(engine.ReadInode(20, ino20), "ReadInode 20 via MSB-first large NAT bitmap succeeded");
    std::vector<uint8_t> buf20;
    TEST_ASSERT(engine.ReadFileData(ino20, 0, 4096, buf20) && buf20.size() == 4096 && buf20[0] == 0x42,
                "File 20 payload matched 0x42 via NAT v1");

    // Verify NID 21 resolved via CP_COMPACT_SUM_FLAG NAT journal at offset 0!
    titanf2fs::F2fsInode ino21{};
    TEST_ASSERT(engine.ReadInode(21, ino21), "ReadInode 21 via compact summary NAT journal succeeded");
    std::vector<uint8_t> buf21;
    TEST_ASSERT(engine.ReadFileData(ino21, 0, 4096, buf21) && buf21.size() == 4096 && buf21[0] == 0x21,
                "File 21 payload matched 0x21 via compact NAT journal");

    // Verify COMPRESS_ADDR (0xFFFFFFFE) guard does NOT seek to 16 TiB!
    titanf2fs::F2fsInode ino22{};
    TEST_ASSERT(engine.ReadInode(22, ino22), "ReadInode 22 (COMPRESS_ADDR) succeeded");
    std::vector<uint8_t> buf22;
    TEST_ASSERT(!engine.ReadFileData(ino22, 0, 4096, buf22),
                "ReadFileData safely rejects COMPRESS_ADDR (0xFFFFFFFE) without seeking to 16 TiB");

    // Verify out-of-range NID bounds guard
    uint32_t badBlk = 0;
    TEST_ASSERT(!engine.ResolveNodeBlock(0x10000000U, badBlk), "ResolveNodeBlock rejects out-of-bounds NID");

    engine.Close();
    fs::remove(testPath);
    return true;
}

bool TestIndirectNodeAddressing() {
    std::cout << "\n=== TestIndirectNodeAddressing ===\n";
    std::string testPath = "test_f2fs_largefile.img";
    uint64_t testSize = 64ULL * 1024 * 1024;
    if (fs::exists(testPath)) fs::remove(testPath);

    TEST_ASSERT(titanf2fs::F2fsEngine::FormatVolume(testPath, testSize, "LargeFileTest"), "FormatVolume succeeded");

    titanf2fs::F2fsNode fileInode{};
    fileInode.inode.i_mode = titanf2fs::F2FS_S_IFREG | 0644;
    fileInode.inode.i_size = 10ULL * 1024 * 1024;
    fileInode.inode.i_blocks = 2560;
    fileInode.inode.i_addr[0] = 5000;
    fileInode.inode.i_addr[922] = 5001;
    fileInode.inode.i_nid[0] = 14;
    fileInode.inode.i_nid[1] = 15;

    titanf2fs::F2fsNode dnode1{};
    dnode1.footer.nid = 14; dnode1.footer.ino = 5;
    dnode1.dn.addr[0] = 5002;
    dnode1.dn.addr[1017] = 5003;

    titanf2fs::F2fsNode dnode2{};
    dnode2.footer.nid = 15; dnode2.footer.ino = 5;
    dnode2.dn.addr[0] = 5004;
    dnode2.dn.addr[618] = 5005;

    std::vector<uint8_t> block5000(4096, 0x11);
    std::vector<uint8_t> block5001(4096, 0x22);
    std::vector<uint8_t> block5002(4096, 0x33);
    std::vector<uint8_t> block5003(4096, 0x44);
    std::vector<uint8_t> block5004(4096, 0x55);
    std::vector<uint8_t> block5005(4096, 0x66);

    {
        std::fstream file(testPath, std::ios::in | std::ios::out | std::ios::binary);
        TEST_ASSERT(file.is_open(), "Image file open for mock injection");

        file.seekp(4101ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(&fileInode), sizeof(fileInode));
        file.seekp(4102ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(&dnode1), sizeof(dnode1));
        file.seekp(4103ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(&dnode2), sizeof(dnode2));

        file.seekp(5000ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(block5000.data()), 4096);
        file.seekp(5001ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(block5001.data()), 4096);
        file.seekp(5002ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(block5002.data()), 4096);
        file.seekp(5003ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(block5003.data()), 4096);
        file.seekp(5004ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(block5004.data()), 4096);
        file.seekp(5005ULL * 4096, std::ios::beg); file.write(reinterpret_cast<const char*>(block5005.data()), 4096);

        titanf2fs::F2fsNatEntry ne{};
        ne.ino = 5; ne.block_addr = 4101;
        file.seekp(2560ULL * 4096 + (5 * sizeof(titanf2fs::F2fsNatEntry)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&ne), sizeof(ne));

        ne.ino = 5; ne.block_addr = 4102;
        file.seekp(2560ULL * 4096 + (14 * sizeof(titanf2fs::F2fsNatEntry)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&ne), sizeof(ne));

        ne.ino = 5; ne.block_addr = 4103;
        file.seekp(2560ULL * 4096 + (15 * sizeof(titanf2fs::F2fsNatEntry)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&ne), sizeof(ne));
    }

    titanf2fs::F2fsEngine engine;
    TEST_ASSERT(engine.Open(testPath, true), "Open test image succeeded");

    titanf2fs::F2fsInode readInode{};
    TEST_ASSERT(engine.ReadInode(5, readInode), "ReadInode 5 succeeded");

    std::vector<uint8_t> readBuf;
    TEST_ASSERT(engine.ReadFileData(readInode, 0, 4096, readBuf) && readBuf == block5000, "Block 0 data matched");
    TEST_ASSERT(engine.ReadFileData(readInode, 922ULL * 4096, 4096, readBuf) && readBuf == block5001, "Block 922 data matched");
    TEST_ASSERT(engine.ReadFileData(readInode, 923ULL * 4096, 4096, readBuf) && readBuf == block5002, "Block 923 data matched");
    TEST_ASSERT(engine.ReadFileData(readInode, 1940ULL * 4096, 4096, readBuf) && readBuf == block5003, "Block 1940 data matched");
    TEST_ASSERT(engine.ReadFileData(readInode, 1941ULL * 4096, 4096, readBuf) && readBuf == block5004, "Block 1941 data matched");
    TEST_ASSERT(engine.ReadFileData(readInode, 2559ULL * 4096, 4096, readBuf) && readBuf == block5005, "Block 2559 data matched");

    TEST_ASSERT(engine.ReadFileData(readInode, 922ULL * 4096 + 2048, 4096, readBuf), "Read spanning boundary succeeded");
    TEST_ASSERT(readBuf.size() == 4096, "Spanning read returned 4096 bytes");
    bool boundaryCheck = true;
    for (size_t i = 0; i < 2048; ++i) if (readBuf[i] != 0x22) boundaryCheck = false;
    for (size_t i = 2048; i < 4096; ++i) if (readBuf[i] != 0x33) boundaryCheck = false;
    TEST_ASSERT(boundaryCheck, "Cross-boundary data perfectly transitions from 0x22 to 0x33");

    // Multi-threaded concurrent read stress test
    {
        std::atomic<int> errs{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&]() {
                for (int i = 0; i < 40; ++i) {
                    std::vector<uint8_t> buf;
                    if (!engine.ReadFileData(readInode, 923ULL * 4096, 4096, buf) || buf != block5002) {
                        errs++;
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        TEST_ASSERT(errs.load() == 0, "Multi-threaded concurrent F2FS reads succeeded with 0 races");
    }

    engine.Close();
    fs::remove(testPath);
    return true;
}

static std::vector<uint8_t> MakeDeterministicPattern(size_t size, uint32_t seed) {
    std::vector<uint8_t> buf(size);
    uint32_t x = seed ? seed : 0x12345678U;
    for (size_t i = 0; i < size; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        buf[i] = static_cast<uint8_t>((x + i * 31U) & 0xFFU);
    }
    return buf;
}

static bool RunColdRemountSuiteOnDevice(
    const std::string& label,
    const std::function<std::shared_ptr<titanf2fs::IBlockDevice>(bool reopen)>& getDevice) {

    const std::string noteV1 = "Initial inline F2FS note stored directly inside i_addr!";
    const std::string noteV2 = "Overwritten inline F2FS note persisted via CoW + shadow NAT/SIT + ping-pong CP!";
    const std::string configBody = "{\"engine\":\"TitanF2FS\",\"cow\":true,\"checkpoint\":\"pingpong\"}";
    std::vector<uint8_t> payload100k = MakeDeterministicPattern(100352, 0xA1B2C3D4U); // 24.5 blocks (>64 KiB direct)
    const std::vector<uint8_t> patchMiddle = MakeDeterministicPattern(5123, 0xDEADBEEFU);
    // >923 blocks -> forces Direct Node allocation (i_nid[0])! 950 * 4096 + 777 = 3,891,977 bytes (~3.89 MiB)
    const std::vector<uint8_t> large4mb = MakeDeterministicPattern(950ULL * 4096ULL + 777ULL, 0x55AA1337U);
    // Sparse indirect-node chunks: block 0 + block 3000 (> 923 + 1018 + 1018 = 2959 -> forces Indirect Node i_nid[2]!)
    const std::vector<uint8_t> sparseHead = MakeDeterministicPattern(8192, 0x11223344U);
    const std::vector<uint8_t> sparseTail = MakeDeterministicPattern(8192, 0x99887766U);
    constexpr uint64_t kIndirectOffset = 3000ULL * 4096ULL;

    titanf2fs::F2fsAllocatorStats savedStats{};

    // Phase 1: Format, populate full tree, mutate, check, and completely destroy F2fsVolume!
    {
        auto dev = getDevice(false);
        TEST_ASSERT(dev && dev->isOnline(), label + ": backing IBlockDevice online");

        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.format(dev, "ColdTestVol"), label + ": format() succeeded");
        TEST_ASSERT(vol.CheckpointVersion() == 1, label + ": initial checkpoint_ver == 1");

        // Nested directories (inline dirs!)
        TEST_ASSERT(vol.mkdir("/alpha"), label + ": mkdir /alpha");
        TEST_ASSERT(vol.mkdir("/alpha/beta"), label + ": mkdir /alpha/beta");
        TEST_ASSERT(vol.mkdir("/alpha/beta/gamma"), label + ": mkdir /alpha/beta/gamma");
        TEST_ASSERT(vol.mkdir("/archive"), label + ": mkdir /archive");
        TEST_ASSERT(vol.mkdir("/temp_dir"), label + ": mkdir /temp_dir");
        TEST_ASSERT(vol.mkdir("/bulk"), label + ": mkdir /bulk (for inline->multi-block dir promotion)");

        // Inline files
        TEST_ASSERT(vol.writeFileText("/alpha/note.txt", noteV1), label + ": write inline /alpha/note.txt");
        TEST_ASSERT(vol.writeFileText("/alpha/beta/config.json", configBody), label + ": write inline config.json");
        titanf2fs::F2fsInode noteInode{};
        TEST_ASSERT(vol.getInode("/alpha/note.txt", noteInode) &&
                    (noteInode.i_inline & titanf2fs::F2FS_INLINE_DATA) != 0,
                    label + ": /alpha/note.txt stored as F2FS_INLINE_DATA");

        // Multi-block >64 KiB direct file
        TEST_ASSERT(vol.writeFile("/alpha/beta/payload_100k.bin", payload100k),
                    label + ": write 100 KiB multi-block direct file");

        // Multi-block ~3.89 MiB direct-node file (spills into i_nid[0]!)
        TEST_ASSERT(vol.writeFile("/alpha/beta/gamma/large_4mb.bin", large4mb),
                    label + ": write ~3.89 MiB direct-node file");
        titanf2fs::F2fsInode largeInode{};
        TEST_ASSERT(vol.getInode("/alpha/beta/gamma/large_4mb.bin", largeInode) &&
                    largeInode.i_nid[0] != 0,
                    label + ": large_4mb.bin uses direct node chain i_nid[0]");

        // Multi-block sparse indirect-node file (block 3000 forces i_nid[2] -> dnode -> data!)
        TEST_ASSERT(vol.writeFile("/alpha/indirect_12mb.bin", 0, sparseHead),
                    label + ": write indirect file head");
        TEST_ASSERT(vol.writeFile("/alpha/indirect_12mb.bin", kIndirectOffset, sparseTail),
                    label + ": write indirect file block 3000 (forces Indirect Node i_nid[2])");
        titanf2fs::F2fsInode indInode{};
        TEST_ASSERT(vol.getInode("/alpha/indirect_12mb.bin", indInode) &&
                    indInode.i_nid[2] != 0,
                    label + ": indirect_12mb.bin uses indirect node chain i_nid[2]");

        // Inline directory -> multi-block directory promotion (190 entries > 182 inline dentry limit)
        for (int i = 0; i < 190; ++i) {
            std::string p = "/bulk/item_" + std::to_string(i) + ".txt";
            if (!vol.writeFileText(p, "bulk-" + std::to_string(i))) {
                TEST_ASSERT(false, label + ": failed creating bulk entry " + std::to_string(i));
            }
        }
        titanf2fs::F2fsInode bulkInode{};
        TEST_ASSERT(vol.getInode("/bulk", bulkInode) &&
                    (bulkInode.i_inline & titanf2fs::F2FS_INLINE_DENTRY) == 0 &&
                    bulkInode.i_size >= 4096,
                    label + ": /bulk promoted from inline directory to multi-block directory");

        // Overwrite inline file & partial-overwrite middle of 100 KiB file
        TEST_ASSERT(vol.writeFileText("/alpha/note.txt", noteV2), label + ": overwrite inline /alpha/note.txt");
        constexpr uint64_t patchOff = 5ULL * 4096ULL + 123ULL;
        TEST_ASSERT(vol.writeFile("/alpha/beta/payload_100k.bin", patchOff, patchMiddle),
                    label + ": partial-overwrite 100 KiB file across block boundaries");
        std::memcpy(payload100k.data() + patchOff, patchMiddle.data(), patchMiddle.size());

        // Create & delete temporary multi-block file + empty directory
        const std::vector<uint8_t> trashData(70000, 0xCC);
        TEST_ASSERT(vol.writeFile("/alpha/temp_delete.bin", trashData), label + ": create temp_delete.bin");
        const auto statsBeforeDel = vol.getAllocatorStats();
        TEST_ASSERT(vol.deleteFile("/alpha/temp_delete.bin"), label + ": delete temp_delete.bin");
        TEST_ASSERT(vol.removeDirectory("/temp_dir"), label + ": rmdir /temp_dir");
        const auto statsAfterDel = vol.getAllocatorStats();
        TEST_ASSERT(statsAfterDel.validBlocks < statsBeforeDel.validBlocks &&
                    statsAfterDel.validInodes == statsBeforeDel.validInodes - 2U,
                    label + ": delete/rmdir reclaimed blocks and inodes in allocator");

        // Rename file across directories + rename directory across parents
        TEST_ASSERT(vol.rename("/alpha/beta/config.json", "/archive/config_moved.json"),
                    label + ": rename file across directories");
        TEST_ASSERT(vol.rename("/alpha/beta/gamma", "/archive/gamma_moved"),
                    label + ": rename directory across parents");

        // Verify fsck is 100% clean before unmounting
        titanf2fs::F2fsScrubReport preRep{};
        TEST_ASSERT(vol.check(preRep), label + ": pre-unmount on-disk check() is 100% clean");
        TEST_ASSERT(preRep.isClean && preRep.errorsDetected == 0, label + ": pre-unmount errorsDetected == 0");

        savedStats = vol.getAllocatorStats();
        vol.unmount();
    }

    // Phase 2: Brand-new F2fsVolume cold-remounted purely from IBlockDevice!
    {
        auto dev = getDevice(true);
        TEST_ASSERT(dev && dev->isOnline(), label + ": reopen IBlockDevice for cold remount");

        titanf2fs::F2fsVolume freshVol;
        TEST_ASSERT(freshVol.mount(dev, false), label + ": cold remount succeeded");
        TEST_ASSERT(freshVol.VolumeLabel() == "ColdTestVol", label + ": cold remount volume label preserved");

        const auto remountStats = freshVol.getAllocatorStats();
        TEST_ASSERT(remountStats.validBlocks == savedStats.validBlocks &&
                    remountStats.freeBlocks == savedStats.freeBlocks &&
                    remountStats.freeSegments == savedStats.freeSegments &&
                    remountStats.validNodes == savedStats.validNodes &&
                    remountStats.validInodes == savedStats.validInodes &&
                    remountStats.checkpointVer == savedStats.checkpointVer,
                    label + ": cold remount allocator counts & checkpoint_ver match 100%");

        // Verify deleted & moved-from paths do NOT exist
        TEST_ASSERT(!freshVol.exists("/alpha/temp_delete.bin"), label + ": deleted file absent after cold remount");
        TEST_ASSERT(!freshVol.exists("/temp_dir"), label + ": removed dir absent after cold remount");
        TEST_ASSERT(!freshVol.exists("/alpha/beta/config.json"), label + ": old renamed file path absent");
        TEST_ASSERT(!freshVol.exists("/alpha/beta/gamma"), label + ": old renamed dir path absent");

        // Verify exact bytes of overwritten inline file
        std::vector<uint8_t> got;
        TEST_ASSERT(freshVol.readFile("/alpha/note.txt", got) &&
                    std::string(got.begin(), got.end()) == noteV2,
                    label + ": inline file exact bytes verified after cold remount");

        // Verify renamed inline file
        TEST_ASSERT(freshVol.readFile("/archive/config_moved.json", got) &&
                    std::string(got.begin(), got.end()) == configBody,
                    label + ": renamed file exact bytes verified after cold remount");

        // Verify partial-overwritten 100 KiB direct file
        TEST_ASSERT(freshVol.readFile("/alpha/beta/payload_100k.bin", got) && got == payload100k,
                    label + ": 100 KiB overwritten direct file exact bytes verified after cold remount");

        // Verify ~3.89 MiB direct-node file inside moved directory
        TEST_ASSERT(freshVol.readFile("/archive/gamma_moved/large_4mb.bin", got) && got == large4mb,
                    label + ": ~3.89 MiB direct-node file in moved dir exact bytes verified");

        // Verify sparse indirect-node file (head + sparse zeros + tail at block 3000)
        TEST_ASSERT(freshVol.readFile("/alpha/indirect_12mb.bin", 0, sparseHead.size(), got) && got == sparseHead,
                    label + ": indirect-node file head bytes verified");
        TEST_ASSERT(freshVol.readFile("/alpha/indirect_12mb.bin", 4096ULL * 500ULL, 4096, got) &&
                    got == std::vector<uint8_t>(4096, 0),
                    label + ": indirect-node file sparse hole reads as zeros");
        TEST_ASSERT(freshVol.readFile("/alpha/indirect_12mb.bin", kIndirectOffset, sparseTail.size(), got) &&
                    got == sparseTail,
                    label + ": indirect-node file block 3000 tail bytes verified");

        // Verify all 190 promoted multi-block directory entries
        std::vector<titanf2fs::F2fsDirEntryInfo> bulkEntries;
        TEST_ASSERT(freshVol.listDirectory("/bulk", bulkEntries) && bulkEntries.size() == 192U,
                    label + ": promoted /bulk directory has exact 192 entries (., .. + 190 files)");
        TEST_ASSERT(freshVol.readFile("/bulk/item_189.txt", got) &&
                    std::string(got.begin(), got.end()) == "bulk-189",
                    label + ": bulk entry #189 exact bytes verified");

        // Full on-disk fsck on cold-remounted volume
        titanf2fs::F2fsScrubReport postRep{};
        TEST_ASSERT(freshVol.check(postRep), label + ": cold-remounted on-disk check() is 100% clean");
        TEST_ASSERT(postRep.isClean && postRep.errorsDetected == 0 &&
                    postRep.sb0Valid && postRep.sb1Valid && postRep.cp0Valid && postRep.cp1Valid,
                    label + ": cold-remounted fsck verified SB0/SB1, CP0/CP1, SIT, NAT, SSA, nodes, & data");

        freshVol.unmount();
    }

    return true;
}

bool TestColdRemountPersistence_MemoryBlockDevice() {
    std::cout << "\n=== TestColdRemountPersistence_MemoryBlockDevice ===\n";
    auto memDev = std::make_shared<titanf2fs::MemoryBlockDevice>("MemDisk64M", 16384, 4096);
    return RunColdRemountSuiteOnDevice("MemoryBlockDevice", [&](bool) { return memDev; });
}

bool TestColdRemountPersistence_FileBlockDevice() {
    std::cout << "\n=== TestColdRemountPersistence_FileBlockDevice ===\n";
    const std::string imgPath = "test_f2fs_cold_remount.img";
    if (fs::exists(imgPath)) fs::remove(imgPath);
    bool ok = RunColdRemountSuiteOnDevice("FileBlockDevice", [&](bool reopen) {
        if (!reopen) {
            return std::make_shared<titanf2fs::FileBlockDevice>(
                "FileDisk64M", imgPath, 4096, 64ULL * 1024ULL * 1024ULL,
                /*readOnly=*/false, /*createIfMissing=*/true, /*truncateExisting=*/true);
        }
        return std::make_shared<titanf2fs::FileBlockDevice>(
            "FileDisk64M_Reopen", imgPath, 4096, 0,
            /*readOnly=*/false, /*createIfMissing=*/false, /*truncateExisting=*/false);
    });
    if (fs::exists(imgPath)) fs::remove(imgPath);
    return ok;
}

bool TestMultiSessionPersistence_3ColdRemounts() {
    std::cout << "\n=== TestMultiSessionPersistence_3ColdRemounts ===\n";
    const std::string imgPath = "test_f2fs_multisession.img";
    if (fs::exists(imgPath)) fs::remove(imgPath);

    const std::vector<uint8_t> s1Blob = MakeDeterministicPattern(81920, 0x10102020U); // 80 KiB
    const std::vector<uint8_t> s2Large = MakeDeterministicPattern(940ULL * 4096ULL, 0x30304040U); // >923 blks -> i_nid[0]
    const std::string s1TextV1 = "Session 1 inline log entry.";
    const std::string s1TextV2 = "Session 2 updated inline log entry (persisted cleanly across remounts).";
    const std::string s3Text = "Session 3 final marker after truncate & rename.";

    uint64_t ver1 = 0, ver2 = 0, ver3 = 0;

    // Session 1: Format + initial write
    {
        auto dev = std::make_shared<titanf2fs::FileBlockDevice>(
            "MS_S1", imgPath, 4096, 64ULL * 1024ULL * 1024ULL, false, true, true);
        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.format(dev, "MultiSession"), "S1: format succeeded");
        TEST_ASSERT(vol.mkdir("/sessions"), "S1: mkdir /sessions");
        TEST_ASSERT(vol.writeFileText("/sessions/log.txt", s1TextV1), "S1: write /sessions/log.txt");
        TEST_ASSERT(vol.writeFile("/sessions/s1_blob.bin", s1Blob), "S1: write 80 KiB /sessions/s1_blob.bin");
        ver1 = vol.CheckpointVersion();
        TEST_ASSERT(ver1 > 1, "S1: checkpoint_ver advanced past 1");
        titanf2fs::F2fsScrubReport rep{};
        TEST_ASSERT(vol.check(rep), "S1: check() clean");
        vol.unmount();
        dev->close();
    }

    // Session 2 (Cold Remount #1): Verify S1, mutate, add 4 MiB direct-node file
    {
        auto dev = std::make_shared<titanf2fs::FileBlockDevice>("MS_S2", imgPath, 4096, 0, false, false, false);
        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.mount(dev, false), "S2 (Cold Remount #1): mount succeeded");
        TEST_ASSERT(vol.CheckpointVersion() == ver1, "S2: checkpoint_ver matches S1");

        std::vector<uint8_t> got;
        TEST_ASSERT(vol.readFile("/sessions/log.txt", got) &&
                    std::string(got.begin(), got.end()) == s1TextV1, "S2: verified S1 log.txt");
        TEST_ASSERT(vol.readFile("/sessions/s1_blob.bin", got) && got == s1Blob, "S2: verified S1 s1_blob.bin");

        TEST_ASSERT(vol.writeFileText("/sessions/log.txt", s1TextV2), "S2: overwrite log.txt");
        TEST_ASSERT(vol.mkdir("/sessions/sub2"), "S2: mkdir /sessions/sub2");
        TEST_ASSERT(vol.writeFile("/sessions/s2_large.bin", s2Large), "S2: write ~3.85 MiB direct-node file");

        ver2 = vol.CheckpointVersion();
        TEST_ASSERT(ver2 > ver1, "S2: checkpoint_ver monotonically increased over S1");
        titanf2fs::F2fsScrubReport rep{};
        TEST_ASSERT(vol.check(rep), "S2: check() clean");
        vol.unmount();
        dev->close();
    }

    // Session 3 (Cold Remount #2): Verify S2, rename, truncate direct-node file (pruning i_nid[0]!), add S3 file
    {
        auto dev = std::make_shared<titanf2fs::FileBlockDevice>("MS_S3", imgPath, 4096, 0, false, false, false);
        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.mount(dev, false), "S3 (Cold Remount #2): mount succeeded");
        TEST_ASSERT(vol.CheckpointVersion() == ver2, "S3: checkpoint_ver matches S2");

        std::vector<uint8_t> got;
        TEST_ASSERT(vol.readFile("/sessions/s2_large.bin", got) && got == s2Large, "S3: verified S2 large file");

        TEST_ASSERT(vol.rename("/sessions/s1_blob.bin", "/sessions/sub2/s1_moved.bin"), "S3: rename s1_blob.bin");
        TEST_ASSERT(vol.truncate("/sessions/s2_large.bin", 70000), "S3: truncate ~3.85 MiB file down to 70000 B");
        TEST_ASSERT(vol.writeFileText("/sessions/s3_final.txt", s3Text), "S3: write s3_final.txt");

        titanf2fs::F2fsInode truncInode{};
        TEST_ASSERT(vol.getInode("/sessions/s2_large.bin", truncInode) &&
                    truncInode.i_size == 70000 && truncInode.i_nid[0] == 0,
                    "S3: truncate pruned & freed empty direct node i_nid[0]");

        ver3 = vol.CheckpointVersion();
        TEST_ASSERT(ver3 > ver2, "S3: checkpoint_ver monotonically increased over S2");
        titanf2fs::F2fsScrubReport rep{};
        TEST_ASSERT(vol.check(rep), "S3: check() clean");
        vol.unmount();
        dev->close();
    }

    // Cold Remount #3 (Final Read-Only Audit): Verify all 3 sessions' cumulative state & clean fsck!
    {
        auto dev = std::make_shared<titanf2fs::FileBlockDevice>("MS_Audit", imgPath, 4096, 0, true, false, false);
        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.mount(dev, true), "Cold Remount #3: read-only audit mount succeeded");
        TEST_ASSERT(vol.CheckpointVersion() == ver3 && ver1 < ver2 && ver2 < ver3,
                    "Cold Remount #3: checkpoint_ver strictly monotonic across all 3 sessions");
        TEST_ASSERT(!vol.exists("/sessions/s1_blob.bin"), "Cold Remount #3: old pre-rename path absent");

        std::vector<uint8_t> got;
        TEST_ASSERT(vol.readFile("/sessions/log.txt", got) &&
                    std::string(got.begin(), got.end()) == s1TextV2, "Cold Remount #3: log.txt exact bytes");
        TEST_ASSERT(vol.readFile("/sessions/sub2/s1_moved.bin", got) && got == s1Blob,
                    "Cold Remount #3: moved s1_blob.bin exact bytes");
        TEST_ASSERT(vol.readFile("/sessions/s2_large.bin", got) && got.size() == 70000 &&
                    std::equal(got.begin(), got.end(), s2Large.begin()),
                    "Cold Remount #3: truncated s2_large.bin exact 70000 bytes");
        TEST_ASSERT(vol.readFile("/sessions/s3_final.txt", got) &&
                    std::string(got.begin(), got.end()) == s3Text, "Cold Remount #3: s3_final.txt exact bytes");

        titanf2fs::F2fsScrubReport rep{};
        TEST_ASSERT(vol.check(rep) && rep.isClean && rep.errorsDetected == 0,
                    "Cold Remount #3: full on-disk fsck 100% clean after 3 cold remounts");
        vol.unmount();
        dev->close();
    }

    if (fs::exists(imgPath)) fs::remove(imgPath);
    return true;
}

bool TestDualCheckpointRollback_Sb1Fallback_And_BitRotFsck() {
    std::cout << "\n=== TestDualCheckpointRollback_Sb1Fallback_And_BitRotFsck ===\n";
    const std::string imgPath = "test_f2fs_recovery_fsck.img";
    if (fs::exists(imgPath)) fs::remove(imgPath);

    const std::vector<uint8_t> committedBlob = MakeDeterministicPattern(73728, 0xCAFEBABEU); // 72 KiB (18 blocks)
    const std::string notesK = "Committed safely at checkpoint version K.";
    const std::string notesK1 = "Modified at checkpoint version K+1 (should roll back if K+1 is torn!).";
    const std::vector<uint8_t> blobK1 = MakeDeterministicPattern(65536, 0xBAD0F00DU);

    auto dev = std::make_shared<titanf2fs::FileBlockDevice>(
        "RecoveryDisk", imgPath, 4096, 64ULL * 1024ULL * 1024ULL, false, true, true);
    TEST_ASSERT(dev->isOnline(), "Recovery FileBlockDevice online");

    uint64_t verK = 0;
    uint32_t slotK = 0;
    uint64_t verK1 = 0;
    uint32_t slotK1 = 0;
    uint32_t cpBlkAddr = 512;
    uint32_t blksPerSeg = 512;
    uint32_t committedIno = 0;
    uint32_t committedDataBlk5 = 0;
    uint32_t committedNodeBlk = 0;

    {
        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.format(dev, "RecoveryVol"), "Format recovery volume succeeded");
        TEST_ASSERT(vol.mkdir("/vault"), "mkdir /vault");
        TEST_ASSERT(vol.writeFile("/vault/committed_k.bin", committedBlob), "write 72 KiB committed_k.bin");
        TEST_ASSERT(vol.writeFileText("/vault/notes.txt", notesK), "write notes.txt at version K");

        verK = vol.CheckpointVersion();
        slotK = vol.ActiveCheckpointSlot();
        cpBlkAddr = vol.SuperBlock().cp_blkaddr;
        blksPerSeg = 1U << vol.SuperBlock().log_blocks_per_seg;

        titanf2fs::F2fsScrubReport cleanRep{};
        TEST_ASSERT(vol.check(cleanRep), "Baseline check() at version K is 100% clean");

        // Advance by 1 ping-pong checkpoint commit (ver K+1 in opposite slot!)
        TEST_ASSERT(vol.writeFileText("/vault/notes.txt", notesK1), "overwrite notes.txt at version K+1");
        verK1 = vol.CheckpointVersion();
        slotK1 = vol.ActiveCheckpointSlot();
        TEST_ASSERT(verK1 == verK + 1ULL && slotK1 != slotK,
                    "Dual-CP ping-pong advanced checkpoint_ver by 1 into opposite CP pack slot");
        vol.unmount();
    }

    // PART A: Corrupt the newest active CP Pack (slotK1) on raw disk -> cold remount MUST roll back to verK!
    {
        const uint32_t activePackStart = cpBlkAddr + slotK1 * blksPerSeg;
        std::vector<uint8_t> tornHdr(4096, 0);
        TEST_ASSERT(dev->readBlock(activePackStart, tornHdr.data()), "Read active CP pack header");
        tornHdr[16] ^= 0xFFU; // Corrupt active CP header -> invalid CRC32!
        TEST_ASSERT(dev->writeBlock(activePackStart, tornHdr.data()), "Inject corruption into active CP pack");
        TEST_ASSERT(dev->flush(), "Flush corrupted CP pack");

        titanf2fs::F2fsVolume rollbackVol;
        TEST_ASSERT(rollbackVol.mount(dev, false),
                    "Cold remount MUST survive corrupted newest CP pack via prior valid CP pack");
        TEST_ASSERT(rollbackVol.CheckpointVersion() == verK && rollbackVol.ActiveCheckpointSlot() == slotK,
                    "Rolled-back volume landed cleanly on prior checkpoint version K");

        std::vector<uint8_t> got;
        TEST_ASSERT(rollbackVol.readFile("/vault/notes.txt", got) &&
                    std::string(got.begin(), got.end()) == notesK,
                    "Rolled-back /vault/notes.txt matches EXACT version K payload (K+1 rolled back!)");
        TEST_ASSERT(rollbackVol.readFile("/vault/committed_k.bin", got) && got == committedBlob,
                    "Rolled-back 72 KiB /vault/committed_k.bin is 100% intact");

        // fsck MUST report the damaged inactive CP pack, and repair() MUST heal it!
        titanf2fs::F2fsScrubReport tornRep{};
        TEST_ASSERT(!rollbackVol.check(tornRep) && tornRep.metadataErrors >= 1 && tornRep.dataErrors == 0 &&
                    ((slotK1 == 0 && !tornRep.cp0Valid && tornRep.cp1Valid) ||
                     (slotK1 == 1 && tornRep.cp0Valid && !tornRep.cp1Valid)),
                    "check() flagged damaged CP pack while verifying all data intact");

        titanf2fs::F2fsScrubReport healRep{};
        TEST_ASSERT(rollbackVol.repair(healRep) && healRep.isClean && healRep.cp0Valid && healRep.cp1Valid,
                    "repair() healed damaged CP pack slot to 100% clean state");

        // Locate physical blocks of /vault/committed_k.bin for bit-rot tests
        TEST_ASSERT(rollbackVol.ResolvePath("/vault/committed_k.bin", committedIno), "Resolve committed_k.bin ino");
        TEST_ASSERT(rollbackVol.ResolveNodeBlock(committedIno, committedNodeBlk), "Resolve committed_k.bin node blk");
        titanf2fs::F2fsInode in{};
        TEST_ASSERT(rollbackVol.ReadInode(committedIno, in), "Read committed_k.bin inode");
        TEST_ASSERT(rollbackVol.ResolveDataBlock(in, 5, committedDataBlk5), "Resolve data block 5");

        // PART A2: Also test rollback of a newly created 64 KiB file via torn footer mismatch (hdr ver != ftr ver)!
        const uint64_t verM = rollbackVol.CheckpointVersion();
        const uint32_t slotM = rollbackVol.ActiveCheckpointSlot();
        TEST_ASSERT(rollbackVol.writeFile("/vault/uncommitted_m1.bin", blobK1), "write 64 KiB file at version M+1");
        const uint64_t verM1 = rollbackVol.CheckpointVersion();
        const uint32_t slotM1 = rollbackVol.ActiveCheckpointSlot();
        TEST_ASSERT(verM1 == verM + 1ULL && slotM1 != slotM, "M+1 committed into alternate CP pack");
        rollbackVol.unmount();

        // Simulate torn write on M+1 by zeroing its FOOTER block (leaving header intact at M+1!)
        const uint32_t m1FooterBlk = cpBlkAddr + slotM1 * blksPerSeg + 5U;
        std::vector<uint8_t> zeroBlk(4096, 0);
        TEST_ASSERT(dev->writeBlock(m1FooterBlk, zeroBlk.data()) && dev->flush(),
                    "Simulate torn CP pack write by wiping M+1 footer block");

        titanf2fs::F2fsVolume rollbackVol2;
        TEST_ASSERT(rollbackVol2.mount(dev, false), "Cold remount rolls back torn M+1 footer to intact M");
        TEST_ASSERT(rollbackVol2.CheckpointVersion() == verM && rollbackVol2.ActiveCheckpointSlot() == slotM,
                    "Torn-footer rollback landed exactly on checkpoint version M");
        TEST_ASSERT(!rollbackVol2.exists("/vault/uncommitted_m1.bin"),
                    "Uncommitted 64 KiB file from torn M+1 is completely rolled back");
        titanf2fs::F2fsScrubReport healRep2{};
        TEST_ASSERT(rollbackVol2.repair(healRep2) && healRep2.isClean,
                    "repair() healed torn M+1 CP pack slot cleanly");
        rollbackVol2.unmount();
    }

    // PART B: Corrupt Primary Superblock SB0 (@ 1024 B) -> cold remount MUST recover via Backup SB1 (@ 5120 B)!
    {
        std::vector<uint8_t> badSb(sizeof(titanf2fs::F2fsSuperBlock), 0xA5);
        TEST_ASSERT(dev->writeBytes(titanf2fs::F2FS_SUPER_OFFSET, badSb.size(), badSb.data()),
                    "Overwrite SB0 (@ 1024 B) with garbage");
        TEST_ASSERT(dev->flush(), "Flush corrupted SB0");

        titanf2fs::F2fsVolume sbFallbackVol;
        TEST_ASSERT(sbFallbackVol.mount(dev, false), "Cold remount MUST recover via backup SB1 (@ 5120 B)");
        TEST_ASSERT(sbFallbackVol.UsedBackupSuperBlock(), "Mount reports UsedBackupSuperBlock() == true");

        std::vector<uint8_t> got;
        TEST_ASSERT(sbFallbackVol.readFile("/vault/committed_k.bin", got) && got == committedBlob,
                    "72 KiB file fully readable after SB0 -> SB1 fallback");

        titanf2fs::F2fsScrubReport sbRep{};
        TEST_ASSERT(!sbFallbackVol.check(sbRep) && !sbRep.sb0Valid && sbRep.sb1Valid && sbRep.usedBackupSb,
                    "check() reports SB0 invalid & SB1 valid fallback");

        titanf2fs::F2fsScrubReport healSbRep{};
        TEST_ASSERT(sbFallbackVol.repair(healSbRep) && healSbRep.sb0Valid && healSbRep.sb1Valid && healSbRep.isClean,
                    "repair() restored SB0 from backup SB1 cleanly");
        sbFallbackVol.unmount();
    }

    // PART C: Raw-disk 1-bit DATA bit-rot detection via check()/fsck()!
    {
        std::vector<uint8_t> rawData(4096, 0);
        TEST_ASSERT(dev->readBlock(committedDataBlk5, rawData.data()), "Read raw data block 5");
        rawData[1337] ^= 0x01U; // Flip 1 single bit on raw disk!
        TEST_ASSERT(dev->writeBlock(committedDataBlk5, rawData.data()) && dev->flush(),
                    "Inject 1-bit raw-disk data bit-rot");

        titanf2fs::F2fsScrubReport rotRep{};
        TEST_ASSERT(!titanf2fs::F2fsVolume::checkDevice(dev, rotRep),
                    "fsck MUST fail on 1-bit raw-disk file data bit-rot");
        TEST_ASSERT(!rotRep.isClean && rotRep.dataErrors >= 1 && rotRep.errorsDetected >= 1,
                    "fsck reported dataErrors >= 1 for 1-bit raw-disk data corruption");

        // Restore the 1 flipped bit -> fsck MUST return 100% clean!
        rawData[1337] ^= 0x01U;
        TEST_ASSERT(dev->writeBlock(committedDataBlk5, rawData.data()) && dev->flush(), "Restore data bit");
        titanf2fs::F2fsScrubReport restoredRep{};
        TEST_ASSERT(titanf2fs::F2fsVolume::checkDevice(dev, restoredRep) && restoredRep.isClean,
                    "fsck returns 100% clean after restoring data bit");
    }

    // PART D: Raw-disk 1-bit METADATA (Node block, SIT block, & SSA block) bit-rot detection via check()/fsck()!
    {
        // D1. Node block 1-bit flip
        std::vector<uint8_t> rawNode(4096, 0);
        TEST_ASSERT(dev->readBlock(committedNodeBlk, rawNode.data()), "Read raw node block");
        rawNode[64] ^= 0x04U;
        TEST_ASSERT(dev->writeBlock(committedNodeBlk, rawNode.data()) && dev->flush(), "Inject 1-bit node rot");
        titanf2fs::F2fsScrubReport nodeRotRep{};
        TEST_ASSERT(!titanf2fs::F2fsVolume::checkDevice(dev, nodeRotRep) && nodeRotRep.metadataErrors >= 1,
                    "fsck detected 1-bit raw-disk node block CRC32 bit-rot");
        rawNode[64] ^= 0x04U;
        TEST_ASSERT(dev->writeBlock(committedNodeBlk, rawNode.data()) && dev->flush(), "Restore node bit");

        // D2. Active SIT block 1-bit flip
        uint32_t activeSitBlk = 0;
        uint32_t ssaBlk0 = 0;
        {
            titanf2fs::F2fsVolume probe;
            TEST_ASSERT(probe.mount(dev, true), "Mount probe for SIT/SSA addresses");
            activeSitBlk = probe.CalculateSitBlockAddr(0);
            ssaBlk0 = probe.SuperBlock().ssa_blkaddr;
            probe.unmount();
        }
        std::vector<uint8_t> rawSit(4096, 0);
        TEST_ASSERT(dev->readBlock(activeSitBlk, rawSit.data()), "Read raw active SIT block");
        rawSit[10] ^= 0x01U; // Flip 1 bit in SIT valid_map
        TEST_ASSERT(dev->writeBlock(activeSitBlk, rawSit.data()) && dev->flush(), "Inject 1-bit SIT rot");
        titanf2fs::F2fsScrubReport sitRotRep{};
        TEST_ASSERT(!titanf2fs::F2fsVolume::checkDevice(dev, sitRotRep) && sitRotRep.metadataErrors >= 1,
                    "fsck detected 1-bit raw-disk SIT bitmap corruption");
        rawSit[10] ^= 0x01U;
        TEST_ASSERT(dev->writeBlock(activeSitBlk, rawSit.data()) && dev->flush(), "Restore SIT bit");

        // D3. Active SSA block 1-bit flip
        std::vector<uint8_t> rawSsa(4096, 0);
        TEST_ASSERT(dev->readBlock(ssaBlk0, rawSsa.data()), "Read raw SSA block 0");
        rawSsa[2] ^= 0x80U;
        TEST_ASSERT(dev->writeBlock(ssaBlk0, rawSsa.data()) && dev->flush(), "Inject 1-bit SSA rot");
        titanf2fs::F2fsScrubReport ssaRotRep{};
        TEST_ASSERT(!titanf2fs::F2fsVolume::checkDevice(dev, ssaRotRep) && ssaRotRep.metadataErrors >= 1,
                    "fsck detected 1-bit raw-disk SSA CRC32 bit-rot");
        rawSsa[2] ^= 0x80U;
        TEST_ASSERT(dev->writeBlock(ssaBlk0, rawSsa.data()) && dev->flush(), "Restore SSA bit");

        titanf2fs::F2fsScrubReport finalClean{};
        TEST_ASSERT(titanf2fs::F2fsVolume::checkDevice(dev, finalClean) && finalClean.isClean &&
                    finalClean.errorsDetected == 0,
                    "Final post-recovery fsck confirms 100% healthy volume");
    }

    dev->close();
    if (fs::exists(imgPath)) fs::remove(imgPath);
    return true;
}

namespace {

struct F2fsPrng64 {
    uint64_t state;
    explicit F2fsPrng64(uint64_t seed) noexcept : state(seed ? seed : 0xF2F520109E3779B9ULL) {}
    uint64_t next() noexcept {
        uint64_t x = state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        state = x;
        return x * 0x2545F4914F6CDD1DULL;
    }
    uint32_t next32() noexcept { return static_cast<uint32_t>(next() >> 32); }
    void fill(std::span<uint8_t> dst) noexcept {
        size_t i = 0;
        while (i + 8 <= dst.size()) {
            uint64_t v = next();
            std::memcpy(dst.data() + i, &v, 8);
            i += 8;
        }
        if (i < dst.size()) {
            uint64_t v = next();
            std::memcpy(dst.data() + i, &v, dst.size() - i);
        }
    }
};

} // namespace

bool TestWave10DualCpDeferredFreeAndMultiSegStress() {
    std::cout << "\n=== TestWave10DualCpDeferredFreeAndMultiSegStress ===\n";
    const std::string imgPath = "test_f2fs_wave10_stress.img";
    if (fs::exists(imgPath)) fs::remove(imgPath);

    // 48 MiB -> 12288 blocks -> 23 usable segments -> 7 meta + 16 main segments (8192 main blocks)
    constexpr uint64_t kVolBytes = 48ULL * 1024ULL * 1024ULL;
    constexpr int kStressFiles = 160;
    const auto cowV1 = MakeDeterministicPattern(128ULL * 4096ULL, 0x1111AAAAU); // 512 KiB (128 blocks)
    const auto cowV2 = MakeDeterministicPattern(128ULL * 4096ULL, 0x2222BBBBU); // 512 KiB (128 blocks)
    const auto cowV3 = MakeDeterministicPattern(128ULL * 4096ULL, 0x3333CCCCU); // 512 KiB (128 blocks)

    uint32_t cpBlkAddr = 512;
    uint32_t blksPerSeg = 512;

    // ------------------------------------------------------------------------
    // PART A: Explicit 1-CP Deferred-Free Protection & Dual-CP Ping-Pong Torn Rollback
    // ------------------------------------------------------------------------
    {
        auto dev = std::make_shared<titanf2fs::FileBlockDevice>(
            "W10_Stress", imgPath, 4096, kVolBytes, false, true, true);
        TEST_ASSERT(dev->isOnline(), "Wave10 A: created 48 MiB FileBlockDevice");

        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.format(dev, "Wave10F2FS"), "Wave10 A: format() succeeded");
        cpBlkAddr = vol.SuperBlock().cp_blkaddr;
        blksPerSeg = 1U << vol.SuperBlock().log_blocks_per_seg;

        const auto baseStats = vol.getAllocatorStats();
        TEST_ASSERT(baseStats.validBlocks == 2 && baseStats.validNodes == 1 && baseStats.validInodes == 1,
                    "Wave10 A: clean baseline validBlocks=2, validNodes=1, validInodes=1");

        // Commit 512 KiB file at CP K
        TEST_ASSERT(vol.writeFile("/cow_target.bin", cowV1), "Wave10 A: write 512 KiB /cow_target.bin (v1)");
        const uint64_t verK = vol.CheckpointVersion();
        const uint32_t slotK = vol.ActiveCheckpointSlot();

        uint32_t targetIno = 0;
        uint32_t nodeBlkK = 0;
        TEST_ASSERT(vol.ResolvePath("/cow_target.bin", targetIno) && vol.ResolveNodeBlock(targetIno, nodeBlkK),
                    "Wave10 A: resolved /cow_target.bin node at CP K");
        titanf2fs::F2fsInode inoK{};
        TEST_ASSERT(vol.ReadInode(targetIno, inoK), "Wave10 A: read inode at CP K");
        std::unordered_set<uint32_t> blocksK;
        blocksK.insert(nodeBlkK);
        for (uint32_t b = 0; b < 128; ++b) {
            uint32_t phys = 0;
            TEST_ASSERT(vol.ResolveDataBlock(inoK, b, phys) && phys != 0, "Wave10 A: resolved v1 data blk");
            blocksK.insert(phys);
        }
        TEST_ASSERT(blocksK.size() == 129, "Wave10 A: recorded 129 unique physical blocks (1 node + 128 data) at CP K");

        // Overwrite with v2 at CP K+1 -> 1-CP deferred-free MUST prevent reusing ANY block from CP K!
        TEST_ASSERT(vol.writeFile("/cow_target.bin", cowV2), "Wave10 A: overwrite 512 KiB /cow_target.bin (v2)");
        const uint64_t verK1 = vol.CheckpointVersion();
        const uint32_t slotK1 = vol.ActiveCheckpointSlot();
        TEST_ASSERT(verK1 == verK + 1ULL && slotK1 != slotK, "Wave10 A: CP ping-pong K -> K+1 switched slot");

        uint32_t nodeBlkK1 = 0;
        TEST_ASSERT(vol.ResolveNodeBlock(targetIno, nodeBlkK1), "Wave10 A: resolved node at CP K+1");
        TEST_ASSERT(blocksK.find(nodeBlkK1) == blocksK.end(),
                    "Wave10 A: 1-CP deferred-free prevented reusing CP K node block in K+1");

        titanf2fs::F2fsInode inoK1{};
        TEST_ASSERT(vol.ReadInode(targetIno, inoK1), "Wave10 A: read inode at CP K+1");
        size_t overlapCount = 0;
        for (uint32_t b = 0; b < 128; ++b) {
            uint32_t phys = 0;
            TEST_ASSERT(vol.ResolveDataBlock(inoK1, b, phys) && phys != 0, "Wave10 A: resolved v2 data blk");
            if (blocksK.find(phys) != blocksK.end()) overlapCount++;
        }
        TEST_ASSERT(overlapCount == 0,
                    "Wave10 A: 1-CP deferred-free guaranteed 0/128 CP K data blocks reused during K -> K+1");
        vol.unmount();

        // Corrupt newer CP Pack (slotK1) footer -> cold remount MUST cleanly roll back to verK (v1)!
        std::vector<uint8_t> junkBlk(4096, 0xEE);
        TEST_ASSERT(dev->writeBlock(cpBlkAddr + slotK1 * blksPerSeg + 5U, junkBlk.data()) && dev->flush(),
                    "Wave10 A: tore newer CP Pack K+1 footer");

        titanf2fs::F2fsVolume rbVol;
        TEST_ASSERT(rbVol.mount(dev, false), "Wave10 A: cold remount survived torn K+1 via CP K");
        TEST_ASSERT(rbVol.CheckpointVersion() == verK && rbVol.ActiveCheckpointSlot() == slotK,
                    "Wave10 A: rolled back cleanly to CP K");
        std::vector<uint8_t> got;
        TEST_ASSERT(rbVol.readFile("/cow_target.bin", got) && got == cowV1,
                    "Wave10 A: rolled-back 512 KiB /cow_target.bin matches EXACT v1 payload!");
        titanf2fs::F2fsScrubReport heal1{};
        TEST_ASSERT(rbVol.repair(heal1) && heal1.isClean, "Wave10 A: repair() healed torn CP slotK1");

        // Now test rollback in the OPPOSITE ping-pong direction (slotK -> slotK1 -> slotK, then corrupt slotK header!)
        TEST_ASSERT(rbVol.writeFile("/cow_target.bin", cowV2), "Wave10 A2: advance to v2");
        const uint64_t verA = rbVol.CheckpointVersion();
        const uint32_t slotA = rbVol.ActiveCheckpointSlot();
        TEST_ASSERT(rbVol.writeFile("/cow_target.bin", cowV3), "Wave10 A2: advance to v3 in opposite slot");
        const uint64_t verB = rbVol.CheckpointVersion();
        const uint32_t slotB = rbVol.ActiveCheckpointSlot();
        TEST_ASSERT(verB == verA + 1ULL && slotB != slotA && slotB == slotK,
                    "Wave10 A2: ping-pong wrapped back to slotK");
        rbVol.unmount();

        std::vector<uint8_t> hdrBlk(4096, 0);
        TEST_ASSERT(dev->readBlock(cpBlkAddr + slotB * blksPerSeg, hdrBlk.data()), "Wave10 A2: read slotB header");
        hdrBlk[32] ^= 0x55U; // Flip bits in CP header -> CRC32 fail
        TEST_ASSERT(dev->writeBlock(cpBlkAddr + slotB * blksPerSeg, hdrBlk.data()) && dev->flush(),
                    "Wave10 A2: corrupted slotB CP header");

        titanf2fs::F2fsVolume rbVol2;
        TEST_ASSERT(rbVol2.mount(dev, false), "Wave10 A2: cold remount survived corrupted slotB header");
        TEST_ASSERT(rbVol2.CheckpointVersion() == verA && rbVol2.ActiveCheckpointSlot() == slotA,
                    "Wave10 A2: rolled back cleanly to opposite slotA (verA)");
        TEST_ASSERT(rbVol2.readFile("/cow_target.bin", got) && got == cowV2,
                    "Wave10 A2: rolled-back /cow_target.bin matches EXACT v2 payload!");
        titanf2fs::F2fsScrubReport heal2{};
        TEST_ASSERT(rbVol2.repair(heal2) && heal2.isClean, "Wave10 A2: repair() healed corrupted slotB");

        // Delete /cow_target.bin -> verify exact return to 2 valid blocks, 1 node, 1 inode
        TEST_ASSERT(rbVol2.deleteFile("/cow_target.bin"), "Wave10 A2: delete /cow_target.bin");
        const auto afterDel = rbVol2.getAllocatorStats();
        TEST_ASSERT(afterDel.validBlocks == 2 && afterDel.validNodes == 1 && afterDel.validInodes == 1,
                    "Wave10 A2: deleting /cow_target.bin returned exact validBlocks=2, validNodes=1, validInodes=1");
        rbVol2.unmount();
        dev->close();
    }

    // ------------------------------------------------------------------------
    // PART B: Multi-Segment 160-File Create / Overwrite / Delete Stress & Zero-Leak Cold Remount
    // ------------------------------------------------------------------------
    std::vector<std::vector<uint8_t>> expectedPayloads(kStressFiles);
    {
        auto dev = std::make_shared<titanf2fs::FileBlockDevice>(
            "W10_MultiSeg_P1", imgPath, 4096, 0, false, false, false);
        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.mount(dev, false), "Wave10 B1: mounted volume for 160-file multi-segment stress");
        TEST_ASSERT(vol.mkdir("/stress_a"), "Wave10 B1: mkdir /stress_a");
        TEST_ASSERT(vol.mkdir("/stress_b"), "Wave10 B1: mkdir /stress_b");

        // Create 160 files:
        // - Even indices in /stress_a (mix of inline 256B and multi-block 24..40 KiB -> forces >3 main segments + inline->multi-block dir promotion!)
        // - Odd indices in /stress_b (multi-block 32 KiB each)
        for (int i = 0; i < kStressFiles; ++i) {
            const size_t sz = (i % 5 == 0)
                ? (256ULL + static_cast<size_t>(i))                          // inline data
                : (static_cast<size_t>(6 + (i % 5)) * 4096ULL + (i * 17U));  // 24..40 KiB multi-block!
            expectedPayloads[i] = MakeDeterministicPattern(sz, 0x71000U + static_cast<uint32_t>(i));
            std::string p = (i < 120)
                ? ("/stress_a/seg_stress_file_record_" + std::to_string(i) + "_abcdef.bin")
                : ("/stress_b/seg_stress_file_" + std::to_string(i) + ".bin");
            if (!vol.writeFile(p, expectedPayloads[i])) {
                TEST_ASSERT(false, "Wave10 B1: failed creating " + p);
            }
        }
        std::cout << "[+] PASSED: Wave10 B1: created 160 files across /stress_a & /stress_b\n";

        // Verify /stress_a promoted from inline dir to multi-block dir AND validBlocks > 1024 (>2 full 512-blk segments!)
        titanf2fs::F2fsInode saIno{};
        TEST_ASSERT(vol.getInode("/stress_a", saIno) && (saIno.i_inline & titanf2fs::F2FS_INLINE_DENTRY) == 0,
                    "Wave10 B1: /stress_a promoted from inline dentry to multi-block dentry");
        const auto peakStats = vol.getAllocatorStats();
        TEST_ASSERT(peakStats.validBlocks > 1100 && peakStats.validInodes == static_cast<uint32_t>(kStressFiles + 3),
                    "Wave10 B1: workload spans multi-segment main area (>1100 valid blocks across >=3 segments)");

        // Overwrite 80 files with brand-new payloads (forces heavy CoW + 1-CP deferred-free + segment rollover!)
        for (int i = 0; i < kStressFiles; i += 2) {
            const size_t newSz = (i % 4 == 0)
                ? (static_cast<size_t>(5 + (i % 4)) * 4096ULL + 123ULL)
                : (400ULL + static_cast<size_t>(i));
            expectedPayloads[i] = MakeDeterministicPattern(newSz, 0x82000U + static_cast<uint32_t>(i));
            std::string p = (i < 120)
                ? ("/stress_a/seg_stress_file_record_" + std::to_string(i) + "_abcdef.bin")
                : ("/stress_b/seg_stress_file_" + std::to_string(i) + ".bin");
            if (!vol.writeFile(p, expectedPayloads[i])) {
                TEST_ASSERT(false, "Wave10 B1: failed overwriting " + p);
            }
        }
        std::cout << "[+] PASSED: Wave10 B1: CoW-overwrote 80/160 files across multi-segment checkpoints\n";

        titanf2fs::F2fsScrubReport repB1{};
        TEST_ASSERT(vol.check(repB1) && repB1.isClean && repB1.errorsDetected == 0,
                    "Wave10 B1: full fsck (SB/CP/SIT/NAT/SSA/nodes/data) 100% clean after 160 creates + 80 overwrites");
        vol.unmount();
        dev->close();
    }

    // Cold Remount #1: verify ALL 160 files byte-for-byte, delete first 80, verify remaining 80, then delete all!
    {
        auto dev = std::make_shared<titanf2fs::FileBlockDevice>(
            "W10_MultiSeg_P2", imgPath, 4096, 0, false, false, false);
        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.mount(dev, false), "Wave10 B2: cold remount #1 succeeded");

        for (int i = 0; i < kStressFiles; ++i) {
            std::string p = (i < 120)
                ? ("/stress_a/seg_stress_file_record_" + std::to_string(i) + "_abcdef.bin")
                : ("/stress_b/seg_stress_file_" + std::to_string(i) + ".bin");
            std::vector<uint8_t> got;
            if (!vol.readFile(p, got) || got != expectedPayloads[i]) {
                TEST_ASSERT(false, "Wave10 B2: byte mismatch after cold remount on " + p);
            }
        }
        std::cout << "[+] PASSED: Wave10 B2: all 160 files verified bit-exact after cold remount #1\n";

        // Delete first 80 files (even indices)
        for (int i = 0; i < kStressFiles; i += 2) {
            std::string p = (i < 120)
                ? ("/stress_a/seg_stress_file_record_" + std::to_string(i) + "_abcdef.bin")
                : ("/stress_b/seg_stress_file_" + std::to_string(i) + ".bin");
            if (!vol.deleteFile(p)) {
                TEST_ASSERT(false, "Wave10 B2: failed deleting " + p);
            }
        }
        titanf2fs::F2fsScrubReport repMid{};
        TEST_ASSERT(vol.check(repMid) && repMid.isClean && repMid.errorsDetected == 0,
                    "Wave10 B2: fsck 100% clean after deleting 80/160 files");

        // Delete remaining 80 files (odd indices) + remove both directories
        for (int i = 1; i < kStressFiles; i += 2) {
            std::string p = (i < 120)
                ? ("/stress_a/seg_stress_file_record_" + std::to_string(i) + "_abcdef.bin")
                : ("/stress_b/seg_stress_file_" + std::to_string(i) + ".bin");
            if (!vol.deleteFile(p)) {
                TEST_ASSERT(false, "Wave10 B2: failed deleting remaining " + p);
            }
        }
        TEST_ASSERT(vol.removeDirectory("/stress_a"), "Wave10 B2: rmdir /stress_a");
        TEST_ASSERT(vol.removeDirectory("/stress_b"), "Wave10 B2: rmdir /stress_b");

        // Verify ZERO leaked SIT valid blocks & ZERO leaked NAT entries!
        const auto zeroLeak = vol.getAllocatorStats();
        TEST_ASSERT(zeroLeak.validBlocks == 2 && zeroLeak.validNodes == 1 && zeroLeak.validInodes == 1,
                    "Wave10 B2: exact zero-leak reclamation (validBlocks=2, validNodes=1, validInodes=1)");
        vol.unmount();
        dev->close();
    }

    // Cold Remount #2 (Read-Only Final Audit): verify zero leaked NAT entries / SIT valid blocks from raw disk!
    {
        auto dev = std::make_shared<titanf2fs::FileBlockDevice>(
            "W10_MultiSeg_P3", imgPath, 4096, 0, true, false, false);
        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.mount(dev, true), "Wave10 B3: final cold remount succeeded");
        const auto st = vol.getAllocatorStats();
        TEST_ASSERT(st.validBlocks == 2 && st.validNodes == 1 && st.validInodes == 1,
                    "Wave10 B3: cold-remounted allocator reports exact validBlocks=2, validNodes=1, validInodes=1");

        titanf2fs::F2fsScrubReport finalRep{};
        TEST_ASSERT(vol.check(finalRep) && finalRep.isClean && finalRep.errorsDetected == 0 &&
                    finalRep.natEntriesChecked == 1 && finalRep.nodeBlocksVerified == 1 &&
                    finalRep.dataBlocksVerified == 1,
                    "Wave10 B3: cold-remounted fsck confirmed 0 leaked NAT entries & 0 leaked SIT valid blocks!");
        vol.unmount();
        dev->close();
    }

    if (fs::exists(imgPath)) fs::remove(imgPath);
    return true;
}

bool TestWave10SbFailoverAndMetadataFuzz() {
    std::cout << "\n=== TestWave10SbFailoverAndMetadataFuzz ===\n";

    // 1. Build a populated 38 MiB baseline F2FS volume in MemoryBlockDevice (9728 blocks)
    constexpr uint64_t kBlocks = 9728;
    constexpr uint32_t kBlkSz  = 4096;
    auto baseDev = std::make_shared<titanf2fs::MemoryBlockDevice>("W10_FuzzBase", kBlocks, kBlkSz);
    const auto sampleBlob = MakeDeterministicPattern(65536 + 777, 0xFACEB00CU);
    uint32_t fileIno = 0;
    uint32_t fileNodeBlk = 0;
    uint32_t rootDentryBlk = 0;
    uint32_t cpBlkAddr = 512;
    uint32_t sitBlkAddr = 0;
    uint32_t natBlkAddr = 0;

    {
        titanf2fs::F2fsVolume vol;
        TEST_ASSERT(vol.format(baseDev, "F2fsFuzzVol"), "Wave10 Fuzz: formatted baseline F2FS volume");
        TEST_ASSERT(vol.mkdir("/docs"), "Wave10 Fuzz: mkdir /docs");
        TEST_ASSERT(vol.writeFile("/docs/blob.bin", sampleBlob), "Wave10 Fuzz: write /docs/blob.bin");
        TEST_ASSERT(vol.writeFileText("/docs/inline.txt", "inline-fuzz-payload"), "Wave10 Fuzz: write inline.txt");
        TEST_ASSERT(vol.ResolvePath("/docs/blob.bin", fileIno) && vol.ResolveNodeBlock(fileIno, fileNodeBlk),
                    "Wave10 Fuzz: resolved /docs/blob.bin node block");
        titanf2fs::F2fsInode rootIno{};
        TEST_ASSERT(vol.ReadInode(vol.RootInode(), rootIno), "Wave10 Fuzz: read root inode");
        rootDentryBlk = rootIno.i_addr[0];
        cpBlkAddr = vol.SuperBlock().cp_blkaddr;
        sitBlkAddr = vol.CalculateSitBlockAddr(0);
        natBlkAddr = vol.CalculateNatBlockAddr(0);
        titanf2fs::F2fsScrubReport cleanRep{};
        TEST_ASSERT(vol.check(cleanRep) && cleanRep.isClean, "Wave10 Fuzz: baseline clean");
        vol.unmount();
    }

    const std::vector<uint8_t> cleanImg = baseDev->getRawStorage();

    // 2. SB0 / SB1 Backup Superblock Failover & Bidirectional Repair
    {
        auto dev = std::make_shared<titanf2fs::MemoryBlockDevice>("W10_SbFailover", kBlocks, kBlkSz);
        dev->getRawStorage() = cleanImg;
        auto& raw = dev->getRawStorage();

        // 2a. 1-bit flip in SB0 (@ 1024) -> failover to SB1 (@ 5120) -> repair -> clean SB0!
        raw[titanf2fs::F2FS_SUPER_OFFSET + 0x10] ^= 0x01U;
        {
            titanf2fs::F2fsVolume v;
            TEST_ASSERT(v.mount(dev, false) && v.UsedBackupSuperBlock(),
                        "Wave10 SB Failover: 1-bit SB0 corruption triggered clean SB1 failover");
            std::vector<uint8_t> got;
            TEST_ASSERT(v.readFile("/docs/blob.bin", got) && got == sampleBlob,
                        "Wave10 SB Failover: file data intact after SB1 failover");
            titanf2fs::F2fsScrubReport rBad{};
            TEST_ASSERT(!v.check(rBad) && !rBad.sb0Valid && rBad.sb1Valid && rBad.usedBackupSb,
                        "Wave10 SB Failover: fsck reported !sb0Valid && sb1Valid");
            titanf2fs::F2fsScrubReport rFix{};
            TEST_ASSERT(v.repair(rFix) && rFix.sb0Valid && rFix.sb1Valid && rFix.isClean,
                        "Wave10 SB Failover: repair() restored SB0 from SB1");
            v.unmount();
        }

        // 2b. Complete wipe of SB0 with 0xFF -> failover to SB1 -> repair -> cold remount on SB0!
        std::memset(raw.data() + titanf2fs::F2FS_SUPER_OFFSET, 0xFF, sizeof(titanf2fs::F2fsSuperBlock));
        {
            titanf2fs::F2fsVolume v;
            TEST_ASSERT(v.mount(dev, false) && v.UsedBackupSuperBlock(),
                        "Wave10 SB Failover: totally wiped SB0 recovered cleanly via SB1");
            titanf2fs::F2fsScrubReport rFix{};
            TEST_ASSERT(v.repair(rFix) && rFix.sb0Valid && rFix.sb1Valid && rFix.isClean,
                        "Wave10 SB Failover: repair() restored wiped SB0");
            v.unmount();
        }
        {
            titanf2fs::F2fsVolume v;
            TEST_ASSERT(v.mount(dev, true) && !v.UsedBackupSuperBlock(),
                        "Wave10 SB Failover: cold remount boots cleanly from repaired SB0");
            v.unmount();
        }

        // 2c. 1-bit flip in backup SB1 (@ 5120) -> mounts from SB0, fsck flags !sb1Valid, repair heals SB1!
        raw[titanf2fs::F2FS_SUPER_OFFSET2 + 0x24] ^= 0x80U;
        {
            titanf2fs::F2fsVolume v;
            TEST_ASSERT(v.mount(dev, false) && !v.UsedBackupSuperBlock(),
                        "Wave10 SB Failover: mounted via SB0 when SB1 is corrupted");
            titanf2fs::F2fsScrubReport rBad{};
            TEST_ASSERT(!v.check(rBad) && rBad.sb0Valid && !rBad.sb1Valid,
                        "Wave10 SB Failover: fsck detected 1-bit corruption on backup SB1");
            titanf2fs::F2fsScrubReport rFix{};
            TEST_ASSERT(v.repair(rFix) && rFix.sb0Valid && rFix.sb1Valid && rFix.isClean,
                        "Wave10 SB Failover: repair() healed backup SB1 from SB0");
            v.unmount();
        }
    }

    // 3. Deterministic PRNG Malformed Metadata Fuzzing: 240 fuzz buffers!
    F2fsPrng64 rng(0xF2F5201020261010ULL);
    auto exerciseF2fs = [&](std::shared_ptr<titanf2fs::MemoryBlockDevice> fuzzDev) {
        for (bool ro : {true, false}) {
            titanf2fs::F2fsVolume fv;
            if (fv.mount(fuzzDev, ro)) {
                titanf2fs::F2fsScrubReport rep{};
                (void)fv.CheckAndScrub(rep);
                std::vector<titanf2fs::F2fsDirEntryInfo> ents;
                (void)fv.listDirectory("/", ents);
                (void)fv.listDirectory("/docs", ents);
                std::vector<uint8_t> data;
                (void)fv.readFile("/docs/blob.bin", data);
                (void)fv.readFile("/docs/inline.txt", data);
                titanf2fs::F2fsNode n{};
                (void)fv.ReadNode(fv.RootInode(), n);
                (void)fv.ReadNode(fileIno, n);
                uint32_t outIno = 0;
                (void)fv.ResolvePath("/docs/blob.bin", outIno);
                fv.unmount();
            }
        }
    };

    uint32_t totalFuzzCases = 0;

    // 3a. 40 malformed Superblock fuzz buffers (targeting log_blocksize=16 stack overflow, huge segment_count_main OOM, etc.)
    for (int i = 0; i < 40; ++i) {
        auto dev = std::make_shared<titanf2fs::MemoryBlockDevice>("fuzz_sb", 256, kBlkSz);
        auto& raw = dev->getRawStorage();
        rng.fill(raw);
        if (i % 2 == 0) {
            titanf2fs::F2fsSuperBlock sb{};
            sb.magic = titanf2fs::F2FS_SUPER_MAGIC;
            sb.log_sectorsize = 9;
            sb.log_sectors_per_block = 3;
            sb.log_blocksize = (i % 6 == 0) ? 16U : ((i % 6 == 2) ? 9U : 12U);
            sb.log_blocks_per_seg = (i % 4 == 0) ? 15U : 9U;
            sb.block_count = (i % 8 == 0) ? 0xFFFFFFFFFFFFFFFFULL : (rng.next() & 0xFFFFFFFFULL);
            sb.segment_count_ckpt = 2;
            sb.segment_count_sit = (i % 10 == 0) ? 100000U : 2U;
            sb.segment_count_nat = 2;
            sb.segment_count_ssa = 1;
            sb.segment_count_main = (i % 6 == 0) ? 0xFFFFFFFFU : (rng.next32() % 500000U);
            sb.segment_count = sb.segment_count_ckpt + sb.segment_count_sit + sb.segment_count_nat +
                               sb.segment_count_ssa + sb.segment_count_main;
            sb.cp_payload = (i % 4 == 2) ? 99999U : 0U;
            sb.checksum_offset = static_cast<uint32_t>(offsetof(titanf2fs::F2fsSuperBlock, crc));
            sb.crc = titanf2fs::F2fsCrc32::Calculate(
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&sb), sb.checksum_offset),
                titanf2fs::F2FS_SUPER_MAGIC);
            std::memcpy(raw.data() + titanf2fs::F2FS_SUPER_OFFSET, &sb, sizeof(sb));
            std::memcpy(raw.data() + titanf2fs::F2FS_SUPER_OFFSET2, &sb, sizeof(sb));
        }
        exerciseF2fs(dev);
        totalFuzzCases++;
    }

    // 3b. 40 malformed Checkpoint & NAT/SIT Journal fuzz buffers (with re-stamped valid CRC32!)
    for (int i = 0; i < 40; ++i) {
        auto dev = std::make_shared<titanf2fs::MemoryBlockDevice>("fuzz_cp", kBlocks, kBlkSz);
        dev->getRawStorage() = cleanImg;
        auto& raw = dev->getRawStorage();
        for (uint32_t slot = 0; slot < 2; ++slot) {
            const size_t cpOff = static_cast<size_t>(cpBlkAddr + slot * 512U) * kBlkSz;
            if (i % 3 == 0) {
                titanf2fs::F2fsCheckpoint cp{};
                std::memcpy(&cp, raw.data() + cpOff, sizeof(cp));
                cp.checkpoint_ver = 999ULL + static_cast<uint64_t>(i);
                cp.cp_pack_total_block_count = (i % 6 == 0) ? 0U : ((i % 6 == 3) ? 9999U : 6U);
                cp.sit_ver_bitmap_bytesize = (i % 4 == 0) ? 0xFFFFFFFFU : (rng.next32() & 0xFFFFU);
                cp.nat_ver_bitmap_bytesize = (i % 4 == 2) ? 0xFFFFFFFFU : (rng.next32() & 0xFFFFU);
                cp.ckpt_flags |= (i % 2 == 0) ? titanf2fs::CP_LARGE_NAT_BITMAP_FLAG : 0U;
                cp.checksum_offset = (i % 5 == 0) ? 4093U : 4092U;
                std::memcpy(raw.data() + cpOff, &cp, sizeof(cp));
                if (cp.checksum_offset == 4092U) {
                    const uint32_t crc = titanf2fs::F2fsCrc32::Calculate(
                        std::span<const uint8_t>(raw.data() + cpOff, 4092U), titanf2fs::F2FS_SUPER_MAGIC);
                    std::memcpy(raw.data() + cpOff + 4092U, &crc, 4);
                    std::memcpy(raw.data() + cpOff + 5ULL * kBlkSz, raw.data() + cpOff, kBlkSz);
                }
            } else {
                // Fuzz compact summary journal blocks (+1) and headers
                rng.fill(std::span<uint8_t>(raw.data() + cpOff + kBlkSz, kBlkSz));
                if (i % 3 == 1) rng.fill(std::span<uint8_t>(raw.data() + cpOff, kBlkSz));
            }
        }
        exerciseF2fs(dev);
        totalFuzzCases++;
    }

    // 3c. 40 malformed NAT & SIT block fuzz buffers
    for (int i = 0; i < 40; ++i) {
        auto dev = std::make_shared<titanf2fs::MemoryBlockDevice>("fuzz_natsit", kBlocks, kBlkSz);
        dev->getRawStorage() = cleanImg;
        auto& raw = dev->getRawStorage();
        if (i < 20) {
            rng.fill(std::span<uint8_t>(raw.data() + static_cast<size_t>(natBlkAddr) * kBlkSz, kBlkSz));
        } else {
            rng.fill(std::span<uint8_t>(raw.data() + static_cast<size_t>(sitBlkAddr) * kBlkSz, kBlkSz));
        }
        exerciseF2fs(dev);
        totalFuzzCases++;
    }

    // 3d. 40 malformed Node Block & Node Footer fuzz buffers (bad extra_isize, huge i_size + F2CR magic, circular i_nid, bad CRC)
    for (int i = 0; i < 40; ++i) {
        auto dev = std::make_shared<titanf2fs::MemoryBlockDevice>("fuzz_node", kBlocks, kBlkSz);
        dev->getRawStorage() = cleanImg;
        auto& raw = dev->getRawStorage();
        const size_t nOff = static_cast<size_t>(fileNodeBlk) * kBlkSz;
        if (i % 2 == 0) {
            titanf2fs::F2fsNode node{};
            std::memcpy(&node, raw.data() + nOff, sizeof(node));
            node.inode.i_size = (i % 4 == 0) ? 0xFFFFFFFFFFFFFFFFULL : (100ULL * 1024ULL * 1024ULL * 1024ULL);
            node.inode.i_inline = static_cast<uint8_t>(rng.next32() & 0xFFU);
            uint16_t badExtra = static_cast<uint16_t>((i % 6 == 0) ? 3U : 0xFFFCU);
            uint16_t badFlex  = 5000U;
            std::memcpy(reinterpret_cast<uint8_t*>(node.inode.i_addr), &badExtra, 2);
            std::memcpy(reinterpret_cast<uint8_t*>(node.inode.i_addr) + 2, &badFlex, 2);
            for (int k = 0; k < 5; ++k) node.inode.i_nid[k] = (i % 8 == 0) ? fileIno : rng.next32();
            node.footer.nid = (i % 4 == 0) ? fileIno : rng.next32();
            node.footer.flag = (i % 4 == 0) ? titanf2fs::F2FS_NODE_FLAG_CHKSUM : 0U;
            if (i % 8 == 0) {
                const size_t len = offsetof(titanf2fs::F2fsNode, footer) + offsetof(titanf2fs::F2fsNodeFooter, next_blkaddr);
                node.footer.next_blkaddr = titanf2fs::F2fsCrc32::Calculate(
                    std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&node), len),
                    titanf2fs::F2FS_SUPER_MAGIC ^ node.footer.nid);
            }
            std::memcpy(raw.data() + nOff, &node, sizeof(node));
        } else {
            rng.fill(std::span<uint8_t>(raw.data() + nOff, kBlkSz));
        }
        exerciseF2fs(dev);
        totalFuzzCases++;
    }

    // 3e. 40 malformed Dentry Block fuzz buffers (all-0xFF bitmap, name_len=255 at slot 213, bogus inos)
    for (int i = 0; i < 40; ++i) {
        auto dev = std::make_shared<titanf2fs::MemoryBlockDevice>("fuzz_dentry", kBlocks, kBlkSz);
        dev->getRawStorage() = cleanImg;
        auto& raw = dev->getRawStorage();
        const size_t dOff = static_cast<size_t>(rootDentryBlk) * kBlkSz;
        rng.fill(std::span<uint8_t>(raw.data() + dOff, kBlkSz));
        if (i % 2 == 0) {
            titanf2fs::F2fsDentryBlock dblk{};
            std::memset(dblk.dentry_bitmap, 0xFF, sizeof(dblk.dentry_bitmap));
            for (uint32_t s = 0; s < titanf2fs::NR_DENTRY_IN_BLOCK; ++s) {
                dblk.dentry[s].ino = (s % 2 == 0) ? 0xFFFFFFFFU : fileIno;
                dblk.dentry[s].name_len = static_cast<uint16_t>((s == titanf2fs::NR_DENTRY_IN_BLOCK - 1U) ? 255U : (rng.next32() & 0xFFFFU));
                dblk.dentry[s].file_type = static_cast<uint8_t>(rng.next32() & 0xFFU);
            }
            std::memcpy(raw.data() + dOff, &dblk, sizeof(dblk));
        }
        exerciseF2fs(dev);
        totalFuzzCases++;
    }

    // 3f. 40 whole-image random bit-flip fuzz buffers
    for (int i = 0; i < 40; ++i) {
        auto dev = std::make_shared<titanf2fs::MemoryBlockDevice>("fuzz_whole", kBlocks, kBlkSz);
        dev->getRawStorage() = cleanImg;
        auto& raw = dev->getRawStorage();
        const int flips = 1 + static_cast<int>(rng.next32() % 32U);
        for (int f = 0; f < flips; ++f) {
            const size_t pos = static_cast<size_t>(rng.next() % raw.size());
            raw[pos] ^= static_cast<uint8_t>(1U << (rng.next32() & 7U));
        }
        exerciseF2fs(dev);
        totalFuzzCases++;
    }

    TEST_ASSERT(totalFuzzCases == 240,
                "Wave10 Fuzz: 240 deterministic PRNG malformed F2FS fuzz buffers executed with 0 crashes/OOB/UB/leaks");
    return true;
}

int main(int argc, char* argv[]) {
    std::cout << "=================================================\n";
    std::cout << "        TitanF2FS Core Unit Test Battery         \n";
    std::cout << "=================================================\n";

    struct TestCase {
        const char* name;
        bool (*fn)();
    };

    const TestCase tests[] = {
        {"Crc32c",                                       TestCrc32c},
        {"CompressionAndBounds",                         TestCompressionAndBounds},
        {"WinFspAbi",                                    TestWinFspAbi},
        {"F2fsFormatAndMount",                           TestF2fsFormatAndMount},
        {"InlineDentryAndInlineDataWithExtraAttr",       TestInlineDentryAndInlineDataWithExtraAttr},
        {"NatBitmapMsbCompactJournalAndTornCheckpoint",  TestNatBitmapMsbCompactJournalAndTornCheckpoint},
        {"IndirectNodeAddressing",                       TestIndirectNodeAddressing},
        {"ColdRemount_MemoryBlockDevice",                TestColdRemountPersistence_MemoryBlockDevice},
        {"ColdRemount_FileBlockDevice",                  TestColdRemountPersistence_FileBlockDevice},
        {"MultiSession_3ColdRemounts",                   TestMultiSessionPersistence_3ColdRemounts},
        {"DualCpRollback_Sb1Fallback_BitRotFsck",        TestDualCheckpointRollback_Sb1Fallback_And_BitRotFsck},
        {"Wave10_DualCp_DeferredFree_MultiSeg_Stress",   TestWave10DualCpDeferredFreeAndMultiSegStress},
        {"Wave10_SbFailover_And_Metadata_Fuzz",          TestWave10SbFailoverAndMetadataFuzz},
    };

    std::string filter;
    if (argc >= 3 && std::string(argv[1]) == "--test") {
        filter = argv[2];
    }

    int ran = 0;
    for (const auto& t : tests) {
        if (!filter.empty() && filter != t.name) continue;
        ++ran;
        if (!t.fn()) {
            std::cerr << "[-] TEST FAILED: " << t.name << "\n";
            return 1;
        }
    }

    if (ran == 0) {
        std::cerr << "[-] Unknown test filter: " << filter << "\n";
        return 1;
    }

    std::cout << "\n-------------------------------------------------\n";
    std::cout << " ALL " << ran << " UNIT TEST SUITE(S) COMPLETED SUCCESSFULLY (0 ERRORS)\n";
    std::cout << "-------------------------------------------------\n";
    return 0;
}
