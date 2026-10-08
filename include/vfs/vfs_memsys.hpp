// ============================================================
// vfs_memsys.hpp
// Integration between the VFS and the MemorySystem.
//
// The VFS is independent of any particular allocator: it
// works on a raw buffer. This header provides a thin adapter
// that makes the MemorySystem the source of that buffer and
// the sink for the VFS log messages.
//
// Only this header includes MemorySystem.cpp. Projects that
// do not need the integration never pay for it.
//
// The MemorySystem must outlive the filesystem. If it is
// destroyed first, the logger callback would dangle.
//
// ============================================================

#pragma once

#include "vfs/vfs.hpp"
#include "MemorySystem.cpp"

#include <cstddef>
#include <utility>

namespace vfs {

// Format a new filesystem using memory from the given
// MemorySystem. The buffer is taken from the allocator and
// stays alive until fs_unmount is called. All VFS log
// messages are forwarded to the MemorySystem's log buffer.
//
// Returns FsError::NoBuffer if the allocator cannot provide
// a contiguous region of Layout::total_size bytes.
template <typename ObjectT, std::size_t ObjectN, std::size_t LogN>
FsError fs_format_with(memsys::MemorySystem<ObjectT, ObjectN, LogN>& ms) {
    // Ask the allocator for one contiguous region. The
    // VFS manages it internally from this point on; the
    // allocator only sees one allocateBytes call.
    void* raw = ms.allocateBytes(Layout::total_size);
    if (raw == nullptr) {
        return FsError::NoBuffer;
    }

    auto* buffer = static_cast<unsigned char*>(raw);

    // Build a logger that forwards to the MemorySystem.
    // The lambda captures ms by reference; it stays valid
    // as long as the caller keeps the MemorySystem alive.
    LogFn logger = [&ms](LogLevel level, const char* msg) {
        switch (level) {
            case LogLevel::Info:    ms.logInfo(msg);    break;
            case LogLevel::Warning: ms.logWarning(msg); break;
            case LogLevel::Error:   ms.logError(msg);   break;
        }
    };

    fs_set_logger(std::move(logger));
    return fs_format(buffer, Layout::total_size, nullptr);
}

} // namespace vfs