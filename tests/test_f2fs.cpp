#include "titanf2fs/f2fs_engine.hpp"
#include "titanf2fs/crc32c.hpp"
#include "titanf2fs/compression.hpp"

#include <iostream>
#include <cassert>
#include <vector>
#include <string>
#include <filesystem>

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

bool TestCompression() {
    std::cout << "\n=== TestCompression ===\n";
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
    return true;
}

bool TestF2fsFormatAndMount() {
    std::cout << "\n=== TestF2fsFormatAndMount ===\n";
    std::string testPath = "test_f2fs_unit.img";
    uint64_t testSize = 64ULL * 1024 * 1024; // 64 MB
    std::string testLabel = "TitanF2FSTest";

    if (fs::exists(testPath)) {
        fs::remove(testPath);
    }

    TEST_ASSERT(titanf2fs::F2fsEngine::FormatVolume(testPath, testSize, testLabel), "FormatVolume succeeded");
    TEST_ASSERT(fs::exists(testPath), "Image file created on disk");

    titanf2fs::F2fsEngine engine;
    TEST_ASSERT(engine.Open(testPath, true), "Engine Open succeeded");
    TEST_ASSERT(engine.IsOpen(), "Engine reports open state");
    TEST_ASSERT(engine.BlockSize() == 4096, "Block size is 4096 bytes");
    TEST_ASSERT(engine.VolumeLabel() == testLabel, "Volume label matches");
    TEST_ASSERT(engine.SuperBlock().magic == titanf2fs::F2FS_SUPER_MAGIC, "Superblock magic is 0xF2F52010");
    TEST_ASSERT(engine.RootInode() == 3, "Root inode is Inode 3");

    titanf2fs::F2fsNode rootNode{};
    TEST_ASSERT(engine.ReadNode(3, rootNode), "ReadNode 3 (Root) succeeded");
    TEST_ASSERT((rootNode.inode.i_mode & titanf2fs::F2FS_S_IFMT) == titanf2fs::F2FS_S_IFDIR, "Root inode is a directory");

    std::vector<titanf2fs::F2fsDirEntryInfo> entries;
    TEST_ASSERT(engine.ReadDirectory(3, entries), "ReadDirectory succeeded on Root directory");
    TEST_ASSERT(entries.size() >= 2, "Directory has at least '.' and '..'");

    bool hasDot = false, hasDotDot = false;
    for (const auto& e : entries) {
        if (e.name == ".") hasDot = true;
        if (e.name == "..") hasDotDot = true;
    }
    TEST_ASSERT(hasDot && hasDotDot, "Root directory contains '.' and '..'");

    uint32_t resolvedIno = 0;
    TEST_ASSERT(engine.ResolvePath("/", resolvedIno), "ResolvePath '/' succeeded");
    TEST_ASSERT(resolvedIno == 3, "ResolvePath '/' returns Root Inode 3");

    titanf2fs::F2fsScrubReport report{};
    TEST_ASSERT(engine.CheckAndScrub(report), "CheckAndScrub completed successfully");
    TEST_ASSERT(report.isClean, "Scrubber reports volume is clean");
    TEST_ASSERT(report.errorsDetected == 0, "Zero errors detected during scrub");

    engine.Close();
    fs::remove(testPath);
    return true;
}

