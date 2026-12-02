// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <optional>
#include "common/common_funcs.h"
#include "common/common_types.h"
#include "common/virtual_buffer.h"

namespace Common {

/**
 * A description of a HostMemory backing store, used to share that store with another process.
 *
 * The native handle is the one the exporting HostMemory currently holds: it is borrowed, no
 * dup() and no DuplicateHandle() are performed by ExportBacking(). Transferring it to another
 * process -- duplicating it into that process' handle table and sending it over the IPC channel
 * -- is the responsibility of the channel layer (src/gfx_ipc), which owns the lifetime of the
 * duplicate. Duplicating here would leak one handle per export and make ownership ambiguous.
 */
struct BackingDescriptor {
    /// Windows: the file mapping HANDLE, cast to void*. POSIX/Android: a memfd fd, value-cast
    /// to void* (see ImportBacking()). Null when the exporting object has no shareable store,
    /// e.g. because it fell back to `fallback_buffer`.
    void* native_handle{};
    /// Size of the backing store in bytes, as held by the exporting arena. This is the page
    /// aligned mapping size, so it can be slightly larger than the size the constructor was
    /// given.
    size_t size{};
};

enum class MemoryPermission : u32 {
    Read = 1 << 0,
    Write = 1 << 1,
    ReadWrite = Read | Write,
    Execute = 1 << 2,
};
DECLARE_ENUM_FLAG_OPERATORS(MemoryPermission)

/**
 * A low level linear memory buffer, which supports multiple mappings
 * Its purpose is to rebuild a given sparse memory layout, including mirrors.
 */
class HostMemory {
public:
    explicit HostMemory(size_t backing_size_, size_t virtual_size_);
    ~HostMemory();

    /**
     * Copy constructors. They shall return a copy of the buffer without the mappings.
     * TODO: Implement them with COW if needed.
     */
    HostMemory(const HostMemory& other) = delete;
    HostMemory& operator=(const HostMemory& other) = delete;

    /**
     * Move constructors. They will move the buffer and the mappings to the new object.
     */
    HostMemory(HostMemory&& other) noexcept;
    HostMemory& operator=(HostMemory&& other) noexcept;

    /**
     * Describes the backing store of this object so another process can map the very same pages.
     * Returns an empty descriptor when this object has no shareable backing store (the Windows
     * fallback buffer, the POSIX private anonymous fallback, or an unsupported platform).
     *
     * The returned handle is NOT duplicated. Passing it to another process is the channel
     * layer's job; see BackingDescriptor.
     */
    [[nodiscard]] BackingDescriptor ExportBacking() const;

    /**
     * Creates a HostMemory that adopts an already existing backing store, typically the one
     * ExportBacking() described in another process. The backing store is mapped as shared
     * memory instead of being allocated, and `virtual_size` bytes of virtual address space are
     * reserved for it exactly like the regular constructor does.
     *
     * The descriptor handle must already be valid in this process: the channel layer duplicates
     * it (DuplicateHandle / fd passing over the channel) before calling this function.
     *
     * Ownership: on success the returned object owns `descriptor.native_handle` and closes it on
     * destruction. On failure (nullptr) nothing is closed, the handle still belongs to the
     * caller, which duplicated it in the first place.
     */
    static std::unique_ptr<HostMemory> ImportBacking(const BackingDescriptor& descriptor,
                                                     size_t virtual_size);

    void Map(size_t virtual_offset, size_t host_offset, size_t length, MemoryPermission perms,
             bool separate_heap);

    void Unmap(size_t virtual_offset, size_t length, bool separate_heap);

    void Protect(size_t virtual_offset, size_t length, MemoryPermission perms);

    void EnableDirectMappedAddress();

    void ClearBackingRegion(size_t physical_offset, size_t length, u32 fill_value);

    [[nodiscard]] u8* BackingBasePointer() noexcept {
        return backing_base;
    }
    [[nodiscard]] const u8* BackingBasePointer() const noexcept {
        return backing_base;
    }

    [[nodiscard]] u8* VirtualBasePointer() noexcept {
        return virtual_base;
    }
    [[nodiscard]] const u8* VirtualBasePointer() const noexcept {
        return virtual_base;
    }

    bool IsInVirtualRange(void* address) const noexcept {
        return address >= virtual_base && address < virtual_base + virtual_size;
    }

private:
    /**
     * Constructor used by ImportBacking(): adopts `descriptor` instead of allocating a new
     * backing store. No CreateFileMapping2()/memfd_create() is performed on this path.
     *
     * Ownership of the handle is taken only when the import succeeds. If the import fails, `impl`
     * is left null and the handle is deliberately left open for the caller (the channel layer,
     * which duplicated it) to close.
     */
    HostMemory(const BackingDescriptor& descriptor, size_t virtual_size_);

    /// Copies the base pointers of `impl` into this object. Shared by both constructors so the
    /// regular and the imported path expose their virtual range identically.
    void BindImplPointers();

    size_t backing_size{};
    size_t virtual_size{};

#if !(defined(__OPENORBIS__) || defined(__managarm__))
    // Low level handler for the platform dependent memory routines
    class Impl;
    std::unique_ptr<Impl> impl;
#endif
    u8* backing_base{};
    u8* virtual_base{};
    size_t virtual_base_offset{};
    // Windows requires it for kernels whom lack proper support for some functions!
    std::optional<Common::VirtualBuffer<u8>> fallback_buffer;
};

} // namespace Common
