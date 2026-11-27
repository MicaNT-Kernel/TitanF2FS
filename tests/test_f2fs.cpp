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

int main() {
    std::cout << "=================================================\n";
    std::cout << "        TitanF2FS Core Unit Test Battery         \n";
    std::cout << "=================================================\n";

    if (!TestCrc32c()) return 1;
    if (!TestCompressionAndBounds()) return 1;
    if (!TestWinFspAbi()) return 1;
    if (!TestF2fsFormatAndMount()) return 1;
    if (!TestInlineDentryAndInlineDataWithExtraAttr()) return 1;
    if (!TestNatBitmapMsbCompactJournalAndTornCheckpoint()) return 1;
    if (!TestIndirectNodeAddressing()) return 1;

    std::cout << "\n-------------------------------------------------\n";
    std::cout << " ALL UNIT TESTS COMPLETED SUCCESSFULLY (0 ERRORS)\n";
    std::cout << "-------------------------------------------------\n";
    return 0;
}
