// ============================================================
// vfs_test.cpp
// Self-test for the in-memory Virtual File System.
//
// This is a standalone program, not part of the library. It
// exercises the public API and prints a pass/fail summary.
//
// The test does not use any framework: assertions are plain
// checks that increment a failure counter. This keeps the
// file self-contained and easy to read.
//
// Build:
//   cmake -B build -DVFS_BUILD_TESTS=ON
//   cmake --build build
//   ./build/vfs_test
//
// ============================================================

#include "vfs/vfs.hpp"
#include "vfs/vfs_memsys.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

// ------------------------------------------------------------
// Minimal test harness
// ------------------------------------------------------------

int g_failures = 0;
int g_checks   = 0;

void check(bool cond, const char* what) {
    ++g_checks;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

void check_eq_u32(vfs::u32 got, vfs::u32 want, const char* what) {
    ++g_checks;
    if (got != want) {
        std::fprintf(stderr, "FAIL: %s (got %u, want %u)\n",
                     what, got, want);
        ++g_failures;
    }
}

// ------------------------------------------------------------
// Logger: prints to stderr with a short tag.
// ------------------------------------------------------------

void test_logger(vfs::LogLevel level, const char* msg) {
    const char* tag = "INFO";
    if (level == vfs::LogLevel::Warning) tag = "WARN";
    if (level == vfs::LogLevel::Error)   tag = "ERR ";

    std::fprintf(stderr, "[vfs %s] %s\n", tag, msg);
}

// ------------------------------------------------------------
// Individual test cases
// ------------------------------------------------------------

void test_format() {
    std::printf("-- test_format\n");

    constexpr std::size_t size = vfs::Layout::total_size;
    auto* buffer = static_cast<unsigned char*>(std::malloc(size));
    check(buffer != nullptr, "malloc");
    if (!buffer) return;

    vfs::FsError err = vfs::fs_format(buffer, size, test_logger);
    check(err == vfs::FsError::Ok, "fs_format");
    check(vfs::fs_mounted(), "fs_mounted");

    const auto& sb = vfs::fs_superblock();
    check_eq_u32(sb.magic, vfs::VFS_MAGIC, "superblock magic");
    check_eq_u32(sb.version, vfs::VFS_VERSION, "superblock version");
    check_eq_u32(sb.root_inode, vfs::ROOT_INODE, "root inode");

    vfs::fs_unmount();
    std::free(buffer);
}

void test_create_and_unlink() {
    std::printf("-- test_create_and_unlink\n");

    constexpr std::size_t size = vfs::Layout::total_size;
    auto* buffer = static_cast<unsigned char*>(std::malloc(size));
    vfs::fs_format(buffer, size, test_logger);

    // Root is empty.
    std::vector<vfs::DirItem> items;
    vfs::fs_list(vfs::ROOT_INODE, items);
    check(items.empty(), "root empty after format");

    // Create a file.
    const vfs::u32 file = vfs::fs_create(vfs::ROOT_INODE, "hello.txt");
    check(file != vfs::INVALID_INODE, "create hello.txt");

    // Duplicate name fails.
    check_eq_u32(vfs::fs_create(vfs::ROOT_INODE, "hello.txt"),
                 vfs::INVALID_INODE, "duplicate create fails");

    // Root now has one entry.
    items.clear();
    vfs::fs_list(vfs::ROOT_INODE, items);
    check_eq_u32(items.size(), 1, "root has one entry");

    // Unlink.
    vfs::FsError err = vfs::fs_unlink(vfs::ROOT_INODE, "hello.txt");
    check(err == vfs::FsError::Ok, "unlink");

    check_eq_u32(vfs::fs_lookup(vfs::ROOT_INODE, "hello.txt"),
                 vfs::INVALID_INODE, "lookup after unlink");

    vfs::fs_unmount();
    std::free(buffer);
}

void test_read_write() {
    std::printf("-- test_read_write\n");

    constexpr std::size_t size = vfs::Layout::total_size;
    auto* buffer = static_cast<unsigned char*>(std::malloc(size));
    vfs::fs_format(buffer, size, test_logger);

    const vfs::u32 file = vfs::fs_create(vfs::ROOT_INODE, "data.bin");
    check(file != vfs::INVALID_INODE, "create data.bin");

    const char* text = "hello, world";
    const vfs::u32 text_len = static_cast<vfs::u32>(std::strlen(text));

    const vfs::u32 wrote = vfs::fs_write(file, 0, text, text_len);
    check_eq_u32(wrote, text_len, "write full length");

    char readback[32] = {};
    const vfs::u32 got = vfs::fs_read(file, 0, readback, sizeof(readback));
    check_eq_u32(got, text_len, "read length");
    check(std::strcmp(readback, text) == 0, "read contents");

    // Stat.
    vfs::Stat st;
    vfs::fs_stat(file, st);
    check_eq_u32(st.size, text_len, "stat size");

    // Truncate to smaller.
    vfs::fs_truncate(file, 5);
    vfs::fs_stat(file, st);
    check_eq_u32(st.size, 5, "size after truncate");

    char partial[8] = {};
    vfs::fs_read(file, 0, partial, sizeof(partial));
    check(std::strncmp(partial, "hello", 5) == 0, "partial read");

    vfs::fs_unmount();
    std::free(buffer);
}

void test_directories() {
    std::printf("-- test_directories\n");

    constexpr std::size_t size = vfs::Layout::total_size;
    auto* buffer = static_cast<unsigned char*>(std::malloc(size));
    vfs::fs_format(buffer, size, test_logger);

    const vfs::u32 dir  = vfs::fs_mkdir(vfs::ROOT_INODE, "docs");
    check(dir != vfs::INVALID_INODE, "mkdir docs");

    const vfs::u32 inner = vfs::fs_create(dir, "notes.txt");
    check(inner != vfs::INVALID_INODE, "create docs/notes.txt");

    // Path resolution.
    check_eq_u32(vfs::fs_resolve("/docs"), dir, "resolve /docs");
    check_eq_u32(vfs::fs_resolve("/docs/notes.txt"), inner, "resolve nested");
    check_eq_u32(vfs::fs_resolve("/missing"), vfs::INVALID_INODE,
                 "resolve missing");

    // Cannot unlink non-empty directory.
    vfs::FsError err = vfs::fs_unlink(vfs::ROOT_INODE, "docs");
    check(err == vfs::FsError::NotEmpty, "unlink non-empty dir fails");

    // Clean up.
    vfs::fs_unlink(dir, "notes.txt");
    err = vfs::fs_unlink(vfs::ROOT_INODE, "docs");
    check(err == vfs::FsError::Ok, "unlink empty dir");

    vfs::fs_unmount();
    std::free(buffer);
}

void test_full_file() {
    std::printf("-- test_full_file\n");

    constexpr std::size_t size = vfs::Layout::total_size;
    auto* buffer = static_cast<unsigned char*>(std::malloc(size));
    vfs::fs_format(buffer, size, test_logger);

    const vfs::u32 file = vfs::fs_create(vfs::ROOT_INODE, "big.bin");
    check(file != vfs::INVALID_INODE, "create big.bin");

    // 4 KB of patterned data. Each byte depends on its
    // offset, so any permutation or loss will be visible.
    std::vector<vfs::u8> data(vfs::MAX_FILE_SIZE);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<vfs::u8>((i * 31 + 7) & 0xFF);
    }

    const vfs::u32 wrote = vfs::fs_write(file, 0, data.data(),
                                         static_cast<vfs::u32>(data.size()));
    check_eq_u32(wrote, vfs::MAX_FILE_SIZE, "write 4 KB");

    // Read it all back.
    std::vector<vfs::u8> readback(vfs::MAX_FILE_SIZE, 0);
    const vfs::u32 got = vfs::fs_read(file, 0, readback.data(),
                                      static_cast<vfs::u32>(readback.size()));
    check_eq_u32(got, vfs::MAX_FILE_SIZE, "read 4 KB");

    bool match = true;
    std::size_t first_mismatch = 0;
    for (std::size_t i = 0; i < data.size(); ++i) {
        if (data[i] != readback[i]) {
            match = false;
            first_mismatch = i;
            break;
        }
    }
    if (!match) {
        std::fprintf(stderr,
                     "  first mismatch at offset %zu: got 0x%02X, want 0x%02X\n",
                     first_mismatch,
                     static_cast<unsigned>(readback[first_mismatch]),
                     static_cast<unsigned>(data[first_mismatch]));
    }
    check(match, "4 KB contents match");

    // The filesystem must still be consistent.
    check_eq_u32(vfs::fs_check(), 0, "fs_check after 4 KB file");

    // Stat should report the exact size.
    vfs::Stat st;
    vfs::fs_stat(file, st);
    check_eq_u32(st.size, vfs::MAX_FILE_SIZE, "stat size 4 KB");

    vfs::fs_unmount();
    std::free(buffer);
}

