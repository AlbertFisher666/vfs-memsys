// ============================================================
// mfs_main.cpp
// Command-line tool for the in-memory Virtual File System.
//
// The tool operates on a filesystem image: a regular file on
// the host whose contents are exactly the VFS buffer. The
// image is mapped into memory with mmap, handed to the VFS,
// and unmapped when the tool exits.
//
// Commands:
//
//   mfs format <image>                 create a fresh image
//   mfs ls <image> [path]              list directory contents
//   mfs mkdir <image> <path>           create a directory
//   mfs create <image> <path>          create an empty file
//   mfs write <image> <path> <text>    write text to a file
//   mfs cat <image> <path>             print file contents
//   mfs rm <image> <path>              remove a file or empty dir
//   mfs mv <image> <src> <dst>         rename or move
//   mfs stat <image> <path>            print metadata
//   mfs check <image>                  verify consistency
//   mfs dump <image>                   print a full dump
//   mfs usage <image>                  print a usage summary
//
// The tool never modifies the image in place; it maps the
// file, performs the requested operation, and unmaps. Writes
// go through the VFS to the mapped region, which the kernel
// flushes to disk on unmap.
//
// ============================================================

#include "vfs/vfs.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// ============================================================
// Logging
// ============================================================
//
// The tool prints VFS log messages to stderr with a short
// tag. This keeps stdout clean for command output.
// ============================================================

void cli_logger(vfs::LogLevel level, const char* msg) {
    const char* tag = "INFO";
    if (level == vfs::LogLevel::Warning) tag = "WARN";
    if (level == vfs::LogLevel::Error)   tag = "ERR ";

    std::fprintf(stderr, "[mfs %s] %s\n", tag, msg);
}

// ============================================================
// Image mapping
// ============================================================
//
// A mapped image is a file descriptor, a pointer to the
// mapped region, and its size. It is a plain struct with a
// pair of helper functions, not a class.
// ============================================================

struct Image {
    int            fd   = -1;
    unsigned char* data = nullptr;
    std::size_t    size = 0;
};

// Open an existing image for read/write and map it. Fails
// if the file does not exist or is smaller than
// Layout::total_size.
bool image_open(const std::string& path, Image& img) {
    img.fd = ::open(path.c_str(), O_RDWR);
    if (img.fd < 0) {
        std::fprintf(stderr, "mfs: cannot open '%s': %s\n",
                     path.c_str(), std::strerror(errno));
        return false;
    }

    struct stat st{};
    if (::fstat(img.fd, &st) != 0) {
        std::fprintf(stderr, "mfs: fstat failed: %s\n", std::strerror(errno));
        ::close(img.fd);
        img.fd = -1;
        return false;
    }

    if (static_cast<std::size_t>(st.st_size) < vfs::Layout::total_size) {
        std::fprintf(stderr,
                     "mfs: image is too small (%lld bytes, need %zu)\n",
                     static_cast<long long>(st.st_size),
                     vfs::Layout::total_size);
        ::close(img.fd);
        img.fd = -1;
        return false;
    }

    void* p = ::mmap(nullptr, vfs::Layout::total_size,
                     PROT_READ | PROT_WRITE, MAP_SHARED, img.fd, 0);
    if (p == MAP_FAILED) {
        std::fprintf(stderr, "mfs: mmap failed: %s\n", std::strerror(errno));
        ::close(img.fd);
        img.fd = -1;
        return false;
    }

    img.data = static_cast<unsigned char*>(p);
    img.size = vfs::Layout::total_size;

    // Hand the buffer to the VFS. The VFS does not own it;
    // we unmap it ourselves when the command finishes.
    vfs::fs_set_logger(cli_logger);
    vfs::FsError err = vfs::fs_mount(img.data, img.size, nullptr);
    if (err != vfs::FsError::Ok) {
        std::fprintf(stderr, "mfs: fs_format on existing image: %s\n",
                     vfs::fs_error_string(err));
        ::munmap(img.data, img.size);
        ::close(img.fd);
        img.fd = -1;
        img.data = nullptr;
        return false;
    }

    // Re-install the logger: fs_format cleared it.
    vfs::fs_set_logger(cli_logger);
    return true;
}

// Unmap and close. Called at the end of every command.
void image_close(Image& img) {
    if (img.data) {
        vfs::fs_unmount();
        ::munmap(img.data, img.size);
        img.data = nullptr;
    }
    if (img.fd >= 0) {
        ::close(img.fd);
        img.fd = -1;
    }
}

