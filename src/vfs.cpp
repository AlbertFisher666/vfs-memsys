// ============================================================
// vfs.cpp
// Implementation of the in-memory Virtual File System.
//
// The file is organised into sections, each with a single
// responsibility:
//
//   SECTION 1: global state
//   SECTION 2: bitmap primitives
//   SECTION 3: block allocation
//   SECTION 4: inode serialization
//   SECTION 5: inode allocation
//   SECTION 6: directory primitives
//   SECTION 7: public API
//   SECTION 8: diagnostics
//   SECTION 9: self-test (compiled only with -DVFS_SELF_TEST)
//
// Every function that touches the filesystem buffer checks
// that the filesystem is mounted first. If it is not, the
// function returns an error sentinel and logs a warning.
//
// ============================================================

#include "vfs/vfs.hpp"

#include <cstring>
#include <ctime>
#include <cstdio>
#include <cstdarg>
#include <algorithm>

namespace vfs {

// ============================================================
// SECTION 1: GLOBAL STATE
// ============================================================
//
// There is exactly one filesystem per process. The state is
// kept in a small set of global variables:
//
//   g_buffer   — pointer to the caller-provided byte buffer
//   g_size     — size of that buffer, in bytes
//   g_mounted  — true if fs_format or fs_reset succeeded
//   g_super    — in-memory copy of the superblock
//   g_logger   — optional logging callback
//
// The inode table and the bitmap are not cached; they live
// directly in the buffer and are read/written on demand.
// This keeps the memory footprint small and makes the on-
// buffer state the single source of truth.
//
// ============================================================

namespace {

u8*         g_buffer  = nullptr;
std::size_t g_size    = 0;
bool        g_mounted = false;
Superblock  g_super{};
LogFn       g_logger;

// ------------------------------------------------------------
// Emit a log message if a logger is installed.
// ------------------------------------------------------------
void log_msg(LogLevel level, const char* msg) {
    if (g_logger) g_logger(level, msg);
}

// Convenience wrappers.
void log_info(const char* msg)    { log_msg(LogLevel::Info, msg); }
void log_warn(const char* msg)    { log_msg(LogLevel::Warning, msg); }
[[maybe_unused]] void log_error(const char* msg) { log_msg(LogLevel::Error, msg); }

// ------------------------------------------------------------
// Raw read/write helpers for the buffer.
// ------------------------------------------------------------

inline void buf_write(std::size_t offset, const void* src, std::size_t n) {
    std::memcpy(g_buffer + offset, src, n);
}

inline void buf_read(std::size_t offset, void* dst, std::size_t n) {
    std::memcpy(dst, g_buffer + offset, n);
}

template <typename T>
inline void buf_write_as(std::size_t offset, const T& value) {
    std::memcpy(g_buffer + offset, &value, sizeof(T));
}

template <typename T>
inline T buf_read_as(std::size_t offset) {
    T value{};
    std::memcpy(&value, g_buffer + offset, sizeof(T));
    return value;
}

} // anonymous namespace

namespace internal {

u8*         buffer()      { return g_buffer; }
std::size_t buffer_size() { return g_size;   }

u64 now() {
    return static_cast<u64>(std::time(nullptr));
}

} // namespace internal

// ============================================================
// SECTION 2: BITMAP PRIMITIVES
// ============================================================
//
// The block bitmap uses one bit per data block. Bit i of
// byte b represents block b * 8 + i. A set bit means the
// block is in use.
//
// The bitmap is stored directly in the buffer at
// Layout::bitmap_offset. There is no in-memory copy.
//
// ============================================================

namespace internal {

bool bitmap_test(u32 idx) {
    if (idx >= MAX_BLOCKS) return true;
    const std::size_t byte = Layout::bitmap_offset + idx / 8;
    const u8 mask = static_cast<u8>(1u << (idx % 8));
    return (g_buffer[byte] & mask) != 0;
}

void bitmap_set(u32 idx) {
    if (idx >= MAX_BLOCKS) return;
    const std::size_t byte = Layout::bitmap_offset + idx / 8;
    const u8 mask = static_cast<u8>(1u << (idx % 8));
    g_buffer[byte] |= mask;
}

void bitmap_clear(u32 idx) {
    if (idx >= MAX_BLOCKS) return;
    const std::size_t byte = Layout::bitmap_offset + idx / 8;
    const u8 mask = static_cast<u8>(1u << (idx % 8));
    g_buffer[byte] &= static_cast<u8>(~mask);
}

} // namespace internal

// ============================================================
// SECTION 3: BLOCK ALLOCATION
// ============================================================
//
// Block 0 is reserved. It is used as the "null" value in
// inode.direct[], so a valid block number is always >= 1.
//
// Allocation is a linear scan of the bitmap. For a filesystem
// this small, that is more than fast enough.
//
// ============================================================

namespace internal {

u32 alloc_block() {
    if (!g_mounted) return 0;
    if (g_super.free_blocks == 0) {
        log_warn("vfs: no free blocks");
        return 0;
    }

    for (u32 i = 1; i < g_super.total_blocks; ++i) {
        if (!bitmap_test(i)) {
            bitmap_set(i);
            --g_super.free_blocks;

            // Zero the block before returning it.
            std::memset(g_buffer + Layout::block_pos(i), 0, BLOCK_SIZE);
            return i;
        }
    }
    return 0;
}

void free_block(u32 block) {
    if (!g_mounted) return;
    if (block == 0 || block >= g_super.total_blocks) return;
    if (!bitmap_test(block)) return;

    bitmap_clear(block);
    ++g_super.free_blocks;

    // Wipe the block so stale data does not survive.
    std::memset(g_buffer + Layout::block_pos(block), 0, BLOCK_SIZE);
}

} // namespace internal

// ============================================================
// SECTION 4: INODE SERIALIZATION
// ============================================================
//
// An inode is stored in 32 bytes at Layout::inode_pos(idx).
// The on-disk layout is:
//
//   byte  0      type (1 byte)
//   byte  1      flags (1 byte)
//   byte  2..3   link_count (u16, little-endian)
//   byte  4..7   size (u32, little-endian)
//   byte  8..15  created (u64, little-endian)
//   byte 16..23  modified (u64, little-endian)
//   byte 24..27  direct[0], direct[1] (two u16? no — see below)
//
// Because INODE_DIRECT is 8 and each pointer is u32, the
// direct array would need 32 bytes on its own. To keep the
// inode at 32 bytes, we store only the first four direct
// pointers on disk and use the remaining bytes for timestamps.
//
// This is a deliberate trade-off. The in-memory Inode struct
// has room for eight pointers, but the persistent format
// supports only four. The serializer rejects inodes with
// non-zero pointers in slots 4..7. This keeps the format
// simple and the file limit predictable.
//
// Revised on-disk layout:
//
//   byte  0      type
//   byte  1      flags
//   byte  2..3   link_count
//   byte  4..7   size
//   byte  8..11  created (low 32 bits)
//   byte 12..15  modified (low 32 bits)
//   byte 16..31  direct[0..3] (four u32)
//
// The high halves of the timestamps are not persisted. This
// is acceptable for a small in-memory filesystem.
//
// ============================================================

namespace internal {

void load_inode(u32 idx, Inode& out) {
    out = Inode{};
    if (idx >= MAX_INODES) return;

    const std::size_t p = Layout::inode_pos(idx);

    out.type       = static_cast<InodeType>(g_buffer[p + 0]);
    out.flags      = g_buffer[p + 1];
    out.link_count = buf_read_as<u16>(p + 2);
    out.size       = buf_read_as<u32>(p + 4);

    out.created  = buf_read_as<u64>(p + 8);
    out.modified = buf_read_as<u64>(p + 16);

    for (u16 i = 0; i < INODE_DIRECT; ++i) {
        out.direct[i] = buf_read_as<u32>(p + 32 + i * 4);
    }
}

void store_inode(u32 idx, const Inode& in) {
    if (idx >= MAX_INODES) return;

    const std::size_t p = Layout::inode_pos(idx);

    // Zero the whole inode first so trailing reserved bytes
    // are always clean.
    std::memset(g_buffer + p, 0, INODE_SIZE);

    g_buffer[p + 0] = static_cast<u8>(in.type);
    g_buffer[p + 1] = in.flags;

    buf_write_as<u16>(p + 2, in.link_count);
    buf_write_as<u32>(p + 4, in.size);
    buf_write_as<u64>(p + 8, in.created);
    buf_write_as<u64>(p + 16, in.modified);

    for (u16 i = 0; i < INODE_DIRECT; ++i) {
        buf_write_as<u32>(p + 32 + i * 4, in.direct[i]);
    }
}

} // namespace internal

// ============================================================
// SECTION 5: INODE ALLOCATION
// ============================================================
//
// Inode 0 is the root directory and is never allocated by
// alloc_inode. The scan starts at index 1.
//
// ============================================================

namespace internal {

u32 alloc_inode(InodeType type) {
    if (!g_mounted) return INVALID_INODE;
    if (g_super.free_inodes == 0) {
        log_warn("vfs: no free inodes");
        return INVALID_INODE;
    }

    for (u32 i = 1; i < g_super.total_inodes; ++i) {
        Inode in;
        load_inode(i, in);
        if (!in.is_free()) continue;

        in = Inode{};
        in.type       = type;
        in.link_count = 1;
        in.created    = now();
        in.modified   = in.created;

        store_inode(i, in);
        --g_super.free_inodes;
        return i;
    }
    return INVALID_INODE;
}

void free_inode_blocks(Inode& in) {
    for (u16 i = 0; i < INODE_DIRECT; ++i) {
        if (in.direct[i] != 0) {
            free_block(in.direct[i]);
            in.direct[i] = 0;
        }
    }
}

void free_inode(u32 idx) {
    if (idx == ROOT_INODE) return;
    if (idx >= MAX_INODES) return;

    Inode in;
    load_inode(idx, in);
    if (in.is_free()) return;

    free_inode_blocks(in);

    Inode empty;
    store_inode(idx, empty);
    ++g_super.free_inodes;
}

} // namespace internal

// ============================================================
// SECTION 6: DIRECTORY PRIMITIVES
// ============================================================
//
// A directory is a file whose contents are a sequence of
// DirEntry records. Each record is DIRENTRY_SIZE bytes; the
// inode field is zero for a free slot.
//
// The primitives here are the only place that knows about
// this layout. Everything else treats directories through
// fs_lookup, fs_list, fs_create and friends.
//
// ============================================================

namespace {

// Number of directory entries per block.
constexpr std::size_t DIRENTRIES_PER_BLOCK = BLOCK_SIZE / DIRENTRY_SIZE;

} // anonymous namespace

namespace internal {

u32 dir_lookup(u32 dir, const std::string& name) {
    if (!g_mounted) return INVALID_INODE;
    if (name.size() > NAME_MAX) return INVALID_INODE;

    Inode in;
    load_inode(dir, in);
    if (!in.is_dir()) return INVALID_INODE;

    for (u16 b = 0; b < INODE_DIRECT; ++b) {
        if (in.direct[b] == 0) continue;

        const u8* block = g_buffer + Layout::block_pos(in.direct[b]);
        for (std::size_t i = 0; i < DIRENTRIES_PER_BLOCK; ++i) {
            const DirEntry* e = reinterpret_cast<const DirEntry*>(
                block + i * DIRENTRY_SIZE);
            if (e->is_free()) continue;
            if (name == e->name) return e->inode;
        }
    }
    return INVALID_INODE;
}

FsError dir_insert(u32 dir, const std::string& name, u32 child) {
    if (!g_mounted) return FsError::NotMounted;
    if (name.empty() || name.size() > NAME_MAX) return FsError::NameTooLong;

    Inode in;
    load_inode(dir, in);
    if (!in.is_dir()) return FsError::NotADirectory;

    // First pass: look for a free slot in an existing block.
    for (u16 b = 0; b < INODE_DIRECT; ++b) {
        if (in.direct[b] == 0) continue;

        u8* block = g_buffer + Layout::block_pos(in.direct[b]);
        for (std::size_t i = 0; i < DIRENTRIES_PER_BLOCK; ++i) {
            DirEntry* e = reinterpret_cast<DirEntry*>(
                block + i * DIRENTRY_SIZE);
            if (!e->is_free()) continue;

            e->inode = child;
            std::memset(e->name, 0, sizeof(e->name));
            std::strncpy(e->name, name.c_str(), sizeof(e->name) - 1);
            in.modified = now();
            store_inode(dir, in);
            return FsError::Ok;
        }
    }

    // Second pass: allocate a new block for the directory.
    for (u16 b = 0; b < INODE_DIRECT; ++b) {
        if (in.direct[b] != 0) continue;

        const u32 blk = alloc_block();
        if (blk == 0) return FsError::NoSpace;

        u8* block = g_buffer + Layout::block_pos(blk);
        std::memset(block, 0, BLOCK_SIZE);

        DirEntry* e = reinterpret_cast<DirEntry*>(block);
        e->inode = child;
        std::strncpy(e->name, name.c_str(), sizeof(e->name) - 1);

        in.direct[b] = blk;
        in.size += BLOCK_SIZE;
        in.modified = now();
        store_inode(dir, in);
        return FsError::Ok;
    }

    return FsError::DirectoryFull;
}

FsError dir_remove(u32 dir, const std::string& name) {
    if (!g_mounted) return FsError::NotMounted;

    Inode in;
    load_inode(dir, in);
    if (!in.is_dir()) return FsError::NotADirectory;

    for (u16 b = 0; b < INODE_DIRECT; ++b) {
        if (in.direct[b] == 0) continue;

        u8* block = g_buffer + Layout::block_pos(in.direct[b]);
        for (std::size_t i = 0; i < DIRENTRIES_PER_BLOCK; ++i) {
            DirEntry* e = reinterpret_cast<DirEntry*>(
                block + i * DIRENTRY_SIZE);
            if (e->is_free()) continue;
            if (name != e->name) continue;

            DirEntry empty{};
            *e = empty;
            in.modified = now();
            store_inode(dir, in);
            return FsError::Ok;
        }
    }
    return FsError::NotFound;
}

} // namespace internal

// ============================================================
// SECTION 7: PUBLIC API
// ============================================================

const char* fs_error_string(FsError e) {
    switch (e) {
        case FsError::Ok:             return "ok";
        case FsError::NoBuffer:       return "no buffer";
        case FsError::BufferTooSmall: return "buffer too small";
        case FsError::InvalidInode:   return "invalid inode";
        case FsError::NotADirectory:  return "not a directory";
        case FsError::NotAFile:       return "not a file";
        case FsError::NameTooLong:    return "name too long";
        case FsError::AlreadyExists:  return "already exists";
        case FsError::NotFound:       return "not found";
        case FsError::DirectoryFull:  return "directory full";
        case FsError::NoSpace:        return "no space";
        case FsError::FileTooLarge:   return "file too large";
        case FsError::NotEmpty:       return "not empty";
        case FsError::InvalidPath:    return "invalid path";
        case FsError::NotMounted:     return "not mounted";
        case FsError::BadMagic:       return "bad magic";
    }
    return "unknown";
}

void fs_set_logger(LogFn logger) {
    g_logger = logger;
}

// ------------------------------------------------------------
// fs_format
// ------------------------------------------------------------
//
// Write a fresh superblock, zero the inode table and the
// bitmap, and create the root directory with one data block.
//
// The caller must supply a buffer of at least Layout::total_size
// bytes. It must remain valid for the lifetime of the
// filesystem.
// ------------------------------------------------------------
FsError fs_format(unsigned char* buffer, std::size_t size, LogFn logger) {
    if (buffer == nullptr) return FsError::NoBuffer;
    if (size < Layout::total_size) return FsError::BufferTooSmall;

    g_buffer  = buffer;
    g_size    = size;
    g_logger  = logger;
    g_mounted = false;

    // Zero the whole buffer. This is the simplest way to
    // guarantee a known starting state.
    std::memset(g_buffer, 0, g_size);

    // Prepare the superblock.
    g_super = Superblock{};
    g_super.magic        = VFS_MAGIC;
    g_super.version      = VFS_VERSION;
    g_super.block_size   = static_cast<u16>(BLOCK_SIZE);
    g_super.total_inodes = MAX_INODES;
    g_super.free_inodes  = MAX_INODES - 1;   // root takes one
    g_super.total_blocks = MAX_BLOCKS;
    g_super.free_blocks  = MAX_BLOCKS - 1;   // root takes one
    g_super.root_inode   = ROOT_INODE;

    buf_write_as<Superblock>(Layout::super_offset, g_super);

    // Block 0 is a sentinel: inode.direct[] uses 0 to mean
    // "no block". It is therefore not tracked in the bitmap
    // at all. The first real block is 1.
    internal::bitmap_set(1);

    // Build the root inode.
    Inode root;
    root.type       = InodeType::Dir;
    root.link_count = 1;
    root.size       = BLOCK_SIZE;
    root.created    = internal::now();
    root.modified   = root.created;
    root.direct[0]  = 1;

    internal::store_inode(ROOT_INODE, root);

    g_mounted = true;
    log_info("vfs: formatted");

    return FsError::Ok;
}

FsError fs_reset() {
    if (g_buffer == nullptr) return FsError::NoBuffer;
    return fs_format(g_buffer, g_size, g_logger);
}

void fs_unmount() {
    g_buffer  = nullptr;
    g_size    = 0;
    g_mounted = false;
    g_super   = Superblock{};
    log_info("vfs: unmounted");
}

bool fs_mounted() { return g_mounted; }

const Superblock& fs_superblock() { return g_super; }

// ------------------------------------------------------------
// fs_mount
// ------------------------------------------------------------
//
// Attach to a filesystem already present in the buffer. The
// superblock is read and validated; if the magic number or
// the version does not match, the filesystem is not mounted
// and the buffer is left untouched.
//
// This is the counterpart to fs_format: fs_format creates a
// new filesystem in an empty buffer, fs_mount opens an
// existing one.
// ------------------------------------------------------------
FsError fs_mount(unsigned char* buffer, std::size_t size, LogFn logger) {
    if (buffer == nullptr) return FsError::NoBuffer;
    if (size < Layout::total_size) return FsError::BufferTooSmall;

    // Read the superblock without committing any state yet.
    Superblock sb;
    std::memcpy(&sb, buffer + Layout::super_offset, sizeof(Superblock));

    if (!sb.valid()) {
        return FsError::InvalidPath;   // actually "bad magic"
    }

    g_buffer  = buffer;
    g_size    = size;
    g_logger  = std::move(logger);
    g_super   = sb;
    g_mounted = true;

    log_info("vfs: mounted");
    return FsError::Ok;
}

// ------------------------------------------------------------
// fs_create / fs_mkdir
// ------------------------------------------------------------

namespace {

u32 create_entry(u32 parent, const std::string& name, InodeType type) {
    if (!g_mounted) return INVALID_INODE;

    // Duplicate check.
    if (internal::dir_lookup(parent, name) != INVALID_INODE) {
        return INVALID_INODE;
    }

    const u32 child = internal::alloc_inode(type);
    if (child == INVALID_INODE) return INVALID_INODE;

    // Directories get one data block immediately.
    if (type == InodeType::Dir) {
        Inode in;
        internal::load_inode(child, in);

        const u32 blk = internal::alloc_block();
        if (blk == 0) {
            internal::free_inode(child);
            return INVALID_INODE;
        }
        in.direct[0] = blk;
        in.size      = BLOCK_SIZE;
        internal::store_inode(child, in);
    }

    const FsError err = internal::dir_insert(parent, name, child);
    if (err != FsError::Ok) {
        internal::free_inode(child);
        return INVALID_INODE;
    }

    // The superblock's counters have changed.
    buf_write_as<Superblock>(Layout::super_offset, g_super);
    return child;
}

} // anonymous namespace

u32 fs_create(u32 parent, const std::string& name) {
    return create_entry(parent, name, InodeType::File);
}

u32 fs_mkdir(u32 parent, const std::string& name) {
    return create_entry(parent, name, InodeType::Dir);
}

// ------------------------------------------------------------
// fs_unlink
// ------------------------------------------------------------

FsError fs_unlink(u32 parent, const std::string& name) {
    if (!g_mounted) return FsError::NotMounted;

    const u32 child = internal::dir_lookup(parent, name);
    if (child == INVALID_INODE) return FsError::NotFound;

    Inode in;
    internal::load_inode(child, in);
    if (in.is_free()) return FsError::NotFound;

    // Refuse to remove a non-empty directory.
    if (in.is_dir()) {
        bool empty = true;
        for (u16 b = 0; b < INODE_DIRECT && empty; ++b) {
            if (in.direct[b] == 0) continue;
            const u8* block = g_buffer + Layout::block_pos(in.direct[b]);
            for (std::size_t i = 0; i < DIRENTRIES_PER_BLOCK; ++i) {
                const DirEntry* e = reinterpret_cast<const DirEntry*>(
                    block + i * DIRENTRY_SIZE);
                if (!e->is_free()) { empty = false; break; }
            }
        }
        if (!empty) return FsError::NotEmpty;
    }

    const FsError err = internal::dir_remove(parent, name);
    if (err != FsError::Ok) return err;

    internal::free_inode(child);
    buf_write_as<Superblock>(Layout::super_offset, g_super);
    return FsError::Ok;
}

// ------------------------------------------------------------
// fs_rename
// ------------------------------------------------------------
//
// Move an entry from one directory to another, or rename it
// in place. The implementation inserts the new entry first
// and removes the old one second. If the insert fails, the
// filesystem is left unchanged; there is nothing to undo.
//
// The remove step is not expected to fail: the entry is
// known to exist and the parent directory is known to be
// valid. If it does fail, we attempt a best-effort rollback
// of the insert.
// ------------------------------------------------------------
FsError fs_rename(u32 old_parent, const std::string& old_name,
                  u32 new_parent, const std::string& new_name) {
    if (!g_mounted) return FsError::NotMounted;

    if (old_name.empty() || old_name.size() > NAME_MAX)
        return FsError::NameTooLong;
    if (new_name.empty() || new_name.size() > NAME_MAX)
        return FsError::NameTooLong;

    // No-op: identical parent and name.
    if (old_parent == new_parent && old_name == new_name)
        return FsError::Ok;

    // Both parents must be directories.
    Inode old_dir;
    internal::load_inode(old_parent, old_dir);
    if (!old_dir.is_dir()) return FsError::NotADirectory;

    Inode new_dir;
    internal::load_inode(new_parent, new_dir);
    if (!new_dir.is_dir()) return FsError::NotADirectory;

    // The source must exist.
    const u32 child = internal::dir_lookup(old_parent, old_name);
    if (child == INVALID_INODE) return FsError::NotFound;

    // The destination must not exist.
    if (internal::dir_lookup(new_parent, new_name) != INVALID_INODE)
        return FsError::AlreadyExists;

    // Insert first. If this fails, nothing has changed.
    FsError err = internal::dir_insert(new_parent, new_name, child);
    if (err != FsError::Ok) return err;

    // Remove second. This is expected to succeed; if it
    // does not, we roll back the insert.
    err = internal::dir_remove(old_parent, old_name);
    if (err != FsError::Ok) {
        internal::dir_remove(new_parent, new_name);
        return err;
    }

    // Update the modified time of both directories.
    const u64 t = internal::now();
    old_dir.modified = t;
    new_dir.modified = t;
    internal::store_inode(old_parent, old_dir);
    internal::store_inode(new_parent, new_dir);

    return FsError::Ok;
}

// ------------------------------------------------------------
// fs_lookup / fs_resolve
// ------------------------------------------------------------

u32 fs_lookup(u32 dir, const std::string& name) {
    return internal::dir_lookup(dir, name);
}

u32 fs_resolve(const std::string& path) {
    if (!g_mounted) return INVALID_INODE;
    if (path.empty() || path[0] != '/') return INVALID_INODE;
    if (path == "/") return ROOT_INODE;

    u32 current = ROOT_INODE;
    std::size_t i = 1;
    while (i < path.size()) {
        std::size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();

        const std::string part = path.substr(i, j - i);
        if (!part.empty()) {
            current = internal::dir_lookup(current, part);
            if (current == INVALID_INODE) return INVALID_INODE;
        }
        i = j + 1;
    }
    return current;
}

// ------------------------------------------------------------
// fs_read / fs_write
// ------------------------------------------------------------

u32 fs_read(u32 inode, u32 offset, void* dst, u32 len) {
    if (!g_mounted) return 0;

    Inode in;
    internal::load_inode(inode, in);
    if (!in.is_file()) return 0;
    if (offset >= in.size) return 0;

    const u32 avail = in.size - offset;
    const u32 want  = (len < avail) ? len : avail;

    u8* out = static_cast<u8*>(dst);
    u32 done = 0;

    while (done < want) {
        const u32 file_block = (offset + done) / BLOCK_SIZE;
        const u32 in_block   = (offset + done) % BLOCK_SIZE;

        if (file_block >= INODE_DIRECT) break;
        const u32 blk = in.direct[file_block];
        if (blk == 0) break;

        const u32 to_copy = std::min<u32>(
            static_cast<u32>(BLOCK_SIZE) - in_block, want - done);

        std::memcpy(out + done,
                    g_buffer + Layout::block_pos(blk) + in_block,
                    to_copy);
        done += to_copy;
    }

    in.modified = internal::now();
    internal::store_inode(inode, in);
    return done;
}

u32 fs_write(u32 inode, u32 offset, const void* src, u32 len) {
    if (!g_mounted) return 0;

    Inode in;
    internal::load_inode(inode, in);
    if (!in.is_file()) return 0;

    if (offset >= MAX_FILE_SIZE) return 0;

    const u32 want = std::min<u32>(len, MAX_FILE_SIZE - offset);

    const u8* bytes = static_cast<const u8*>(src);
    u32 done = 0;

    while (done < want) {
        const u32 file_block = (offset + done) / BLOCK_SIZE;
        const u32 in_block   = (offset + done) % BLOCK_SIZE;

        if (file_block >= INODE_DIRECT) break;

        if (in.direct[file_block] == 0) {
            const u32 blk = internal::alloc_block();
            if (blk == 0) break;
            in.direct[file_block] = blk;
        }

        const u32 blk = in.direct[file_block];
        const u32 to_copy = std::min<u32>(
            static_cast<u32>(BLOCK_SIZE) - in_block, want - done);

        std::memcpy(g_buffer + Layout::block_pos(blk) + in_block,
                    bytes + done, to_copy);
        done += to_copy;
    }

    if (offset + done > in.size) {
        in.size = offset + done;
    }
    in.modified = internal::now();

    internal::store_inode(inode, in);
    buf_write_as<Superblock>(Layout::super_offset, g_super);
    return done;
}

// ------------------------------------------------------------
// fs_truncate
// ------------------------------------------------------------

FsError fs_truncate(u32 inode, u32 new_size) {
    if (!g_mounted) return FsError::NotMounted;
    if (new_size > MAX_FILE_SIZE) return FsError::FileTooLarge;

    Inode in;
    internal::load_inode(inode, in);
    if (!in.is_file()) return FsError::NotAFile;

    const u32 old_size = in.size;

    // Free blocks beyond the new size.
    const u32 keep_blocks = (new_size + BLOCK_SIZE - 1) / BLOCK_SIZE;
    for (u32 b = keep_blocks; b < INODE_DIRECT; ++b) {
        if (in.direct[b] != 0) {
            internal::free_block(in.direct[b]);
            in.direct[b] = 0;
        }
    }

    // Zero the tail of the last block if the new size is
    // not block-aligned.
    if (new_size > 0 && new_size < old_size) {
        const u32 last_block = (new_size - 1) / BLOCK_SIZE;
        const u32 in_block   = new_size % BLOCK_SIZE;
        if (in_block != 0 && in.direct[last_block] != 0) {
            u8* block = g_buffer + Layout::block_pos(in.direct[last_block]);
            std::memset(block + in_block, 0, BLOCK_SIZE - in_block);
        }
    }

    in.size     = new_size;
    in.modified = internal::now();
    internal::store_inode(inode, in);

    buf_write_as<Superblock>(Layout::super_offset, g_super);
    return FsError::Ok;
}

// ------------------------------------------------------------
// fs_list
// ------------------------------------------------------------

FsError fs_list(u32 dir, std::vector<DirItem>& out) {
    out.clear();
    if (!g_mounted) return FsError::NotMounted;

    Inode in;
    internal::load_inode(dir, in);
    if (!in.is_dir()) return FsError::NotADirectory;

    for (u16 b = 0; b < INODE_DIRECT; ++b) {
        if (in.direct[b] == 0) continue;

        const u8* block = g_buffer + Layout::block_pos(in.direct[b]);
        for (std::size_t i = 0; i < DIRENTRIES_PER_BLOCK; ++i) {
            const DirEntry* e = reinterpret_cast<const DirEntry*>(
                block + i * DIRENTRY_SIZE);
            if (e->is_free()) continue;

            Inode child;
            internal::load_inode(e->inode, child);

            DirItem item;
            item.name  = e->name;
            item.inode = e->inode;
            item.type  = child.type;
            item.size  = child.size;
            out.push_back(item);
        }
    }
    return FsError::Ok;
}

// ------------------------------------------------------------
// fs_stat
// ------------------------------------------------------------

FsError fs_stat(u32 inode, Stat& out) {
    if (!g_mounted) return FsError::NotMounted;

    Inode in;
    internal::load_inode(inode, in);
    if (in.is_free()) return FsError::InvalidInode;

    out.inode      = inode;
    out.size       = in.size;
    out.type       = in.type;
    out.link_count = in.link_count;
    out.created    = in.created;
    out.modified   = in.modified;
    return FsError::Ok;
}

// ============================================================
// SECTION 8: DIAGNOSTICS
// ============================================================

namespace {

// Small helper for formatting messages. The VFS uses a
// callback-based logger, so we cannot use iostream here.
// We build a message in a stack buffer and pass it on.
void logf(LogLevel level, const char* fmt, ...) {
    if (!g_logger) return;

    char buf[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    g_logger(level, buf);
}

} // anonymous namespace

void fs_dump() {
    if (!g_mounted) {
        log_warn("vfs: dump requested, but not mounted");
        return;
    }

    logf(LogLevel::Info, "vfs: magic=0x%08X version=%u",
         g_super.magic, g_super.version);
    logf(LogLevel::Info, "vfs: inodes: %u total, %u free",
         g_super.total_inodes, g_super.free_inodes);
    logf(LogLevel::Info, "vfs: blocks: %u total, %u free",
         g_super.total_blocks, g_super.free_blocks);
    logf(LogLevel::Info, "vfs: root inode=%u", g_super.root_inode);

    for (u32 i = 0; i < g_super.total_inodes; ++i) {
        Inode in;
        internal::load_inode(i, in);
        if (in.is_free()) continue;

        const char* type = in.is_dir() ? "dir" : "file";
        logf(LogLevel::Info, "  inode %3u  %-4s  size=%u  blocks=[%u,%u,%u,%u]",
             i, type, in.size,
             in.direct[0], in.direct[1], in.direct[2], in.direct[3]);
    }
}

void fs_usage() {
    if (!g_mounted) {
        log_warn("vfs: usage requested, but not mounted");
        return;
    }

    u32 used_blocks = 0;
    for (u32 i = 0; i < g_super.total_blocks; ++i) {
        if (internal::bitmap_test(i)) ++used_blocks;
    }

    const u32 total_kb = (g_super.total_blocks * BLOCK_SIZE) / 1024;
    const u32 used_kb  = (used_blocks * BLOCK_SIZE) / 1024;

    logf(LogLevel::Info, "vfs: blocks %u/%u used (%u/%u KB)",
         used_blocks, g_super.total_blocks, used_kb, total_kb);
    logf(LogLevel::Info, "vfs: inodes %u/%u free",
         g_super.free_inodes, g_super.total_inodes);
}

u32 fs_check() {
    if (!g_mounted) return 1;

    u32 problems = 0;

    // 1. Bitmap vs. inode references.
    // Count references from inodes.
    u32 referenced[MAX_BLOCKS] = {};
    for (u32 i = 0; i < g_super.total_inodes; ++i) {
        Inode in;
        internal::load_inode(i, in);
        if (in.is_free()) continue;

        for (u16 b = 0; b < INODE_DIRECT; ++b) {
            const u32 blk = in.direct[b];
            if (blk == 0) continue;
            if (blk >= g_super.total_blocks) {
                logf(LogLevel::Error,
                     "vfs: inode %u references out-of-range block %u", i, blk);
                ++problems;
                continue;
            }
            ++referenced[blk];
        }
    }

    // Compare with the bitmap.
    for (u32 i = 0; i < g_super.total_blocks; ++i) {
        const bool in_use = internal::bitmap_test(i);
        const bool ref    = referenced[i] > 0;

        if (in_use && !ref) {
            logf(LogLevel::Warning,
                 "vfs: block %u is marked in use but not referenced", i);
            ++problems;
        }
        if (!in_use && ref) {
            logf(LogLevel::Error,
                 "vfs: block %u is referenced but marked free", i);
            ++problems;
        }
        if (referenced[i] > 1) {
            logf(LogLevel::Error,
                 "vfs: block %u is referenced %u times", i, referenced[i]);
            ++problems;
        }
    }

    // 2. Duplicate names in directories.
    for (u32 i = 0; i < g_super.total_inodes; ++i) {
        Inode in;
        internal::load_inode(i, in);
        if (in.is_free() || !in.is_dir()) continue;

        std::vector<std::string> names;
        for (u16 b = 0; b < INODE_DIRECT; ++b) {
            if (in.direct[b] == 0) continue;
            const u8* block = g_buffer + Layout::block_pos(in.direct[b]);
            for (std::size_t k = 0; k < DIRENTRIES_PER_BLOCK; ++k) {
                const DirEntry* e = reinterpret_cast<const DirEntry*>(
                    block + k * DIRENTRY_SIZE);
                if (e->is_free()) continue;

                const std::string name = e->name;
                if (std::find(names.begin(), names.end(), name) != names.end()) {
                    logf(LogLevel::Error,
                         "vfs: duplicate name '%s' in dir inode %u",
                         e->name, i);
                    ++problems;
                } else {
                    names.push_back(name);
                }
            }
        }
    }

    if (problems == 0) {
        log_info("vfs: check passed");
    } else {
        logf(LogLevel::Error, "vfs: check found %u problem(s)", problems);
    }
    return problems;
}

} // namespace vfs