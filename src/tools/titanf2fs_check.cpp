#include "titanf2fs/f2fs_engine.hpp"
#include <iostream>
#include <iomanip>
#include <string>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <vector>

namespace fs = std::filesystem;

namespace {

void PrintTree(titanf2fs::F2fsEngine& engine, uint32_t dirIno, const std::string& prefix, int depth) {
    if (depth > 32) return;
    std::vector<titanf2fs::F2fsDirEntryInfo> entries;
    if (!engine.ReadDirectory(dirIno, entries)) {
        std::cout << prefix << "<failed to read dir ino " << dirIno << ">\n";
        return;
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.name < b.name; });

    for (const auto& e : entries) {
        if (e.name == "." || e.name == "..") continue;
        titanf2fs::F2fsInode ino{};
        bool isDir = (e.fileType == titanf2fs::F2FS_FT_DIR);
        uint64_t size = 0;
        if (engine.ReadInode(e.inodeNumber, ino)) {
            isDir = ((ino.i_mode & titanf2fs::F2FS_S_IFMT) == titanf2fs::F2FS_S_IFDIR);
            size = ino.i_size;
        }
        std::cout << prefix << (isDir ? "[DIR]  " : "[FILE] ") << e.name
                  << " (ino=" << e.inodeNumber << ", size=" << size << ")\n";
        if (isDir) {
            PrintTree(engine, e.inodeNumber, prefix + "  ", depth + 1);
        }
    }
}

