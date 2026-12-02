// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <bit>
#include <cstddef>
#include <type_traits>

#include "common/common_types.h"

namespace GfxIpc {

/// Hard upper bound on the payload of a single frame.
///
/// A peer must never be able to make the local side allocate an arbitrary amount of memory,
/// so every receive path validates the length against this limit before touching the buffer.
inline constexpr u32 kMaxFramePayloadSize = 64u * 1024u * 1024u;

/// Method number reserved for out-of-band handle transfer frames.
///
/// Application frame methods must never use this value. A frame carrying this method has a
/// `HandlePayload` body and is consumed by `Channel::ReceiveHandle` rather than being delivered
/// to callers as ordinary data.
inline constexpr s32 kHandleFrameMethod = -1;

/// Size of the fixed frame header that precedes every payload on the wire.
inline constexpr std::size_t kFrameHeaderSize = 8;

/// Fixed-size frame header shared with the existing Android IPC protocol.
///
/// `method` is the operation number; `size` is the payload length in bytes and never includes
/// the header itself. The header is encoded as two little-endian 32-bit words:
///
///   offset 0: method (s32)
///   offset 4: size   (u32)
///
/// The wire format is explicitly little-endian, which is why this header refuses to compile on
/// big-endian hosts instead of silently producing incompatible frames.
struct FrameHeader {
    s32 method{};
    u32 size{};
};

static_assert(sizeof(FrameHeader) == 8, "FrameHeader must be exactly 8 bytes on the wire");
static_assert(alignof(FrameHeader) == 4, "FrameHeader must not gain extra alignment");
static_assert(std::is_trivially_copyable_v<FrameHeader>,
              "FrameHeader must be trivially copyable: it is copied byte-for-byte");
static_assert(std::is_standard_layout_v<FrameHeader>,
              "FrameHeader must be standard layout so its wire layout is well defined");
static_assert(std::endian::native == std::endian::little,
              "The gfx_ipc wire format is little-endian; big-endian hosts are not supported");

/// Body of a frame whose method is `kHandleFrameMethod`.
///
/// This is a fixed-size POD. It never contains anything owning memory: the native handle is
/// either a Windows HANDLE value that was duplicated into the receiving process, or (on POSIX)
/// carried out of band through `SCM_RIGHTS`, in which case `opaque_handle` is zero.
struct HandlePayload {
    /// Windows: HANDLE value, valid in the receiving process.
    /// POSIX: unused (the descriptor travels as an SCM_RIGHTS ancillary message).
    u64 opaque_handle{};

    /// Size in bytes of the shared backing store described by the handle.
    u64 size{};
};

static_assert(sizeof(HandlePayload) == 16, "HandlePayload must be exactly 16 bytes");
static_assert(std::is_trivially_copyable_v<HandlePayload>,
              "HandlePayload must be trivially copyable: it is copied byte-for-byte");
static_assert(std::is_standard_layout_v<HandlePayload>,
              "HandlePayload must be standard layout so its wire layout is well defined");
static_assert(offsetof(HandlePayload, opaque_handle) == 0);
static_assert(offsetof(HandlePayload, size) == 8);

/// Returns true when a payload of `size` bytes is allowed on this channel.
[[nodiscard]] constexpr bool IsValidFrameSize(std::size_t size) noexcept {
    return size <= static_cast<std::size_t>(kMaxFramePayloadSize);
}

/// Returns true when the header length is within the accepted range.
[[nodiscard]] constexpr bool IsValidFrameHeader(const FrameHeader& header) noexcept {
    return IsValidFrameSize(header.size);
}

/// Returns true when the frame carries a native handle instead of application data.
[[nodiscard]] constexpr bool IsHandleFrame(const FrameHeader& header) noexcept {
    return header.method == kHandleFrameMethod;
}

/// Builds a header for `payload_size` bytes of payload.
///
/// Precondition: `payload_size <= kMaxFramePayloadSize`. Use `IsValidFrameSize` to check values
/// that come from untrusted input; senders validate before calling this helper.
[[nodiscard]] constexpr FrameHeader MakeFrameHeader(s32 method, std::size_t payload_size) noexcept {
    return FrameHeader{method, static_cast<u32>(payload_size)};
}

} // namespace GfxIpc
