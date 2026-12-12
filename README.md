# vfs-memsys - VFS + MemorySystem

An in-memory virtual file system with a command-line tool.

## Components

- `vfs` - in-memory filesystem library
- `MemorySystem` - arena, free list, slab allocator, object pool, ring buffer
- `mfs` - CLI tool for creating and manipulating filesystem images

## Building

    mkdir build && cd build
    cmake ..
    cmake --build .

## Testing

    ./vfs_test

## Using mfs

    ./mfs format disk.img
    ./mfs mkdir disk.img /etc
    ./mfs create disk.img /etc/hosts
    ./mfs write disk.img /etc/hosts "127.0.0.1 localhost"
    ./mfs cat disk.img /etc/hosts
    ./mfs ls disk.img /etc
    ./mfs check disk.img

## Architecture

- Inode-based layout (like ext2)
- 512-byte blocks, 256 inodes, 1024 data blocks
- 8 direct pointers per inode -> 4 KB per file
- Bitmap for block allocation
- `fs_check` for consistency verification

## Limitations

- Single indirect block not implemented (4 KB max file)
- No hard links
- No symlinks
- No permissions

## Layout

    include/vfs/                public headers
    src/                        library and test sources
    tools/                      command-line tool
    build/                      build output (not in git)
    CMakeLists.txt              build configuration
    README.md                   this document
    LICENSE                     GPLv3 license text
    .github/workflows/ci.yml    build + test on push (CI)

## Dependencies

The VFS integration layer (`vfs_memsys.hpp`) includes
`MemorySystem.cpp` from the sibling project `memory-system`.

Both projects must live in the same parent directory:

    parent/
    |- memory-system/MemorySystem.cpp
    |- vfs-memsys/
    |- CMakeLists.txt

When cloning, clone both repositories:

    git clone <url>/memory-system
    git clone <url>/vfs-memsys

If you only need the VFS library (without MemorySystem
integration), you can skip memory-system: `vfs.hpp` has no
external dependencies.

## Version

v1.0.1 - after cosmetic refactor (CI, README layout). Logic unchanged from v1.0.

## License

This project is licensed under the **GNU General Public License v3.0 (GPLv3)**.

**Note on prior versions:** Versions of this project released prior to this change were licensed under the MIT License. The rights granted for those prior versions under the MIT License remain in effect and cannot be revoked. Only new versions released under GPLv3 are subject to GPLv3 terms.