// ============================================================
// Path helpers
// ============================================================
//
// A path is a string like "/etc/passwd". The VFS already has
// fs_resolve, but for create/mkdir/unlink we need to split
// the last component from the parent directory.
// ============================================================

struct SplitPath {
    std::string parent;   // e.g. "/etc"
    std::string name;     // e.g. "passwd"
    bool ok = false;
};

SplitPath split_path(const std::string& path) {
    SplitPath out;

    if (path.empty() || path[0] != '/') return out;
    if (path == "/") return out;   // no name component

    // Find the last '/'.
    const std::size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return out;

    out.parent = (slash == 0) ? "/" : path.substr(0, slash);
    out.name   = path.substr(slash + 1);

    if (out.name.empty()) return out;

    out.ok = true;
    return out;
}

// Resolve the parent directory of a path. Returns
// INVALID_INODE if the parent does not exist.
vfs::u32 resolve_parent(const std::string& parent_path) {
    if (parent_path == "/") return vfs::ROOT_INODE;
    return vfs::fs_resolve(parent_path);
}

// ============================================================
// Commands
// ============================================================

int cmd_format(const std::string& path) {
    // Create the file if it does not exist, resize it to
    // Layout::total_size, and format it.
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        std::fprintf(stderr, "mfs: cannot create '%s': %s\n",
                     path.c_str(), std::strerror(errno));
        return 1;
    }

    if (::ftruncate(fd, static_cast<off_t>(vfs::Layout::total_size)) != 0) {
        std::fprintf(stderr, "mfs: ftruncate failed: %s\n",
                     std::strerror(errno));
        ::close(fd);
        return 1;
    }

    void* p = ::mmap(nullptr, vfs::Layout::total_size,
                     PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        std::fprintf(stderr, "mfs: mmap failed: %s\n", std::strerror(errno));
        ::close(fd);
        return 1;
    }

    auto* buf = static_cast<unsigned char*>(p);

    vfs::fs_set_logger(cli_logger);
    vfs::FsError err = vfs::fs_format(buf, vfs::Layout::total_size, nullptr);
    if (err != vfs::FsError::Ok) {
        std::fprintf(stderr, "mfs: fs_format failed: %s\n",
                     vfs::fs_error_string(err));
        ::munmap(p, vfs::Layout::total_size);
        ::close(fd);
        return 1;
    }

    vfs::fs_unmount();
    ::munmap(p, vfs::Layout::total_size);
    ::close(fd);

    std::printf("Formatted '%s' (%zu bytes)\n",
                path.c_str(), vfs::Layout::total_size);
    return 0;
}

int cmd_ls(const std::string& image, const std::string& path) {
    Image img;
    if (!image_open(image, img)) return 1;

    const vfs::u32 dir = (path == "/" || path.empty())
                             ? vfs::ROOT_INODE
                             : vfs::fs_resolve(path);
    if (dir == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: no such directory: %s\n", path.c_str());
        image_close(img);
        return 1;
    }

    std::vector<vfs::DirItem> items;
    vfs::FsError err = vfs::fs_list(dir, items);
    if (err != vfs::FsError::Ok) {
        std::fprintf(stderr, "mfs: ls: %s\n", vfs::fs_error_string(err));
        image_close(img);
        return 1;
    }

    for (const auto& item : items) {
        const char* type = (item.type == vfs::InodeType::Dir) ? "d" : "-";
        std::printf("%s  %6u  %s\n", type, item.size, item.name.c_str());
    }

    image_close(img);
    return 0;
}

int cmd_mkdir(const std::string& image, const std::string& path) {
    Image img;
    if (!image_open(image, img)) return 1;

    SplitPath sp = split_path(path);
    if (!sp.ok) {
        std::fprintf(stderr, "mfs: invalid path: %s\n", path.c_str());
        image_close(img);
        return 1;
    }

    const vfs::u32 parent = resolve_parent(sp.parent);
    if (parent == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: no such directory: %s\n",
                     sp.parent.c_str());
        image_close(img);
        return 1;
    }

    const vfs::u32 ino = vfs::fs_mkdir(parent, sp.name);
    if (ino == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: mkdir failed: %s\n", path.c_str());
        image_close(img);
        return 1;
    }

    image_close(img);
    return 0;
}