// ------------------------------------------------------------
// Integration with MemorySystem: basic smoke test.
// Verifies that fs_format_with works, that a file can be
// created and read back, and that VFS log messages arrive
// in the MemorySystem's ring buffer.
// ------------------------------------------------------------
void test_memsys_integration() {
    std::printf("-- test_memsys_integration\n");

    // 2 MB of arena: the VFS buffer (~530 KB) fits with
    // plenty of room for slabs and the object pool.
    memsys::MemorySystem<char, 16, 64> ms(2 * 1024 * 1024);

    const vfs::FsError err = vfs::fs_format_with(ms);
    check(err == vfs::FsError::Ok, "fs_format_with");
    check(vfs::fs_mounted(), "mounted after fs_format_with");

    const vfs::u32 file = vfs::fs_create(vfs::ROOT_INODE, "note.txt");
    check(file != vfs::INVALID_INODE, "create note.txt");

    const char* text = "from MemorySystem";
    const vfs::u32 len = static_cast<vfs::u32>(std::strlen(text));

    const vfs::u32 wrote = vfs::fs_write(file, 0, text, len);
    check_eq_u32(wrote, len, "write full length");

    char buf[32] = {};
    const vfs::u32 got = vfs::fs_read(file, 0, buf, sizeof(buf));
    check_eq_u32(got, len, "read length");
    check(std::strcmp(buf, text) == 0, "read contents");

    // The VFS should have pushed log messages into the
    // MemorySystem's ring buffer.
    check(ms.logBuffer().totalPushed() > 0,
          "MemorySystem received VFS log messages");

    // Filesystem integrity must still hold.
    check_eq_u32(vfs::fs_check(), 0, "fs_check clean");

    vfs::fs_unmount();

    // The MemorySystem is unaffected by the unmount and
    // can still be used for other allocations.
    auto* extra = ms.allocateBytes(1024);
    check(extra != nullptr, "MemorySystem usable after unmount");
}