bool TestInlineDentry() {
    std::cout << "\n=== TestInlineDentry ===\n";
    std::string testPath = "test_f2fs_inline.img";
    uint64_t testSize = 64ULL * 1024 * 1024;
    if (fs::exists(testPath)) fs::remove(testPath);

    TEST_ASSERT(titanf2fs::F2fsEngine::FormatVolume(testPath, testSize, "InlineTest"), "FormatVolume succeeded");

    // Write a mock directory node with F2FS_INLINE_DENTRY enabled
    // Node 4 at block 4100
    titanf2fs::F2fsNode dirNode{};
    dirNode.inode.i_mode = titanf2fs::F2FS_S_IFDIR | 0755;
    dirNode.inode.i_inline = titanf2fs::F2FS_INLINE_DENTRY;
    dirNode.inode.i_size = 4096;
    dirNode.inode.i_pino = 3;

    auto* inlineDentry = reinterpret_cast<titanf2fs::F2fsInlineDentry*>(dirNode.inode.i_addr);
    // Entry 0: "d" (directory, ino 10)
    inlineDentry->dentry_bitmap[0] |= 1;
    inlineDentry->dentry[0].ino = 10;
    inlineDentry->dentry[0].name_len = 1;
    inlineDentry->dentry[0].file_type = titanf2fs::F2FS_FT_DIR;
    std::memcpy(inlineDentry->filename[0], "d", 1);

    // Entry 1: "big.bin" (regular file, ino 11)
    inlineDentry->dentry_bitmap[0] |= 2;
    inlineDentry->dentry[1].ino = 11;
    inlineDentry->dentry[1].name_len = 7;
    inlineDentry->dentry[1].file_type = titanf2fs::F2FS_FT_REG_FILE;
    std::memcpy(inlineDentry->filename[1], "big.bin", 7);

    // Entry 2: "hello.txt" (regular file, ino 12, takes 2 slots: 9 bytes)
    inlineDentry->dentry_bitmap[0] |= 4;
    inlineDentry->dentry[2].ino = 12;
    inlineDentry->dentry[2].name_len = 9;
    inlineDentry->dentry[2].file_type = titanf2fs::F2FS_FT_REG_FILE;
    std::memcpy(inlineDentry->filename[2], "hello.tx", 8);
    std::memcpy(inlineDentry->filename[3], "t", 1);

    // Append to file at block 4100
    {
        std::fstream file(testPath, std::ios::in | std::ios::out | std::ios::binary);
        TEST_ASSERT(file.is_open(), "Image file open for mock injection");
        file.seekp(4100ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(&dirNode), sizeof(dirNode));

        // Update NAT entry for NID 4 in NAT area (block 2560)
        titanf2fs::F2fsNatEntry ne{};
        ne.ino = 4;
        ne.block_addr = 4100;
        file.seekp(2560ULL * 4096 + (4 * sizeof(titanf2fs::F2fsNatEntry)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&ne), sizeof(ne));
    }

    titanf2fs::F2fsEngine engine;
    TEST_ASSERT(engine.Open(testPath, true), "Open test image succeeded");

    std::vector<titanf2fs::F2fsDirEntryInfo> entries;
    TEST_ASSERT(engine.ReadDirectory(4, entries), "ReadDirectory on inline dentry directory succeeded");
    TEST_ASSERT(entries.size() == 5, "Expected 5 entries (., .., d, big.bin, hello.txt)");

    bool foundD = false, foundBigBin = false, foundHello = false;
    for (const auto& e : entries) {
        if (e.name == "d" && e.inodeNumber == 10 && e.fileType == titanf2fs::F2FS_FT_DIR) foundD = true;
        if (e.name == "big.bin" && e.inodeNumber == 11 && e.fileType == titanf2fs::F2FS_FT_REG_FILE) foundBigBin = true;
        if (e.name == "hello.txt" && e.inodeNumber == 12 && e.fileType == titanf2fs::F2FS_FT_REG_FILE) foundHello = true;
    }

    TEST_ASSERT(foundD, "Inline dentry directory 'd' found");
    TEST_ASSERT(foundBigBin, "Inline dentry file 'big.bin' found");
    TEST_ASSERT(foundHello, "Multi-slot inline dentry file 'hello.txt' found");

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

    // File: Inode 5
    // Size: 10 MB (2560 blocks)
    // Physical data blocks to populate:
    // Logical 0 (Direct): Physical 5000
    // Logical 922 (Last direct): Physical 5001
    // Logical 923 (Direct node 1, offset 0): Physical 5002
    // Logical 1940 (Direct node 1, offset 1017): Physical 5003
    // Logical 1941 (Direct node 2, offset 0): Physical 5004
    // Logical 2559 (Direct node 2, offset 618): Physical 5005
    titanf2fs::F2fsNode fileInode{};
    fileInode.inode.i_mode = titanf2fs::F2FS_S_IFREG | 0644;
    fileInode.inode.i_size = 10ULL * 1024 * 1024;
    fileInode.inode.i_blocks = 2560;
    fileInode.inode.i_addr[0] = 5000;
    fileInode.inode.i_addr[922] = 5001;
    fileInode.inode.i_nid[0] = 14; // Direct node 1
    fileInode.inode.i_nid[1] = 15; // Direct node 2

    // Direct Node 1 (NID 14 at block 4102)
    titanf2fs::F2fsNode dnode1{};
    dnode1.footer.nid = 14;
    dnode1.footer.ino = 5;
    dnode1.dn.addr[0] = 5002;
    dnode1.dn.addr[1017] = 5003;

    // Direct Node 2 (NID 15 at block 4103)
    titanf2fs::F2fsNode dnode2{};
    dnode2.footer.nid = 15;
    dnode2.footer.ino = 5;
    dnode2.dn.addr[0] = 5004;
    dnode2.dn.addr[618] = 5005;

    // Pattern data blocks (4096 bytes each)
    std::vector<uint8_t> block5000(4096, 0x11);
    std::vector<uint8_t> block5001(4096, 0x22);
    std::vector<uint8_t> block5002(4096, 0x33);
    std::vector<uint8_t> block5003(4096, 0x44);
    std::vector<uint8_t> block5004(4096, 0x55);
    std::vector<uint8_t> block5005(4096, 0x66);

    {
        std::fstream file(testPath, std::ios::in | std::ios::out | std::ios::binary);
        TEST_ASSERT(file.is_open(), "Image file open for mock injection");

        // Write Inode 5 to block 4101
        file.seekp(4101ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(&fileInode), sizeof(fileInode));

        // Write Direct Node 1 to block 4102
        file.seekp(4102ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(&dnode1), sizeof(dnode1));

        // Write Direct Node 2 to block 4103
        file.seekp(4103ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(&dnode2), sizeof(dnode2));

        // Write data blocks
        file.seekp(5000ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(block5000.data()), 4096);
        file.seekp(5001ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(block5001.data()), 4096);
        file.seekp(5002ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(block5002.data()), 4096);
        file.seekp(5003ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(block5003.data()), 4096);
        file.seekp(5004ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(block5004.data()), 4096);
        file.seekp(5005ULL * 4096, std::ios::beg);
        file.write(reinterpret_cast<const char*>(block5005.data()), 4096);

        // Update NAT entries
        titanf2fs::F2fsNatEntry ne{};
        ne.ino = 5;
        ne.block_addr = 4101;
        file.seekp(2560ULL * 4096 + (5 * sizeof(titanf2fs::F2fsNatEntry)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&ne), sizeof(ne));

        ne.ino = 5;
        ne.block_addr = 4102;
        file.seekp(2560ULL * 4096 + (14 * sizeof(titanf2fs::F2fsNatEntry)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&ne), sizeof(ne));

        ne.ino = 5;
        ne.block_addr = 4103;
        file.seekp(2560ULL * 4096 + (15 * sizeof(titanf2fs::F2fsNatEntry)), std::ios::beg);
        file.write(reinterpret_cast<const char*>(&ne), sizeof(ne));
    }

    titanf2fs::F2fsEngine engine;
    TEST_ASSERT(engine.Open(testPath, true), "Open test image succeeded");

    titanf2fs::F2fsInode readInode{};
    TEST_ASSERT(engine.ReadInode(5, readInode), "ReadInode 5 succeeded");

    // 1. Verify Logical Block 0 (Direct)
    std::vector<uint8_t> readBuf;
    TEST_ASSERT(engine.ReadFileData(readInode, 0, 4096, readBuf), "Read block 0 succeeded");
    TEST_ASSERT(readBuf == block5000, "Block 0 data matched (0x11 pattern)");

    // 2. Verify Logical Block 922 (Last Direct block before indirect node)
    TEST_ASSERT(engine.ReadFileData(readInode, 922ULL * 4096, 4096, readBuf), "Read block 922 succeeded");
    TEST_ASSERT(readBuf == block5001, "Block 922 data matched (0x22 pattern)");

    // 3. Verify Logical Block 923 (First block of Direct Node 1)
    TEST_ASSERT(engine.ReadFileData(readInode, 923ULL * 4096, 4096, readBuf), "Read block 923 succeeded");
    TEST_ASSERT(readBuf == block5002, "Block 923 data matched (0x33 pattern)");

    // 4. Verify Logical Block 1940 (Last block of Direct Node 1)
    TEST_ASSERT(engine.ReadFileData(readInode, 1940ULL * 4096, 4096, readBuf), "Read block 1940 succeeded");
    TEST_ASSERT(readBuf == block5003, "Block 1940 data matched (0x44 pattern)");

    // 5. Verify Logical Block 1941 (First block of Direct Node 2)
    TEST_ASSERT(engine.ReadFileData(readInode, 1941ULL * 4096, 4096, readBuf), "Read block 1941 succeeded");
    TEST_ASSERT(readBuf == block5004, "Block 1941 data matched (0x55 pattern)");

    // 6. Verify Logical Block 2559 (10 MB boundary)
    TEST_ASSERT(engine.ReadFileData(readInode, 2559ULL * 4096, 4096, readBuf), "Read block 2559 succeeded");
    TEST_ASSERT(readBuf == block5005, "Block 2559 data matched (0x66 pattern)");

    // 7. Verify cross-boundary read spanning block 922 (direct) and 923 (direct node 1)
    TEST_ASSERT(engine.ReadFileData(readInode, 922ULL * 4096 + 2048, 4096, readBuf), "Read spanning boundary succeeded");
    TEST_ASSERT(readBuf.size() == 4096, "Spanning read returned 4096 bytes");
    bool boundaryCheck = true;
    for (size_t i = 0; i < 2048; ++i) if (readBuf[i] != 0x22) boundaryCheck = false;
    for (size_t i = 2048; i < 4096; ++i) if (readBuf[i] != 0x33) boundaryCheck = false;
    TEST_ASSERT(boundaryCheck, "Cross-boundary data perfectly transitions from 0x22 to 0x33");

    engine.Close();
    fs::remove(testPath);
    return true;
}

int main() {
    std::cout << "=================================================\n";
    std::cout << "        TitanF2FS Core Unit Test Battery         \n";
    std::cout << "=================================================\n";

    if (!TestCrc32c()) return 1;
    if (!TestCompression()) return 1;
    if (!TestF2fsFormatAndMount()) return 1;
    if (!TestInlineDentry()) return 1;
    if (!TestIndirectNodeAddressing()) return 1;

    std::cout << "\n-------------------------------------------------\n";
    std::cout << " ALL UNIT TESTS COMPLETED SUCCESSFULLY (0 ERRORS)\n";
    std::cout << "-------------------------------------------------\n";
    return 0;
}