int cmd_create(const std::string& image, const std::string& path) {
    Image img;
    if (!image_open(image, img)) return 1;

    SplitPath sp = split_path(path);
    if (!sp.ok) {
        std::fprintf(stderr, "mfs: invalid path: %s\n", path.c_str());
        image_close(img);
        return 1;
    }

    const vfs::u32 parent = resolve_parent(sp.parent);
    if (parent == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: no such directory: %s\n",
                     sp.parent.c_str());
        image_close(img);
        return 1;
    }

    const vfs::u32 ino = vfs::fs_create(parent, sp.name);
    if (ino == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: create failed: %s\n", path.c_str());
        image_close(img);
        return 1;
    }

    image_close(img);
    return 0;
}

int cmd_write(const std::string& image, const std::string& path,
              const std::string& text) {
    Image img;
    if (!image_open(image, img)) return 1;

    const vfs::u32 ino = vfs::fs_resolve(path);
    if (ino == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: no such file: %s\n", path.c_str());
        image_close(img);
        return 1;
    }

    const vfs::u32 wrote = vfs::fs_write(ino, 0, text.data(),
                                         static_cast<vfs::u32>(text.size()));
    if (wrote != text.size()) {
        std::fprintf(stderr, "mfs: write failed (wrote %u of %zu)\n",
                     wrote, text.size());
        image_close(img);
        return 1;
    }

    image_close(img);
    return 0;
}

int cmd_cat(const std::string& image, const std::string& path) {
    Image img;
    if (!image_open(image, img)) return 1;

    const vfs::u32 ino = vfs::fs_resolve(path);
    if (ino == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: no such file: %s\n", path.c_str());
        image_close(img);
        return 1;
    }

    vfs::Stat st;
    if (vfs::fs_stat(ino, st) != vfs::FsError::Ok) {
        image_close(img);
        return 1;
    }

    std::vector<char> buf(st.size, '\0');
    if (st.size > 0) {
        vfs::fs_read(ino, 0, buf.data(), st.size);
    }

    std::fwrite(buf.data(), 1, buf.size(), stdout);
    image_close(img);
    return 0;
}

int cmd_rm(const std::string& image, const std::string& path) {
    Image img;
    if (!image_open(image, img)) return 1;

    SplitPath sp = split_path(path);
    if (!sp.ok) {
        std::fprintf(stderr, "mfs: invalid path: %s\n", path.c_str());
        image_close(img);
        return 1;
    }

    const vfs::u32 parent = resolve_parent(sp.parent);
    if (parent == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: no such directory: %s\n",
                     sp.parent.c_str());
        image_close(img);
        return 1;
    }

    vfs::FsError err = vfs::fs_unlink(parent, sp.name);
    if (err != vfs::FsError::Ok) {
        std::fprintf(stderr, "mfs: rm: %s\n", vfs::fs_error_string(err));
        image_close(img);
        return 1;
    }

    image_close(img);
    return 0;
}

int cmd_mv(const std::string& image, const std::string& src,
           const std::string& dst) {
    Image img;
    if (!image_open(image, img)) return 1;

    SplitPath sp_src = split_path(src);
    SplitPath sp_dst = split_path(dst);
    if (!sp_src.ok || !sp_dst.ok) {
        std::fprintf(stderr, "mfs: invalid path\n");
        image_close(img);
        return 1;
    }

    const vfs::u32 parent_src = resolve_parent(sp_src.parent);
    const vfs::u32 parent_dst = resolve_parent(sp_dst.parent);
    if (parent_src == vfs::INVALID_INODE ||
        parent_dst == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: no such directory\n");
        image_close(img);
        return 1;
    }

    vfs::FsError err = vfs::fs_rename(parent_src, sp_src.name,
                                      parent_dst, sp_dst.name);
    if (err != vfs::FsError::Ok) {
        std::fprintf(stderr, "mfs: mv: %s\n", vfs::fs_error_string(err));
        image_close(img);
        return 1;
    }

    image_close(img);
    return 0;
}