void test_integrity() {
    std::printf("-- test_integrity\n");

    constexpr std::size_t size = vfs::Layout::total_size;
    auto* buffer = static_cast<unsigned char*>(std::malloc(size));
    vfs::fs_format(buffer, size, test_logger);

    // Create a small tree.
    vfs::fs_create(vfs::ROOT_INODE, "a.txt");
    const vfs::u32 d = vfs::fs_mkdir(vfs::ROOT_INODE, "dir");
    vfs::fs_create(d, "b.txt");
    vfs::fs_create(d, "c.txt");

    // Checksum: no problems expected.
    check_eq_u32(vfs::fs_check(), 0, "fs_check clean");

    vfs::fs_unmount();
    std::free(buffer);
}

// ------------------------------------------------------------
// Rename and move.
// ------------------------------------------------------------
void test_rename() {
    std::printf("-- test_rename\n");

    constexpr std::size_t size = vfs::Layout::total_size;
    auto* buffer = static_cast<unsigned char*>(std::malloc(size));
    vfs::fs_format(buffer, size, test_logger);

    // --- Rename in place ---

    const vfs::u32 f = vfs::fs_create(vfs::ROOT_INODE, "old.txt");
    check(f != vfs::INVALID_INODE, "create old.txt");

    vfs::FsError err =
        vfs::fs_rename(vfs::ROOT_INODE, "old.txt",
                       vfs::ROOT_INODE, "new.txt");
    check(err == vfs::FsError::Ok, "rename old.txt -> new.txt");

    check_eq_u32(vfs::fs_lookup(vfs::ROOT_INODE, "old.txt"),
                 vfs::INVALID_INODE, "old name gone");
    check_eq_u32(vfs::fs_lookup(vfs::ROOT_INODE, "new.txt"),
                 f, "new name resolves to same inode");

    // --- Rename to existing name fails ---

    const vfs::u32 other = vfs::fs_create(vfs::ROOT_INODE, "other.txt");
    check(other != vfs::INVALID_INODE, "create other.txt");

    err = vfs::fs_rename(vfs::ROOT_INODE, "new.txt",
                         vfs::ROOT_INODE, "other.txt");
    check(err == vfs::FsError::AlreadyExists, "rename to existing fails");

    // Both entries must still exist.
    check_eq_u32(vfs::fs_lookup(vfs::ROOT_INODE, "new.txt"),
                 f, "new.txt still exists");
    check_eq_u32(vfs::fs_lookup(vfs::ROOT_INODE, "other.txt"),
                 other, "other.txt still exists");

    // --- Rename nonexistent fails ---

    err = vfs::fs_rename(vfs::ROOT_INODE, "missing.txt",
                         vfs::ROOT_INODE, "x.txt");
    check(err == vfs::FsError::NotFound, "rename missing fails");

    // --- Move across directories ---

    const vfs::u32 dir_a = vfs::fs_mkdir(vfs::ROOT_INODE, "a");
    const vfs::u32 dir_b = vfs::fs_mkdir(vfs::ROOT_INODE, "b");
    check(dir_a != vfs::INVALID_INODE, "mkdir a");
    check(dir_b != vfs::INVALID_INODE, "mkdir b");

    const vfs::u32 inside = vfs::fs_create(dir_a, "inside.txt");
    check(inside != vfs::INVALID_INODE, "create a/inside.txt");

    err = vfs::fs_rename(dir_a, "inside.txt", dir_b, "moved.txt");
    check(err == vfs::FsError::Ok, "move a/inside.txt -> b/moved.txt");

    check_eq_u32(vfs::fs_lookup(dir_a, "inside.txt"),
                 vfs::INVALID_INODE, "source removed");
    check_eq_u32(vfs::fs_lookup(dir_b, "moved.txt"),
                 inside, "destination resolves");

    // --- No-op rename ---

    err = vfs::fs_rename(vfs::ROOT_INODE, "new.txt",
                         vfs::ROOT_INODE, "new.txt");
    check(err == vfs::FsError::Ok, "no-op rename returns Ok");
    check_eq_u32(vfs::fs_lookup(vfs::ROOT_INODE, "new.txt"),
                 f, "no-op rename leaves entry in place");

    // --- Rename a directory ---

    err = vfs::fs_rename(vfs::ROOT_INODE, "a",
                         vfs::ROOT_INODE, "renamed_a");
    check(err == vfs::FsError::Ok, "rename directory");
    check_eq_u32(vfs::fs_lookup(vfs::ROOT_INODE, "renamed_a"),
                 dir_a, "renamed directory resolves");

    // --- fs_check must still be clean ---

    check_eq_u32(vfs::fs_check(), 0, "fs_check after renames");

    vfs::fs_unmount();
    std::free(buffer);
}

