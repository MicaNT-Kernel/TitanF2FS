#pragma once

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace titanf2fs {

// ============================================================================
// Core Constants and Magic Numbers (F2FS is Little-Endian on disk)
// ============================================================================
constexpr uint32_t F2FS_SUPER_MAGIC          = 0xF2F52010U;
constexpr uint32_t F2FS_BLKSIZE              = 4096U;
constexpr uint32_t F2FS_SUPER_OFFSET         = 1024U;  // 1 KB (Sector 2)
constexpr uint32_t F2FS_SUPER_OFFSET2        = 5120U;  // 5 KB (SB Backup)
constexpr uint32_t F2FS_DEFAULT_SEGMENT_SIZE = 2 * 1024 * 1024U; // 2 MB
constexpr uint32_t F2FS_BLOCKS_PER_SEGMENT   = 512U;   // 2MB / 4KB

constexpr uint32_t F2FS_ROOT_INO             = 3U;     // Root directory inode
constexpr uint32_t F2FS_NODE_INO             = 1U;     // Node inode
constexpr uint32_t F2FS_META_INO             = 2U;     // Meta inode

// Special physical block addresses
constexpr uint32_t NULL_ADDR                 = 0x00000000U;
constexpr uint32_t NEW_ADDR                  = 0xFFFFFFFFU;
constexpr uint32_t COMPRESS_ADDR             = 0xFFFFFFFEU;

constexpr uint32_t NR_DENTRY_IN_BLOCK        = 214U;
constexpr uint32_t F2FS_SLOT_LEN             = 8U;
constexpr uint32_t SIZE_OF_DENTRY_BITMAP     = 27U;
constexpr uint32_t SIZE_OF_DIR_ENTRY         = 11U;
constexpr uint32_t SIZE_OF_RESERVED          = 3U;     // 4096 - (27 + 214*11 + 214*8) = 3
constexpr uint32_t DEF_ADDRS_PER_INODE       = 923U;
constexpr uint32_t DEF_INLINE_RESERVED_SIZE  = 1U;     // 1 * sizeof(__le32) = 4 bytes before inline data/dentry
constexpr uint32_t DEFAULT_INLINE_XATTR_ADDRS = 50U;   // 50 * sizeof(__le32) = 200 bytes at end of i_addr
constexpr uint32_t ADDRS_PER_BLOCK           = 1018U;  // (4096 - 24) / 4 = 1018
constexpr uint32_t NIDS_PER_BLOCK            = 1018U;
constexpr uint32_t F2FS_NAME_LEN             = 255U;

// Summary, Journal, NAT, & SIT constants
constexpr uint32_t SUM_JOURNAL_SIZE          = 507U;
constexpr uint32_t NAT_ENTRY_PER_BLOCK       = 455U;   // 4096 / 9 = 455
constexpr uint32_t NAT_JOURNAL_ENTRY_SIZE    = 13U;    // 4-byte nid + 9-byte F2fsNatEntry
constexpr uint32_t NAT_JOURNAL_ENTRIES       = (SUM_JOURNAL_SIZE - 2U) / NAT_JOURNAL_ENTRY_SIZE; // 38
constexpr uint32_t SIT_JOURNAL_ENTRY_SIZE    = 78U;    // 4-byte segno + 74-byte F2fsSitEntry
constexpr uint32_t SIT_JOURNAL_ENTRIES       = (SUM_JOURNAL_SIZE - 2U) / SIT_JOURNAL_ENTRY_SIZE; // 6
constexpr uint32_t NULL_SEGNO                = 0xFFFFFFFFU;
constexpr uint8_t  SUM_TYPE_DATA             = 0U;
constexpr uint8_t  SUM_TYPE_NODE             = 1U;

constexpr uint32_t SIT_VBLOCK_MAP_SIZE       = 64U;    // 512 bits = 1 bit per block in 2MB segment
constexpr uint32_t SIT_ENTRY_PER_BLOCK       = 55U;    // 4096 / 74 = 55
constexpr uint16_t SIT_VBLOCKS_MASK          = 0x03FFU; // Lower 10 bits: valid block count (0..512)
constexpr uint16_t SIT_VBLOCKS_SHIFT         = 10U;     // Upper 6 bits: segment type (CURSEG_*)

// F2FS current segment temperature/type indices
constexpr uint8_t  CURSEG_HOT_DATA           = 0U;
constexpr uint8_t  CURSEG_WARM_DATA          = 1U;
constexpr uint8_t  CURSEG_COLD_DATA          = 2U;
constexpr uint8_t  CURSEG_HOT_NODE           = 3U;
constexpr uint8_t  CURSEG_WARM_NODE          = 4U;
constexpr uint8_t  CURSEG_COLD_NODE          = 5U;

// Integrity metadata markers (backwards-compatible with legacy/untagged mock nodes)
constexpr uint32_t F2FS_NODE_FLAG_CHKSUM     = 0x80000000U; // footer.padding holds F2fsCrc32 over node[0..4092)
constexpr uint32_t F2FS_EXT_CRC_MAGIC        = 0x46324352U; // "F2CR" stored in i_ext[0..3] with data CRC32C in [4..7]

// Default inline dentry constants (inline_xattr=50, extra_isize=0 -> 3488 bytes)
constexpr uint32_t NR_INLINE_DENTRY          = 182U;
constexpr uint32_t SIZE_OF_INLINE_BITMAP     = 23U;    // (182 + 7) / 8 = 23
constexpr uint32_t SIZE_OF_INLINE_RESERVED   = 7U;     // 3488 - (23 + 182*11 + 182*8) = 7

// Superblock feature flags
constexpr uint32_t F2FS_FEATURE_EXTRA_ATTR          = 0x0008U;
constexpr uint32_t F2FS_FEATURE_FLEXIBLE_INLINE_XATTR = 0x0040U;
constexpr uint32_t F2FS_FEATURE_SB_CHKSUM           = 0x0800U;

// Inline flags (i_inline)
constexpr uint8_t F2FS_INLINE_XATTR          = 0x01;
constexpr uint8_t F2FS_INLINE_DATA           = 0x02;
constexpr uint8_t F2FS_INLINE_DENTRY         = 0x04;
constexpr uint8_t F2FS_DATA_EXIST            = 0x08;
constexpr uint8_t F2FS_INLINE_DOTS           = 0x10;
constexpr uint8_t F2FS_EXTRA_ATTR            = 0x20;
constexpr uint8_t F2FS_PIN_FILE              = 0x40;

// Directory entry file types
constexpr uint8_t F2FS_FT_UNKNOWN            = 0;
constexpr uint8_t F2FS_FT_REG_FILE           = 1;
constexpr uint8_t F2FS_FT_DIR                = 2;
constexpr uint8_t F2FS_FT_CHRDEV             = 3;
constexpr uint8_t F2FS_FT_BLKDEV             = 4;
constexpr uint8_t F2FS_FT_FIFO               = 5;
constexpr uint8_t F2FS_FT_SOCK               = 6;
constexpr uint8_t F2FS_FT_SYMLINK            = 7;

// Inode file modes (POSIX octal)
constexpr uint16_t F2FS_S_IFMT               = 0170000;
constexpr uint16_t F2FS_S_IFREG              = 0100000;
constexpr uint16_t F2FS_S_IFDIR              = 0040000;
constexpr uint16_t F2FS_S_IFLNK              = 0120000;

// Checkpoint flags
constexpr uint32_t CP_UMOUNT_FLAG            = 0x00000001U;
constexpr uint32_t CP_COMPACT_SUM_FLAG       = 0x00000004U;
constexpr uint32_t CP_NAT_BITS_FLAG          = 0x00000080U;
constexpr uint32_t CP_TRIMMED_FLAG           = 0x00000100U;
constexpr uint32_t CP_LARGE_NAT_BITMAP_FLAG  = 0x00000400U;

#pragma pack(push, 1)

// ============================================================================
// F2FS Superblock (struct f2fs_super_block) - 3072 bytes at offset 1024 & 5120
// ============================================================================
struct F2fsSuperBlock {
    uint32_t magic;                    // 0x00: 0xF2F52010
    uint16_t major_ver;                // 0x04: Major version (1)
    uint16_t minor_ver;                // 0x06: Minor version (16)
    uint32_t log_sectorsize;           // 0x08: log2(512) = 9
    uint32_t log_sectors_per_block;    // 0x0C: log2(8) = 3
    uint32_t log_blocksize;            // 0x10: log2(4096) = 12
    uint32_t log_blocks_per_seg;       // 0x14: log2(512) = 9
    uint32_t segs_per_sec;             // 0x18: Segments per section (1)
    uint32_t secs_per_zone;            // 0x1C: Sections per zone (1)
    uint32_t checksum_offset;          // 0x20: Checksum offset
    uint64_t block_count;              // 0x24: Total block count
    uint32_t section_count;            // 0x2C: Total sections
    uint32_t segment_count;            // 0x30: Total segments
    uint32_t segment_count_ckpt;       // 0x34: Segments for checkpoint (2)
    uint32_t segment_count_sit;        // 0x38: Segments for SIT
    uint32_t segment_count_nat;        // 0x3C: Segments for NAT
    uint32_t segment_count_ssa;        // 0x40: Segments for SSA
    uint32_t segment_count_main;       // 0x44: Segments for main area
    uint32_t segment0_blkaddr;         // 0x48: Segment 0 start block address (512)
    uint32_t cp_blkaddr;               // 0x4C: Checkpoint block address (512)
    uint32_t sit_blkaddr;              // 0x50: SIT block address
    uint32_t nat_blkaddr;              // 0x54: NAT block address
    uint32_t ssa_blkaddr;              // 0x58: SSA block address
    uint32_t main_blkaddr;             // 0x5C: Main area start block address
    uint32_t root_ino;                 // 0x60: Root inode number (3)
    uint32_t node_ino;                 // 0x64: Node inode number (1)
    uint32_t meta_ino;                 // 0x68: Meta inode number (2)
    uint8_t  uuid[16];                 // 0x6C: 128-bit volume UUID
    uint16_t volume_name[512];         // 0x7C: UTF-16LE volume label
    uint32_t extension_count;          // 0x47C: Extension count
    uint8_t  extension_list[64][8];    // 0x480: Extension strings
    uint32_t cp_payload;               // 0x680: Checkpoint payload blocks
    uint8_t  version[256];             // 0x684: Kernel version
    uint8_t  init_version[256];        // 0x784: Initial version
    uint32_t feature;                  // 0x884 (2180): Feature bits
    uint8_t  encryption_level;         // 0x888 (2184): Encryption level
    uint8_t  encrypt_pw_salt[16];      // 0x889 (2185): Salt
    uint8_t  devs_and_quotas[609];     // 0x899 (2201): Devices, quotas, and error status
    uint8_t  reserved[258];            // 0xAFA (2810): Reserved region
    uint32_t crc;                      // 0xBFC (3068): Superblock F2fsCrc32
};
static_assert(sizeof(F2fsSuperBlock) == 3072, "F2fsSuperBlock must be exactly 3072 bytes");

// ============================================================================
// F2FS Checkpoint (struct f2fs_checkpoint) - 192 bytes base + bitmap start
// ============================================================================
struct F2fsCheckpoint {
    uint64_t checkpoint_ver;           // 0x00 (0): Checkpoint version
    uint64_t user_block_count;         // 0x08 (8): Total user blocks
    uint64_t valid_block_count;        // 0x10 (16): Valid blocks allocated
    uint32_t rsvd_segment_count;       // 0x18 (24): Reserved segments
    uint32_t overprov_segment_count;   // 0x1C (28): Overprovision segments
    uint32_t free_segment_count;       // 0x20 (32): Free segments in main area
    uint32_t cur_node_segno[8];        // 0x24 (36): Current node segments (8)
    uint16_t cur_node_blkoff[8];       // 0x44 (68): Current node block offsets (8)
    uint32_t cur_data_segno[8];        // 0x54 (84): Current data segments (8)
    uint16_t cur_data_blkoff[8];       // 0x74 (116): Current data block offsets (8)
    uint32_t ckpt_flags;               // 0x84 (132): Checkpoint flags
    uint32_t cp_pack_total_block_count;// 0x88 (136): CP pack total blocks
    uint32_t cp_pack_start_sum;        // 0x8C (140): Start block of data summary
    uint32_t valid_node_count;         // 0x90 (144): Valid node count
    uint32_t valid_inode_count;        // 0x94 (148): Valid inode count
    uint32_t next_free_nid;            // 0x98 (152): Next free node ID
    uint32_t sit_ver_bitmap_bytesize;  // 0x9C (156): SIT version bitmap size
    uint32_t nat_ver_bitmap_bytesize;  // 0xA0 (160): NAT version bitmap size
    uint32_t checksum_offset;          // 0xA4 (164): Checksum offset
    uint64_t elapsed_time;             // 0xA8 (168): Elapsed time
    uint8_t  alloc_type[16];           // 0xB0 (176): Allocation types (16)
    uint8_t  sit_nat_version_bitmap[64];//0xC0 (192): Version bitmaps
};
static_assert(sizeof(F2fsCheckpoint) == 256, "F2fsCheckpoint header size check");

// ============================================================================
// Directory Entry (struct f2fs_dir_entry) - 11 bytes
// ============================================================================
struct F2fsDirEntry {
    uint32_t hash_code;                // Hash code of filename
    uint32_t ino;                      // Inode number
    uint16_t name_len;                 // Length of filename
    uint8_t  file_type;                // File type (F2FS_FT_REG_FILE, F2FS_FT_DIR)
};
static_assert(sizeof(F2fsDirEntry) == 11, "F2fsDirEntry must be exactly 11 bytes");

// ============================================================================
// Directory Block (struct f2fs_dentry_block) - 4096 bytes
// ============================================================================
struct F2fsDentryBlock {
    uint8_t      dentry_bitmap[SIZE_OF_DENTRY_BITMAP]; // 27 bytes
    uint8_t      reserved[SIZE_OF_RESERVED];           // 3 bytes
    F2fsDirEntry dentry[NR_DENTRY_IN_BLOCK];           // 214 * 11 = 2354 bytes
    uint8_t      filename[NR_DENTRY_IN_BLOCK][F2FS_SLOT_LEN]; // 214 * 8 = 1712 bytes
};
static_assert(sizeof(F2fsDentryBlock) == 4096, "F2fsDentryBlock must be exactly 4096 bytes");

// ============================================================================
// Default Inline Directory Block (inline_xattr=50, extra_isize=0 -> 3488 bytes)
// Starts at &i_addr[DEF_INLINE_RESERVED_SIZE] (+ extra_isize when F2FS_EXTRA_ATTR set)
// ============================================================================
struct F2fsInlineDentry {
    uint8_t      dentry_bitmap[SIZE_OF_INLINE_BITMAP]; // 23 bytes
    uint8_t      reserved[SIZE_OF_INLINE_RESERVED];    // 7 bytes
    F2fsDirEntry dentry[NR_INLINE_DENTRY];             // 182 * 11 = 2002 bytes
    uint8_t      filename[NR_INLINE_DENTRY][F2FS_SLOT_LEN]; // 182 * 8 = 1456 bytes
};
static_assert(sizeof(F2fsInlineDentry) == 3488, "F2fsInlineDentry default size must be 3488 bytes");

// ============================================================================
// Node Footer (struct node_footer) - 24 bytes at end of each 4KB f2fs_node
// Canonical Linux F2FS on-disk layout: nid, ino, flag, cp_ver (64-bit), next_blkaddr
// ============================================================================
struct F2fsNodeFooter {
    uint32_t nid;                      // 0x00: Node ID
    uint32_t ino;                      // 0x04: Inode number of file
    uint32_t flag;                     // 0x08: Node flags (bit 31 = F2FS_NODE_FLAG_CHKSUM)
    uint64_t cp_ver;                   // 0x0C: 64-bit Checkpoint version
    uint32_t next_blkaddr;             // 0x14: Next block address (or node CRC32 when F2FS_NODE_FLAG_CHKSUM set)
};
static_assert(sizeof(F2fsNodeFooter) == 24, "F2fsNodeFooter must be exactly 24 bytes");
static_assert(offsetof(F2fsNodeFooter, flag) == 8, "F2fsNodeFooter::flag offset check");
static_assert(offsetof(F2fsNodeFooter, cp_ver) == 12, "F2fsNodeFooter::cp_ver offset check");
static_assert(offsetof(F2fsNodeFooter, next_blkaddr) == 20, "F2fsNodeFooter::next_blkaddr offset check");

// ============================================================================
// F2FS Inode (struct f2fs_inode) - 4072 bytes
// ============================================================================
struct F2fsInode {
    uint16_t i_mode;                   // 0x00: File mode (octal 040755, 0100644)
    uint8_t  i_advise;                 // 0x02: File hints
    uint8_t  i_inline;                 // 0x03: Inline flags
    uint32_t i_uid;                    // 0x04: User ID
    uint32_t i_gid;                    // 0x08: Group ID
    uint32_t i_links;                  // 0x0C: Hard links count
    uint64_t i_size;                   // 0x10: File size in bytes
    uint64_t i_blocks;                 // 0x18: Total blocks allocated
    uint64_t i_atime;                  // 0x20: Access time
    uint64_t i_ctime;                  // 0x28: Change time
    uint64_t i_mtime;                  // 0x30: Modification time
    uint32_t i_atime_nsec;             // 0x38: Access time nsec
    uint32_t i_ctime_nsec;             // 0x3C: Change time nsec
    uint32_t i_mtime_nsec;             // 0x40: Modification time nsec
    uint32_t i_generation;             // 0x44: File version
    uint32_t i_current_depth;          // 0x48: Directory depth
    uint32_t i_xattr_nid;              // 0x4C: Extended attributes node
    uint32_t i_flags;                  // 0x50: File attributes
    uint32_t i_pino;                   // 0x54: Parent inode number
    uint32_t i_namelen;                // 0x58: Filename length
    uint8_t  i_name[F2FS_NAME_LEN];    // 0x5C: Filename for SPOR (255 bytes)
    uint8_t  i_dir_level;              // 0x15B: Directory level
    uint8_t  i_ext[12];                // 0x15C: Cached largest extent
    uint32_t i_addr[DEF_ADDRS_PER_INODE];//0x168: Direct block addresses (923 * 4 = 3692 bytes)
    uint32_t i_nid[5];                 // Direct & Indirect node pointers (20 bytes)
};

// ============================================================================
// Direct Node Block (struct direct_node) - 4072 bytes
// ============================================================================
struct F2fsDirectNode {
    uint32_t addr[ADDRS_PER_BLOCK];
};
static_assert(sizeof(F2fsDirectNode) == 4072, "F2fsDirectNode must be 4072 bytes");

// ============================================================================
// Indirect Node Block (struct indirect_node) - 4072 bytes
// ============================================================================
struct F2fsIndirectNode {
    uint32_t nid[NIDS_PER_BLOCK];
};
static_assert(sizeof(F2fsIndirectNode) == 4072, "F2fsIndirectNode must be 4072 bytes");

// ============================================================================
// Full 4KB F2FS Node Block (struct f2fs_node) - 4096 bytes
// ============================================================================
struct F2fsNode {
    union {
        F2fsInode        inode;
        F2fsDirectNode   dn;
        F2fsIndirectNode in;
        uint8_t          raw[4096 - sizeof(F2fsNodeFooter)];
    };
    F2fsNodeFooter footer;
};
static_assert(sizeof(F2fsNode) == 4096, "F2fsNode must be exactly 4096 bytes");

// ============================================================================
// Node Address Table (NAT) Entry (struct f2fs_nat_entry) - 9 bytes
// ============================================================================
struct F2fsNatEntry {
    uint8_t  version;                  // Node version
    uint32_t ino;                      // Inode number
    uint32_t block_addr;               // Physical block address
};
static_assert(sizeof(F2fsNatEntry) == 9, "F2fsNatEntry must be 9 bytes");

// ============================================================================
// NAT Block (struct f2fs_nat_block) - 4096 bytes
// ============================================================================
struct F2fsNatBlock {
    F2fsNatEntry entries[NAT_ENTRY_PER_BLOCK]; // 455 * 9 = 4095 bytes
    uint8_t      padding;                      // 1 byte padding -> 4096 bytes
};
static_assert(sizeof(F2fsNatBlock) == 4096, "F2fsNatBlock must be 4096 bytes");

// ============================================================================
// Segment Information Table (SIT) Entry (struct f2fs_sit_entry) - 74 bytes
// ============================================================================
struct F2fsSitEntry {
    uint16_t vblocks;                         // [9:0] valid block count, [15:10] segment type
    uint8_t  valid_map[SIT_VBLOCK_MAP_SIZE];  // 512-bit MSB-first valid block bitmap
    uint64_t mtime;                           // Last modification time (seconds)
};
static_assert(sizeof(F2fsSitEntry) == 74, "F2fsSitEntry must be 74 bytes");

// ============================================================================
// SIT Block (struct f2fs_sit_block) - 4096 bytes
// ============================================================================
struct F2fsSitBlock {
    F2fsSitEntry entries[SIT_ENTRY_PER_BLOCK]; // 55 * 74 = 4070 bytes
    uint8_t      padding[26];                  // Pad to 4096 bytes
};
static_assert(sizeof(F2fsSitBlock) == 4096, "F2fsSitBlock must be 4096 bytes");

// ============================================================================
// Segment Summary Area (SSA) Entry, Footer, and Block - 4096 bytes
// ============================================================================
struct F2fsSummary {
    uint32_t nid;                      // Owner node ID
    uint8_t  version;                  // Node version
    uint16_t ofs_in_node;              // Logical block offset within node
};
static_assert(sizeof(F2fsSummary) == 7, "F2fsSummary must be 7 bytes");

struct F2fsSummaryFooter {
    uint8_t  entry_type;               // SUM_TYPE_DATA (0) or SUM_TYPE_NODE (1)
    uint32_t check_sum;                // F2fsCrc32 over bytes [0..4092)
};
static_assert(sizeof(F2fsSummaryFooter) == 5, "F2fsSummaryFooter must be 5 bytes");

struct F2fsSummaryBlock {
    F2fsSummary       entries[F2FS_BLOCKS_PER_SEGMENT]; // 512 * 7 = 3584 bytes
    uint8_t           journal[SUM_JOURNAL_SIZE];        // 507 bytes
    F2fsSummaryFooter footer;                           // 5 bytes
};
static_assert(sizeof(F2fsSummaryBlock) == 4096, "F2fsSummaryBlock must be 4096 bytes");

#pragma pack(pop)

// Dynamic inline layout computed per inode (honors DEF_INLINE_RESERVED_SIZE + extra_isize + inline_xattr)
struct F2fsInodeLayout {
    uint32_t extraSlots{0};            // extra_isize / 4
    uint32_t xattrSlots{0};            // inline xattr slots at end of i_addr
    uint32_t addrPerInode{DEF_ADDRS_PER_INODE};
    size_t   inlineOffsetBytes{4};     // Byte offset into i_addr where inline data/dentry starts
    size_t   maxInlineBytes{0};        // Available bytes for inline data/dentry
    uint32_t nrInlineDentry{0};        // Dynamic NR_INLINE_DENTRY
    size_t   inlineBitmapBytes{0};     // (nrInlineDentry + 7) / 8
    size_t   inlineReservedBytes{0};   // Padding between bitmap and dentry[]
};

// ============================================================================
// In-Memory Representation Models
// ============================================================================
struct F2fsDirEntryInfo {
    uint32_t    inodeNumber{0};
    std::string name;
    uint8_t     fileType{F2FS_FT_REG_FILE};
};

struct F2fsAllocatorStats {
    uint64_t totalMainBlocks{0};
    uint64_t validBlocks{0};
    uint64_t freeBlocks{0};
    uint32_t totalMainSegments{0};
    uint32_t freeSegments{0};
    uint32_t validNodes{0};
    uint32_t validInodes{0};
    uint32_t nextFreeNid{0};
    uint64_t checkpointVer{0};
    uint32_t activeCheckpointSlot{0};
};

struct F2fsScrubReport {
    uint64_t    totalBlocks{0};
    uint64_t    validBlocks{0};
    uint64_t    freeBlocks{0};
    uint32_t    totalSegments{0};
    uint32_t    validNodes{0};
    uint32_t    validInodes{0};
    uint64_t    scannedBlocks{0};
    uint64_t    scannedInodes{0};
    uint64_t    errorsDetected{0};
    std::string volumeLabel;
    bool        isClean{true};

    // Detailed on-disk fsck diagnostics
    bool        sb0Valid{false};
    bool        sb1Valid{false};
    bool        usedBackupSb{false};
    bool        cp0Valid{false};
    bool        cp1Valid{false};
    uint64_t    activeCheckpointVer{0};
    uint32_t    activeCheckpointSlot{0};
    uint64_t    natEntriesChecked{0};
    uint64_t    sitBlocksVerified{0};
    uint64_t    ssaBlocksVerified{0};
    uint64_t    nodeBlocksVerified{0};
    uint64_t    dataBlocksVerified{0};
    uint64_t    metadataErrors{0};
    uint64_t    dataErrors{0};
    std::vector<std::string> findings;
};

} // namespace titanf2fs
