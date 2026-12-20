// ============================================================
// vfs.hpp
// Virtual File System - an in-memory, low-level filesystem.
//
// Companion to MemorySystem.cpp. The VFS does not allocate
// memory itself: the caller provides a contiguous buffer and
// its size. A logging callback can be installed at format
// time to receive diagnostics.
//
// Style is deliberately low-level and mirrors the CP+ VM:
//
//   - Global state. One filesystem, one superblock, one
//     inode table. There is no need for multiple instances.
//
//   - Free functions. fs_create, fs_read, fs_write. Methods
//     would hide the fact that these operate on global data.
//
//   - Enums and PODs. No virtual functions, no templates
//     beyond what is strictly needed.
//
//   - Errors as sentinels. Functions return FsError, or
//     INVALID_INODE for "invalid inode".
//
// Buffer layout (byte offsets):
//
//   0x0000  superblock         (1 block, 512 bytes)
//   0x0200  inode table        (MAX_INODES * INODE_SIZE)
//   0x2200  block bitmap       (MAX_BLOCKS / 8 bytes)
//   0x2280  data blocks        (MAX_BLOCKS * BLOCK_SIZE)
//
// All offsets are computed from the constants below.
//
// ============================================================

#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <functional>
#include <vector>

namespace vfs {

// ============================================================
// SECTION 1: TYPES AND CONSTANTS
// ============================================================

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// A block is the smallest unit of storage.
constexpr std::size_t BLOCK_SIZE = 512;

// Total number of inodes and data blocks.
constexpr u32 MAX_INODES = 256;
constexpr u32 MAX_BLOCKS = 1024;

// Size of one inode in bytes.
constexpr u16 INODE_SIZE = 64;

// Direct block pointers per inode.
constexpr u16 INODE_DIRECT = 8;

// Maximum file size in bytes.
constexpr u32 MAX_FILE_SIZE = INODE_DIRECT * BLOCK_SIZE;

// Directory entry layout.
constexpr std::size_t NAME_MAX = 27;
constexpr u16 DIRENTRY_SIZE = 32;

// Magic number and version.
constexpr u32 VFS_MAGIC   = 0x56465331;   // "VFS1"
constexpr u16 VFS_VERSION = 1;

// Sentinel for "invalid inode".
constexpr u32 INVALID_INODE = 0xFFFFFFFFu;

// Root directory is always inode 0.
constexpr u32 ROOT_INODE = 0;

// ============================================================
// SECTION 2: LAYOUT
// ============================================================

struct Layout {
    static constexpr std::size_t super_offset  = 0;
    static constexpr std::size_t super_size    = BLOCK_SIZE;

    static constexpr std::size_t inode_offset  = super_offset + super_size;
    static constexpr std::size_t inode_size    = MAX_INODES * INODE_SIZE;

    static constexpr std::size_t bitmap_offset = inode_offset + inode_size;
    static constexpr std::size_t bitmap_size   = (MAX_BLOCKS + 7) / 8;

    static constexpr std::size_t blocks_offset = bitmap_offset + bitmap_size;
    static constexpr std::size_t blocks_size   = MAX_BLOCKS * BLOCK_SIZE;

    static constexpr std::size_t total_size    = blocks_offset + blocks_size;

    static constexpr std::size_t inode_pos(u32 idx) {
        return inode_offset + idx * INODE_SIZE;
    }

    static constexpr std::size_t block_pos(u32 idx) {
        return blocks_offset + idx * BLOCK_SIZE;
    }
};

// ============================================================
// SECTION 3: DATA STRUCTURES
// ============================================================

struct Superblock {
    u32 magic        = VFS_MAGIC;
    u16 version      = VFS_VERSION;
    u16 block_size   = static_cast<u16>(BLOCK_SIZE);

    u32 total_inodes = MAX_INODES;
    u32 free_inodes  = MAX_INODES;

    u32 total_blocks = MAX_BLOCKS;
    u32 free_blocks  = MAX_BLOCKS;

    u32 root_inode   = ROOT_INODE;
    u32 reserved     = 0;

    bool valid() const {
        return magic == VFS_MAGIC
            && version == VFS_VERSION
            && block_size == BLOCK_SIZE;
    }
};

static_assert(sizeof(Superblock) <= BLOCK_SIZE,
              "Superblock must fit in BLOCK_SIZE bytes");

enum class InodeType : u8 {
    Free = 0,
    File = 1,
    Dir  = 2,
};

struct Inode {
    InodeType type       = InodeType::Free;
    u8        flags      = 0;
    u16       link_count = 0;
    u32       size       = 0;
    u64       created    = 0;
    u64       modified   = 0;
    u32       direct[INODE_DIRECT]{};

    bool is_free() const { return type == InodeType::Free; }
    bool is_file() const { return type == InodeType::File; }
    bool is_dir()  const { return type == InodeType::Dir;  }
};

static_assert(sizeof(Inode) <= INODE_SIZE,
              "Inode must fit in INODE_SIZE bytes");

struct DirEntry {
    u32  inode = 0;
    char name[DIRENTRY_SIZE - sizeof(u32)]{};