int cmd_stat(const std::string& image, const std::string& path) {
    Image img;
    if (!image_open(image, img)) return 1;

    const vfs::u32 ino = vfs::fs_resolve(path);
    if (ino == vfs::INVALID_INODE) {
        std::fprintf(stderr, "mfs: no such file: %s\n", path.c_str());
        image_close(img);
        return 1;
    }

    vfs::Stat st;
    if (vfs::fs_stat(ino, st) != vfs::FsError::Ok) {
        image_close(img);
        return 1;
    }

    std::printf("Path:       %s\n", path.c_str());
    std::printf("Inode:      %u\n", st.inode);
    std::printf("Type:       %s\n",
                st.type == vfs::InodeType::Dir ? "directory" : "file");
    std::printf("Size:       %u bytes\n", st.size);
    std::printf("Links:      %u\n", st.link_count);
    std::printf("Created:    %llu\n",
                static_cast<unsigned long long>(st.created));
    std::printf("Modified:   %llu\n",
                static_cast<unsigned long long>(st.modified));

    image_close(img);
    return 0;
}

int cmd_check(const std::string& image) {
    Image img;
    if (!image_open(image, img)) return 1;

    const vfs::u32 problems = vfs::fs_check();
    image_close(img);

    if (problems == 0) {
        std::printf("No problems found.\n");
        return 0;
    }
    std::printf("%u problem(s) found.\n", problems);
    return 1;
}

int cmd_dump(const std::string& image) {
    Image img;
    if (!image_open(image, img)) return 1;

    vfs::fs_dump();
    image_close(img);
    return 0;
}

int cmd_usage(const std::string& image) {
    Image img;
    if (!image_open(image, img)) return 1;

    vfs::fs_usage();
    image_close(img);
    return 0;
}

// ============================================================
// Usage
// ============================================================

void print_usage() {
    std::fprintf(stderr,
        "Usage:\n"
        "  mfs format <image>\n"
        "  mfs ls     <image> [path]\n"
        "  mfs mkdir  <image> <path>\n"
        "  mfs create <image> <path>\n"
        "  mfs write  <image> <path> <text>\n"
        "  mfs cat    <image> <path>\n"
        "  mfs rm     <image> <path>\n"
        "  mfs mv     <image> <src> <dst>\n"
        "  mfs stat   <image> <path>\n"
        "  mfs check  <image>\n"
        "  mfs dump   <image>\n"
        "  mfs usage  <image>\n");
}

} // anonymous namespace

// ============================================================
// Entry point
// ============================================================

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    const std::string cmd = argv[1];

    // ---- format ----
    if (cmd == "format") {
        if (argc < 3) { print_usage(); return 1; }
        return cmd_format(argv[2]);
    }

    // Every other command needs at least an image path.
    if (argc < 3) { print_usage(); return 1; }
    const std::string image = argv[2];

    // ---- ls ----
    if (cmd == "ls") {
        const std::string path = (argc >= 4) ? argv[3] : "/";
        return cmd_ls(image, path);
    }

    // ---- mkdir ----
    if (cmd == "mkdir") {
        if (argc < 4) { print_usage(); return 1; }
        return cmd_mkdir(image, argv[3]);
    }

    // ---- create ----
    if (cmd == "create") {
        if (argc < 4) { print_usage(); return 1; }
        return cmd_create(image, argv[3]);
    }

    // ---- write ----
    if (cmd == "write") {
        if (argc < 5) { print_usage(); return 1; }
        std::string text;
        for (int i = 4; i < argc; ++i) {
            if (i > 4) text += ' ';
            text += argv[i];
        }
        return cmd_write(image, argv[3], text);
    }

    // ---- cat ----
    if (cmd == "cat") {
        if (argc < 4) { print_usage(); return 1; }
        return cmd_cat(image, argv[3]);
    }

    // ---- rm ----
    if (cmd == "rm") {
        if (argc < 4) { print_usage(); return 1; }
        return cmd_rm(image, argv[3]);
    }

    // ---- mv ----
    if (cmd == "mv") {
        if (argc < 5) { print_usage(); return 1; }
        return cmd_mv(image, argv[3], argv[4]);
    }

    // ---- stat ----
    if (cmd == "stat") {
        if (argc < 4) { print_usage(); return 1; }
        return cmd_stat(image, argv[3]);
    }

    // ---- check / dump / usage ----
    if (cmd == "check") return cmd_check(image);
    if (cmd == "dump")  return cmd_dump(image);
    if (cmd == "usage") return cmd_usage(image);

    std::fprintf(stderr, "mfs: unknown command: %s\n", cmd.c_str());
    print_usage();
    return 1;
}