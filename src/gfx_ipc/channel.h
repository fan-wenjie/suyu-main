// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "gfx_ipc/frame.h"

namespace Common {
struct BackingDescriptor;
}

namespace GfxIpc {

/// A bidirectional, message-framed transport between the frontend and the gfx process.
///
/// Every message is a `FrameHeader` followed by exactly `header.size` payload bytes. Payloads are
/// limited to `kMaxFramePayloadSize`; `Receive` rejects larger headers without allocating.
///
/// Blocking semantics:
///  - `Send` writes the whole frame or returns false. A false result means the stream may be
///    partially written and the channel must be discarded.
///  - `Receive` blocks until a data frame is available (or the peer closes / an error occurs).
///  - `SendHandle` / `ReceiveHandle` block analogously.
///
/// Handle frames:
///  - `SendHandle`/`ReceiveHandle` exchange a `Common::BackingDescriptor` out of band with
///    respect to application data.
///  - `Receive` transparently consumes handle frames and queues the descriptors for a later
///    `ReceiveHandle` call, then keeps waiting for a data frame. `ReceiveHandle` symmetrically
///    queues any data frames it encounters while waiting. Callers that interleave handle and
///    data traffic should therefore use a strict request/response ordering, or dedicate a
///    channel to control messages.
///  - Ownership of the handle/fd returned by `ReceiveHandle` transfers to the caller, which must
///    close it (for example through `Common::HostMemory::ImportBacking`).
///  - On POSIX a descriptor's `native_handle` is an fd encoded as a pointer, so fd 0 cannot be
///    represented (the struct's value-initialised state doubles as "no handle"). The descriptor
///    size must be non-zero.
///
/// After any false return the stream may be desynchronised: discard the channel rather than
/// retrying. Thread safety: a channel instance is not thread-safe; use one thread at a time.
class Channel {
public:
    Channel() = default;
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    virtual ~Channel() = default;

    /// Sends one frame. `payload.size()` must equal `header.size` and be within the limit.
    /// `kHandleFrameMethod` is reserved and rejected here; use `SendHandle` instead.
    virtual bool Send(const FrameHeader& header, std::span<const u8> payload) = 0;

    /// Receives the next data frame. Blocks; returns false on EOF, protocol error or over-long
    /// frames. On success `payload` is resized to exactly `header.size` bytes.
    virtual bool Receive(FrameHeader& header, std::vector<u8>& payload) = 0;

    /// Waits until Receive() would not block on the transport, without consuming anything.
    ///
    /// This exists for out-of-band frame pumps: a peer may send a frame (an event signal, in P5)
    /// while the owner of the channel is not in a request/response exchange. Such a pump must
    /// poll for readability *before* taking whatever lock serialises Send/Receive, otherwise it
    /// would hold the stream while blocking and stall every exchange.
    ///
    /// Returns false on timeout, on a closed peer, or when the channel cannot poll. The default
    /// implementation reports "never readable", which is the safe answer for a channel type that
    /// does not implement polling.
    virtual bool WaitReadable(std::chrono::milliseconds timeout) {
        (void)timeout;
        return false;
    }

    /// Sends a shared-memory backing handle to the peer.
    ///
    /// Windows: the handle is duplicated into the peer process with `DuplicateHandle`, so the
    /// receiver gets a handle valid in its own process. POSIX: the descriptor is an fd and is
    /// transferred with `SCM_RIGHTS`.
    virtual bool SendHandle(const Common::BackingDescriptor& descriptor) = 0;

    /// Receives a backing handle. Blocks until a handle frame arrives, queueing any data frames
    /// seen in the meantime. The returned handle/fd is owned by the caller.
    virtual bool ReceiveHandle(Common::BackingDescriptor& descriptor) = 0;
};

/// Creates one end of a named channel.
///
/// Windows: `\\.\pipe\suyu_gfx_<name>` (the server creates the first pipe instance and waits for
/// one client). POSIX/Android: an AF_UNIX socket (`suyu_gfx_<name>`, abstract namespace on
/// Linux/Android) where the server listens for exactly one connection.
///
/// `name` must be non-empty, at most 64 characters, and contain only `[A-Za-z0-9_.-]`. Returns
/// nullptr on invalid names, platform errors, or when the client cannot connect within roughly
/// ten seconds. The server side blocks until a client connects.
[[nodiscard]] std::unique_ptr<Channel> CreateChannel(std::string_view name, bool is_server);

} // namespace GfxIpc