    bool is_free() const { return inode == 0; }
};

static_assert(sizeof(DirEntry) == DIRENTRY_SIZE,
              "DirEntry must be exactly DIRENTRY_SIZE bytes");

// ============================================================
// SECTION 4: ERROR CODES
// ============================================================

enum class FsError : u32 {
    Ok              = 0,
    NoBuffer        = 1,
    BufferTooSmall  = 2,
    InvalidInode    = 3,
    NotADirectory   = 4,
    NotAFile        = 5,
    NameTooLong     = 6,
    AlreadyExists   = 7,
    NotFound        = 8,
    DirectoryFull   = 9,
    NoSpace         = 10,
    FileTooLarge    = 11,
    NotEmpty        = 12,
    InvalidPath     = 13,
    NotMounted      = 14,
    BadMagic        = 15,
};

const char* fs_error_string(FsError e);

// ============================================================
// SECTION 5: LOGGING
// ============================================================
//
// The VFS never writes to stdout on its own. Instead, the
// caller installs a logging callback at format time. The
// callback receives a level and a message. This keeps the
// VFS independent of any particular logging implementation.
//
// ============================================================

enum class LogLevel : u8 {
    Info    = 0,
    Warning = 1,
    Error   = 2,
};

using LogFn = std::function<void(LogLevel level, const char* message)>;

// Install or replace the logging callback. Passing nullptr
// disables logging.
void fs_set_logger(LogFn logger);

// ============================================================
// SECTION 6: PUBLIC API
// ============================================================

// ------------------------------------------------------------
// Lifecycle
// ------------------------------------------------------------

// Create a new filesystem inside the given buffer. The buffer
// must remain valid for the lifetime of the filesystem.
FsError fs_format(unsigned char* buffer, std::size_t size,
                  LogFn logger = nullptr);

// Attach to an existing filesystem already present in the
// buffer. Unlike fs_format, this does not overwrite the
// buffer: it reads the superblock and validates it. Use this
// to open a saved image.
FsError fs_mount(unsigned char* buffer, std::size_t size,
                 LogFn logger = nullptr);

// Reset the filesystem to its initial empty state, reusing
// the existing buffer.
FsError fs_reset();

// Unmount the filesystem. Does not free the buffer; that is
// the caller's responsibility.
void fs_unmount();

// True if the filesystem is currently mounted.
bool fs_mounted();

// Read-only access to the superblock.
const Superblock& fs_superblock();

// ------------------------------------------------------------
// Files and directories
// ------------------------------------------------------------

// Create a regular file. Returns INVALID_INODE on failure.
u32 fs_create(u32 parent, const std::string& name);

// Create a directory. Returns INVALID_INODE on failure.
u32 fs_mkdir(u32 parent, const std::string& name);

// Remove a file or an empty directory.
FsError fs_unlink(u32 parent, const std::string& name);

// Rename a file or directory within the same parent, or
// move it to a different parent directory. The new name
// must not already exist in the target directory.
//
// The operation is atomic with respect to the API: either
// the entry appears under the new name, or the filesystem
// is left unchanged. Partial states are not observable.
FsError fs_rename(u32 old_parent, const std::string& old_name,
                  u32 new_parent, const std::string& new_name);                 
// Look up a name in a directory. Returns INVALID_INODE if
// the name is not found.
u32 fs_lookup(u32 dir, const std::string& name);

// Resolve a path like "/etc/passwd". Returns INVALID_INODE
// if the path does not exist.
u32 fs_resolve(const std::string& path);

// ------------------------------------------------------------
// Reading and writing
// ------------------------------------------------------------

// Read up to len bytes at the given offset. Returns the
// number of bytes read.
u32 fs_read(u32 inode, u32 offset, void* dst, u32 len);

// Write up to len bytes. The file grows as needed.
// Returns the number of bytes written.
u32 fs_write(u32 inode, u32 offset, const void* src, u32 len);

// Resize a file. If larger, the new region is zero-filled.
// If smaller, trailing blocks are released.
FsError fs_truncate(u32 inode, u32 new_size);

// ------------------------------------------------------------
// Directory listing
// ------------------------------------------------------------

struct DirItem {
    std::string name;
    u32 inode;
    InodeType type;
    u32 size;
};

FsError fs_list(u32 dir, std::vector<DirItem>& out);

// ------------------------------------------------------------
// Metadata
// ------------------------------------------------------------

struct Stat {
    u32 inode;
    u32 size;
    InodeType type;
    u16 link_count;
    u64 created;
    u64 modified;
};

FsError fs_stat(u32 inode, Stat& out);

// ------------------------------------------------------------
// Debugging and integrity
// ------------------------------------------------------------

// Print a full dump of the filesystem to the log.
void fs_dump();

// Print a usage summary.
void fs_usage();

// Verify the filesystem. Returns the number of problems found.
u32 fs_check();

// ============================================================
// SECTION 7: INTERNAL API (visible for testing)
// ============================================================

namespace internal {

u8*         buffer();
std::size_t buffer_size();

// Bitmap.
bool bitmap_test(u32 idx);
void bitmap_set(u32 idx);
void bitmap_clear(u32 idx);

// Block allocation.
u32  alloc_block();
void free_block(u32 block);

// Inode serialization.
void load_inode(u32 idx, Inode& out);
void store_inode(u32 idx, const Inode& in);

// Inode allocation.
u32  alloc_inode(InodeType type);
void free_inode(u32 idx);

// Free every block referenced by an inode.
void free_inode_blocks(Inode& in);

// Directory primitives.
FsError dir_insert(u32 dir, const std::string& name, u32 child);
FsError dir_remove(u32 dir, const std::string& name);
u32     dir_lookup(u32 dir, const std::string& name);

// Timestamp.
u64 now();

} // namespace internal

} // namespace vfs