bool VerifyHostDirectory(titanf2fs::F2fsEngine& engine, const fs::path& hostRoot,
                         uint32_t& outFilesVerified, uint32_t& outDirsVerified,
                         uint32_t& outMismatches) {
    outFilesVerified = 0;
    outDirsVerified = 0;
    outMismatches = 0;

    if (!fs::exists(hostRoot) || !fs::is_directory(hostRoot)) {
        std::cerr << "[-] Verify root is not a valid directory: " << hostRoot.string() << "\n";
        return false;
    }

    for (const auto& entry : fs::recursive_directory_iterator(hostRoot)) {
        const fs::path rel = fs::relative(entry.path(), hostRoot);
        const std::string volPath = "/" + rel.generic_string();

        if (entry.is_directory()) {
            titanf2fs::F2fsInode ino{};
            if (!engine.getInode(volPath, ino) ||
                (ino.i_mode & titanf2fs::F2FS_S_IFMT) != titanf2fs::F2FS_S_IFDIR) {
                std::cerr << "[-] MISSING/INVALID DIR in F2FS image: " << volPath << "\n";
                outMismatches++;
                continue;
            }
            outDirsVerified++;
        } else if (entry.is_regular_file()) {
            std::ifstream f(entry.path(), std::ios::binary);
            if (!f) {
                std::cerr << "[-] Failed to read host file: " << entry.path().string() << "\n";
                outMismatches++;
                continue;
            }
            const std::vector<uint8_t> expected((std::istreambuf_iterator<char>(f)),
                                                std::istreambuf_iterator<char>());

            std::vector<uint8_t> actual;
            if (!engine.readFile(volPath, actual)) {
                std::cerr << "[-] FAILED TO READ file from F2FS image: " << volPath << "\n";
                outMismatches++;
                continue;
            }
            if (actual != expected) {
                std::cerr << "[-] CONTENT MISMATCH on " << volPath
                          << " (expected " << expected.size()
                          << " B, got " << actual.size() << " B)\n";
                outMismatches++;
                continue;
            }
            outFilesVerified++;
        }
    }
    return outMismatches == 0;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cout << "TitanF2FS Consistency Checker & Scrubber v1.0.0\n";
        std::cout << "Usage: titanf2fs_check <target_device_or_image> [--tree] [--verify-dir <host_dir>] [--cat <vol_path>]\n";
        std::cout << "Example: titanf2fs_check \\\\.\\PhysicalDrive2\n";
        std::cout << "         titanf2fs_check flash_drive.img --tree\n";
        return 1;
    }

    std::string target = argv[1];
    if (target == "--help" || target == "-h" || target == "/?") {
        std::cout << "TitanF2FS Consistency Checker & Scrubber v1.0.0\n";
        std::cout << "Usage: titanf2fs_check <target_device_or_image> [--tree] [--verify-dir <host_dir>] [--cat <vol_path>]\n";
        return 0;
    }

    bool showTree = false;
    std::string verifyDir;
    std::string catPath;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--tree") {
            showTree = true;
        } else if (arg == "--verify-dir" && i + 1 < argc) {
            verifyDir = argv[++i];
        } else if (arg == "--cat" && i + 1 < argc) {
            catPath = argv[++i];
        }
    }

    titanf2fs::F2fsEngine engine;
    if (!engine.Open(target, true)) {
        std::cerr << "[-] Error: Failed to open F2FS filesystem at: " << target << "\n";
        return 1;
    }

    if (!catPath.empty()) {
        std::vector<uint8_t> data;
        if (!engine.readFile(catPath, data)) {
            std::cerr << "[-] Error: Failed to read file: " << catPath << "\n";
            return 1;
        }
        if (!data.empty()) {
            std::cout.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
        return 0;
    }

    std::cout << "=================================================\n";
    std::cout << "           TitanF2FS Volume Inspection           \n";
    std::cout << "=================================================\n";
    std::cout << "Target Path:        " << target << "\n";
    std::cout << "Volume Label:       " << engine.VolumeLabel() << "\n";
    std::cout << "Filesystem Magic:   0x" << std::hex << engine.SuperBlock().magic << std::dec << "\n";
    std::cout << "Block Size:         " << engine.BlockSize() << " bytes\n";
    std::cout << "Total Blocks:       " << engine.TotalBlocks() << "\n";
    std::cout << "Total Segments:     " << engine.SuperBlock().segment_count << "\n";
    std::cout << "Main Segments:      " << engine.SuperBlock().segment_count_main << "\n";
    std::cout << "Root Inode:         " << engine.RootInode() << "\n";
    std::cout << "Checkpoint Version: 0x" << std::hex << engine.Checkpoint().checkpoint_ver << std::dec << "\n";

    if (showTree) {
        std::cout << "\n--- Directory Tree (/) ---\n";
        PrintTree(engine, engine.RootInode(), "  ", 0);
    }

    if (!verifyDir.empty()) {
        std::cout << "\n--- Byte-for-Byte Verification Against Host Directory ---\n";
        uint32_t filesOk = 0, dirsOk = 0, mismatches = 0;
        bool verifyOk = VerifyHostDirectory(engine, fs::path(verifyDir), filesOk, dirsOk, mismatches);
        std::cout << "Verified Dirs:      " << dirsOk << "\n";
        std::cout << "Verified Files:     " << filesOk << "\n";
        std::cout << "Mismatches:         " << mismatches << "\n";
        if (!verifyOk) {
            std::cerr << "[-] STATUS: BYTE-FOR-BYTE VERIFICATION FAILED!\n";
            return 3;
        }
    }

    std::cout << "\n--- Performing Integrity & Log-Structured Scrub ---\n";
    titanf2fs::F2fsScrubReport report{};
    if (!engine.CheckAndScrub(report)) {
        std::cerr << "[-] Scrub failed with fatal read error.\n";
        return 1;
    }

    std::cout << "Superblock 0:       " << (report.sb0Valid ? "VALID" : "CORRUPTED") << "\n";
    std::cout << "Superblock 1 (Bak): " << (report.sb1Valid ? "VALID" : "CORRUPTED") << "\n";
    std::cout << "Checkpoint Pack 0:  " << (report.cp0Valid ? "VALID" : "CORRUPTED/TORN") << "\n";
    std::cout << "Checkpoint Pack 1:  " << (report.cp1Valid ? "VALID" : "CORRUPTED/TORN") << "\n";
    std::cout << "Active CP Slot:     Pack " << report.activeCheckpointSlot
              << " (ver=" << report.activeCheckpointVer << ")\n";
    std::cout << "SIT Blocks Checked: " << report.sitBlocksVerified << "\n";
    std::cout << "SSA Blocks Checked: " << report.ssaBlocksVerified << "\n";
    std::cout << "NAT Entries Live:   " << report.natEntriesChecked << "\n";
    std::cout << "Nodes Verified:     " << report.nodeBlocksVerified << "\n";
    std::cout << "Data Blks Verified: " << report.dataBlocksVerified << "\n";
    std::cout << "Blocks Scanned:     " << report.scannedBlocks << "\n";
    std::cout << "Inodes Scanned:     " << report.scannedInodes << "\n";
    std::cout << "Metadata Errors:    " << report.metadataErrors << "\n";
    std::cout << "Data Bit-Rot Errs:  " << report.dataErrors << "\n";
    std::cout << "Errors Detected:    " << report.errorsDetected << "\n";
    for (const auto& f : report.findings) {
        std::cout << "  [!] " << f << "\n";
    }

    if (report.isClean && report.errorsDetected == 0) {
        std::cout << "[+] STATUS: VOLUME IS HEALTHY AND CONSISTENT\n";
        return 0;
    } else {
        std::cout << "[-] STATUS: CORRUPTION OR INCONSISTENCY DETECTED\n";
        return 2;
    }
}