void test_memsys_integrity() {
    std::printf("-- test_memsys_integrity\n");

    memsys::MemorySystem<char, 32, 128> ms(4 * 1024 * 1024);

    vfs::fs_format_with(ms);

    // Create a substantial tree.
    for (int i = 0; i < 20; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "file_%02d.txt", i);
        const vfs::u32 f = vfs::fs_create(vfs::ROOT_INODE, name);

        char data[100];
        std::snprintf(data, sizeof(data), "content of file %d", i);
        vfs::fs_write(f, 0, data, static_cast<vfs::u32>(std::strlen(data)));
    }

    const vfs::u32 dir = vfs::fs_mkdir(vfs::ROOT_INODE, "sub");
    for (int i = 0; i < 10; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "inner_%02d", i);
        vfs::fs_create(dir, name);
    }

    check_eq_u32(vfs::fs_check(), 0, "fs_check after mixed workload");

    vfs::fs_unmount();
}

void test_memsys_oom() {
    std::printf("-- test_memsys_oom\n");

    // Tiny arena: too small to hold the VFS buffer (~530 KB).
    memsys::MemorySystem<char, 4, 16> ms(128 * 1024);   // 128 KB

    const vfs::FsError err = vfs::fs_format_with(ms);
    check(err == vfs::FsError::NoBuffer, "fs_format_with fails on OOM");
    check(!vfs::fs_mounted(), "not mounted after OOM");
}

} // anonymous namespace

int main() {
    std::printf("=== vfs self-test ===\n");

    test_format();
    test_create_and_unlink();
    test_read_write();
    test_directories();
    test_full_file();
    test_memsys_integration();
    test_memsys_integrity();
    test_rename();
    test_memsys_oom();
    test_integrity();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);

    if (g_failures == 0) {
        std::printf("all tests passed\n");
        return 0;
    }
    std::printf("TEST FAILURE\n");
    return 1;
}