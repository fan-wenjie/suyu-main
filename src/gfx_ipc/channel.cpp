// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Transport channel used by the P3 fake-data loopback.
//
// Wire format (both platforms):
//
//   +----------------+---------------------------+
//   | FrameHeader    | payload (header.size)     |
//   | s32 method     |                           |
//   | u32 size       |                           |
//   +----------------+---------------------------+
//
// Windows uses a byte-mode named pipe. POSIX/Android uses an AF_UNIX stream socket. Byte streams
// do not preserve message boundaries, so every read/write below is an exact-length loop over the
// header and then the payload.
//
// Native handle transfer:
//   Windows - the sender duplicates the handle into the peer process with DuplicateHandle() and
//             sends the resulting (peer-local) HANDLE value in a HandlePayload frame. The peer
//             process handle comes from GetPipeClientProcessId() on the server and
//             GetNamedPipeServerProcessId() on the client, then OpenProcess(PROCESS_DUP_HANDLE).
//   POSIX   - the fd travels as an SCM_RIGHTS ancillary message attached to the frame header, the
//             standard sendmsg()/recvmsg() mechanism.

#include "gfx_ipc/channel.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/host_memory.h"
#include "gfx_ipc/serialize.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace GfxIpc {
namespace {

constexpr std::size_t kMaxChannelNameLength = 64;

/// Bound on descriptors buffered while a caller is receiving the other frame kind.
constexpr std::size_t kMaxPendingHandleCount = 64;

/// Bound on data frames buffered while a caller waits in ReceiveHandle().
constexpr std::size_t kMaxPendingDataBytes = 64 * 1024 * 1024;

/// How long a client keeps retrying a connection before giving up.
constexpr u64 kConnectTimeoutMs = 10'000;

/// A data frame read while waiting for a handle frame, kept for the next Receive() call.
struct PendingFrame {
    FrameHeader header{};
    std::vector<u8> payload;
};

/// Channel names end up in a Windows pipe name and in a POSIX socket path, so only accept a
/// conservative character set. This also prevents path/namespace injection from the caller.
[[nodiscard]] bool IsValidChannelName(std::string_view name) {
    if (name.empty() || name.size() > kMaxChannelNameLength) {
        return false;
    }

    for (const char ch : name) {
        const bool valid = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                           (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
        if (!valid) {
            return false;
        }
    }
    return true;
}

#ifdef _WIN32

constexpr wchar_t kPipeNamePrefix[] = L"\\\\.\\pipe\\suyu_gfx_";
constexpr DWORD kPipeBufferSize = 64 * 1024;
constexpr DWORD kConnectRetryDelayMs = 20;

[[nodiscard]] std::wstring ToWide(std::string_view name) {
    // IsValidChannelName() restricts the input to ASCII, so one wchar_t per byte is exact.
    std::wstring wide;
    wide.reserve(name.size());
    for (const char ch : name) {
        wide.push_back(static_cast<wchar_t>(ch));
    }
    return wide;
}

void CloseDescriptor(Common::BackingDescriptor& descriptor) noexcept {
    if (descriptor.native_handle != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(descriptor.native_handle));
        descriptor.native_handle = nullptr;
        descriptor.size = 0;
    }
}

class Win32Channel final : public Channel {
public:
    Win32Channel(HANDLE pipe, bool is_server) : pipe_{pipe}, is_server_{is_server} {}

    ~Win32Channel() override {
        for (auto& descriptor : pending_handles_) {
            CloseDescriptor(descriptor);
        }
        pending_handles_.clear();

        if (peer_process_ != nullptr) {
            ::CloseHandle(peer_process_);
        }
        if (pipe_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(pipe_);
        }
    }

    bool Send(const FrameHeader& header, std::span<const u8> payload) override {
        // The reserved handle method is only valid through SendHandle(); accepting it here would
        // desynchronise the peer's frame classifier.
        if (!IsValidFrameHeader(header) || IsHandleFrame(header) || payload.size() != header.size) {
            return false;
        }
        // H1: one WriteFile for the whole frame. Two writes leave a "header arrived, payload has
        // not" window in the pipe; any peer that treated "some bytes" as "a frame" could then own
        // the stream while blocked on the payload half (docs/gpu-split-debug-log.md 10.4).
        std::vector<u8> frame(sizeof(FrameHeader) + payload.size());
        std::memcpy(frame.data(), &header, sizeof(header));
        if (!payload.empty()) {
            std::memcpy(frame.data() + sizeof(header), payload.data(), payload.size());
        }
        return WriteExact(frame.data(), frame.size());
    }

    bool Receive(FrameHeader& header, std::vector<u8>& payload) override {
        if (!pending_data_.empty()) {
            PendingFrame& pending = pending_data_.front();
            header = pending.header;
            payload = std::move(pending.payload);
            pending_data_bytes_ -= payload.size();
            pending_data_.pop_front();
            return true;
        }

        for (;;) {
            FrameHeader received_header{};
            std::vector<u8> received_payload;
            if (!ReadRawFrame(received_header, received_payload)) {
                return false;
            }

            if (IsHandleFrame(received_header)) {
                Common::BackingDescriptor descriptor{};
                if (!DecodeHandleFrame(received_header, received_payload, descriptor)) {
                    return false;
                }
                if (pending_handles_.size() >= kMaxPendingHandleCount) {
                    CloseDescriptor(descriptor);
                    return false;
                }
                pending_handles_.push_back(descriptor);
                continue;
            }

            header = received_header;
            payload = std::move(received_payload);
            return true;
        }
    }

    bool WaitReadable(std::chrono::milliseconds timeout) override {
        if (!pending_data_.empty()) {
            return true;
        }

        const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(timeout.count());
        for (;;) {
            DWORD available = 0;
            if (::PeekNamedPipe(pipe_, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
                // A closed peer (or a broken pipe) is not "readable"; the owner will see the
                // error on its next Receive and drop the channel.
                return false;
            }
            // H1: "readable" must mean "one whole frame is in the pipe", never "some bytes are".
            // Peek the header without consuming it and require the full payload to be buffered
            // too, so a Receive() that follows never blocks halfway through a frame while the
            // caller owns the channel lock.
            if (available >= sizeof(FrameHeader)) {
                FrameHeader header{};
                DWORD peeked = 0;
                if (::PeekNamedPipe(pipe_, &header, sizeof(header), &peeked, nullptr, nullptr) ==
                        FALSE ||
                    peeked < sizeof(header)) {
                    return false;
                }
                if (!IsValidFrameHeader(header)) {
                    return false;
                }
                const ULONGLONG frame_bytes =
                    static_cast<ULONGLONG>(sizeof(FrameHeader)) + header.size;
                if (available >= frame_bytes) {
                    return true;
                }
            }
            if (::GetTickCount64() >= deadline) {
                return false;
            }
            ::Sleep(1);
        }
    }

    bool SendHandle(const Common::BackingDescriptor& descriptor) override {
        if (descriptor.native_handle == nullptr || descriptor.size == 0) {
            return false;
        }

        HANDLE peer = GetPeerProcess();
        if (peer == nullptr) {
            return false;
        }

        HANDLE remote_handle = nullptr;
        if (::DuplicateHandle(::GetCurrentProcess(),
                              static_cast<HANDLE>(descriptor.native_handle), peer,
                              &remote_handle, 0, FALSE, DUPLICATE_SAME_ACCESS) == FALSE) {
            return false;
        }

        HandlePayload handle_payload{};
        handle_payload.opaque_handle =
            static_cast<u64>(reinterpret_cast<std::uintptr_t>(remote_handle));
        handle_payload.size = static_cast<u64>(descriptor.size);

        std::array<u8, sizeof(HandlePayload)> encoded{};
        if (!WritePod(std::span<u8>{encoded.data(), encoded.size()}, handle_payload)) {
            // The duplicate already lives in the peer; it is released when the peer exits.
            return false;
        }

        const FrameHeader header = MakeFrameHeader(kHandleFrameMethod, encoded.size());
        if (!WriteExact(&header, sizeof(header))) {
            return false;
        }
        return WriteExact(encoded.data(), encoded.size());
    }

    bool ReceiveHandle(Common::BackingDescriptor& descriptor) override {
        if (!pending_handles_.empty()) {
            descriptor = pending_handles_.front();
            pending_handles_.pop_front();
            return true;
        }

        for (;;) {
            FrameHeader header{};
            std::vector<u8> payload;
            if (!ReadRawFrame(header, payload)) {
                return false;
            }

            if (IsHandleFrame(header)) {
                return DecodeHandleFrame(header, payload, descriptor);
            }

            if (!StashDataFrame(header, std::move(payload))) {
                return false;
            }
        }
    }

private:
    bool WriteExact(const void* data, std::size_t size) {
        const auto* bytes = static_cast<const u8*>(data);
        while (size > 0) {
            const DWORD chunk = static_cast<DWORD>(
                (std::min)(size, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
            DWORD written = 0;
            if (::WriteFile(pipe_, bytes, chunk, &written, nullptr) == FALSE || written == 0) {
                return false;
            }
            bytes += written;
            size -= static_cast<std::size_t>(written);
        }
        return true;
    }

    bool ReadExact(void* data, std::size_t size) {
        auto* bytes = static_cast<u8*>(data);
        while (size > 0) {
            const DWORD chunk = static_cast<DWORD>(
                (std::min)(size, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
            DWORD read = 0;
            if (::ReadFile(pipe_, bytes, chunk, &read, nullptr) == FALSE || read == 0) {
                return false;
            }
            bytes += read;
            size -= static_cast<std::size_t>(read);
        }
        return true;
    }

    bool ReadRawFrame(FrameHeader& header, std::vector<u8>& payload) {
        if (!ReadExact(&header, sizeof(header))) {
            return false;
        }
        if (!IsValidFrameHeader(header)) {
            return false;
        }

        payload.resize(header.size);
        return payload.empty() || ReadExact(payload.data(), payload.size());
    }

    bool DecodeHandleFrame(const FrameHeader& header, std::span<const u8> payload,
                           Common::BackingDescriptor& descriptor) {
        if (header.size != sizeof(HandlePayload) || payload.size() != header.size) {
            return false;
        }

        const auto handle_payload = ReadPod<HandlePayload>(payload);
        if (!handle_payload.has_value() || handle_payload->size == 0) {
            return false;
        }
        if constexpr (sizeof(std::size_t) < sizeof(u64)) {
            if (handle_payload->size > std::numeric_limits<std::size_t>::max()) {
                return false;
            }
        }
        if constexpr (sizeof(std::uintptr_t) < sizeof(u64)) {
            if (handle_payload->opaque_handle > std::numeric_limits<std::uintptr_t>::max()) {
                return false;
            }
        }

        void* const native_handle =
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(handle_payload->opaque_handle));
        if (native_handle == nullptr) {
            return false;
        }

        descriptor.native_handle = native_handle;
        descriptor.size = static_cast<std::size_t>(handle_payload->size);
        return true;
    }

    bool StashDataFrame(const FrameHeader& header, std::vector<u8>&& payload) {
        if (payload.size() > kMaxPendingDataBytes - pending_data_bytes_) {
            return false;
        }

        pending_data_bytes_ += payload.size();
        pending_data_.push_back(PendingFrame{header, std::move(payload)});
        return true;
    }

    HANDLE GetPeerProcess() {
        if (peer_process_ != nullptr) {
            return peer_process_;
        }

        DWORD process_id = 0;
        const BOOL queried = is_server_ ? ::GetNamedPipeClientProcessId(pipe_, &process_id)
                                        : ::GetNamedPipeServerProcessId(pipe_, &process_id);
        if (queried == FALSE || process_id == 0) {
            return nullptr;
        }

        peer_process_ = ::OpenProcess(PROCESS_DUP_HANDLE, FALSE, process_id);
        return peer_process_;
    }

    HANDLE pipe_{INVALID_HANDLE_VALUE};
    HANDLE peer_process_{nullptr};
    bool is_server_{false};
    std::deque<PendingFrame> pending_data_;
    std::deque<Common::BackingDescriptor> pending_handles_;
    std::size_t pending_data_bytes_{0};
};

#else // _WIN32

constexpr char kSocketNamePrefix[] = "suyu_gfx_";
constexpr auto kConnectRetryDelay = std::chrono::milliseconds(20);

#if defined(__linux__) || defined(__ANDROID__)
constexpr bool kAbstractSocket = true;
#else
constexpr bool kAbstractSocket = false;
#endif

[[nodiscard]] std::string MakeSocketAddress(std::string_view name) {
    std::string address;

#if defined(__linux__) || defined(__ANDROID__)
    // Leading NUL selects the Linux abstract namespace: no filesystem entry to clean up.
    address.reserve(1 + std::strlen(kSocketNamePrefix) + name.size());
    address.push_back('\0');
#else
    address.reserve(std::strlen("/tmp/") + std::strlen(kSocketNamePrefix) + name.size());
    address.append("/tmp/");
#endif

    address.append(kSocketNamePrefix);
    address.append(name.data(), name.size());
    return address;
}

[[nodiscard]] void* FdToHandle(int fd) noexcept {
    return reinterpret_cast<void*>(static_cast<std::intptr_t>(fd));
}

[[nodiscard]] int HandleToFd(const void* handle) noexcept {
    return static_cast<int>(reinterpret_cast<std::intptr_t>(handle));
}

void CloseDescriptor(Common::BackingDescriptor& descriptor) noexcept {
    if (descriptor.native_handle != nullptr) {
        const int fd = HandleToFd(descriptor.native_handle);
        if (fd >= 0) {
            ::close(fd);
        }
        descriptor.native_handle = nullptr;
        descriptor.size = 0;
    }
}

[[nodiscard]] s64 SteadyClockMilliseconds() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// True when `value` (read from the wire) is representable as `SizeType`.
///
/// Deliberately a template: on a 64-bit host the comparison against the type's maximum is
/// tautologically false, and clang rejects it under -Werror=type-limits. With a dependent
/// condition the branch is discarded instead of instantiated there, while a 32-bit host still
/// performs the check. D13 added this file to the Android build, which is where clang noticed.
template <typename SizeType>
[[nodiscard]] constexpr bool FitsSizeType(u64 value) noexcept {
    if constexpr (sizeof(SizeType) < sizeof(u64)) {
        return value <= static_cast<u64>(std::numeric_limits<SizeType>::max());
    } else {
        (void)value;
        return true;
    }
}

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

bool WriteExact(int fd, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const u8*>(data);
    while (size > 0) {
        ssize_t written = -1;
        do {
            written = ::send(fd, bytes, size, kSendFlags);
        } while (written < 0 && errno == EINTR);

        if (written <= 0) {
            return false;
        }

        bytes += written;
        size -= static_cast<std::size_t>(written);
    }
    return true;
}

bool ReadExact(int fd, void* data, std::size_t size) {
    auto* bytes = static_cast<u8*>(data);
    while (size > 0) {
        ssize_t received = -1;
        do {
            received = ::recv(fd, bytes, size, 0);
        } while (received < 0 && errno == EINTR);

        if (received <= 0) {
            return false;
        }

        bytes += received;
        size -= static_cast<std::size_t>(received);
    }
    return true;
}

class PosixChannel final : public Channel {
public:
    explicit PosixChannel(int socket) : socket_{socket} {}

    ~PosixChannel() override {
        for (auto& descriptor : pending_handles_) {
            CloseDescriptor(descriptor);
        }
        pending_handles_.clear();

        if (socket_ >= 0) {
            ::close(socket_);
        }
    }

    bool Send(const FrameHeader& header, std::span<const u8> payload) override {
        // The reserved handle method is only valid through SendHandle(); accepting it here would
        // desynchronise the peer's frame classifier.
        if (!IsValidFrameHeader(header) || IsHandleFrame(header) || payload.size() != header.size) {
            return false;
        }
        // H1: one sendmsg/write for the whole frame (see Win32Channel::Send). The POSIX
        // WaitReadable() below still polls for "any bytes"; tighten it the same way as the Win32
        // one if a POSIX consumer ever relies on it the way the backend event pump does.
        std::vector<u8> frame(sizeof(FrameHeader) + payload.size());
        std::memcpy(frame.data(), &header, sizeof(header));
        if (!payload.empty()) {
            std::memcpy(frame.data() + sizeof(header), payload.data(), payload.size());
        }
        return WriteExact(socket_, frame.data(), frame.size());
    }

    bool Receive(FrameHeader& header, std::vector<u8>& payload) override {
        if (!pending_data_.empty()) {
            PendingFrame& pending = pending_data_.front();
            header = pending.header;
            payload = std::move(pending.payload);
            pending_data_bytes_ -= payload.size();
            pending_data_.pop_front();
            return true;
        }

        for (;;) {
            FrameHeader received_header{};
            std::vector<u8> received_payload;
            int received_fd = -1;
            if (!ReadRawFrame(received_header, received_payload, received_fd)) {
                return false;
            }

            if (IsHandleFrame(received_header)) {
                Common::BackingDescriptor descriptor{};
                if (!DecodeHandleFrame(received_header, received_payload, received_fd,
                                       descriptor)) {
                    return false;
                }
                if (pending_handles_.size() >= kMaxPendingHandleCount) {
                    CloseDescriptor(descriptor);
                    return false;
                }
                pending_handles_.push_back(descriptor);
                continue;
            }

            // A descriptor on a data frame is a protocol violation; do not leak the fd.
            if (received_fd >= 0) {
                ::close(received_fd);
                return false;
            }

            header = received_header;
            payload = std::move(received_payload);
            return true;
        }
    }

    bool WaitReadable(std::chrono::milliseconds timeout) override {
        if (!pending_data_.empty()) {
            return true;
        }

        pollfd descriptor{};
        descriptor.fd = socket_;
        descriptor.events = POLLIN;

        int result = -1;
        do {
            result = ::poll(&descriptor, 1, static_cast<int>(timeout.count()));
        } while (result < 0 && errno == EINTR);

        if (result <= 0) {
            return false;
        }
        return (descriptor.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
    }

    bool SendHandle(const Common::BackingDescriptor& descriptor) override {
        if (descriptor.native_handle == nullptr || descriptor.size == 0) {
            return false;
        }

        const int source_fd = HandleToFd(descriptor.native_handle);
        if (source_fd < 0) {
            return false;
        }

        HandlePayload handle_payload{};
        handle_payload.opaque_handle = 0;
        handle_payload.size = static_cast<u64>(descriptor.size);

        std::array<u8, sizeof(FrameHeader) + sizeof(HandlePayload)> frame{};
        const FrameHeader header = MakeFrameHeader(kHandleFrameMethod, sizeof(HandlePayload));
        std::memcpy(frame.data(), &header, sizeof(header));
        if (!WritePod(std::span<u8>{frame.data() + sizeof(FrameHeader), sizeof(HandlePayload)},
                      handle_payload)) {
            return false;
        }

        union ControlBuffer {
            cmsghdr header;
            u8 bytes[CMSG_SPACE(sizeof(int))];
        };
        ControlBuffer control{};

        iovec vector{};
        vector.iov_base = frame.data();
        vector.iov_len = frame.size();

        msghdr message{};
        message.msg_iov = &vector;
        message.msg_iovlen = 1;
        message.msg_control = control.bytes;
        message.msg_controllen = sizeof(control.bytes);

        cmsghdr* const cmsg = CMSG_FIRSTHDR(&message);
        if (cmsg == nullptr) {
            return false;
        }
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), &source_fd, sizeof(source_fd));

        ssize_t sent = -1;
        do {
            sent = ::sendmsg(socket_, &message, kSendFlags);
        } while (sent < 0 && errno == EINTR);

        if (sent <= 0) {
            return false;
        }

        // The descriptor is attached to the first byte, so a partial send is completed without
        // ancillary data.
        const std::size_t sent_size = static_cast<std::size_t>(sent);
        if (sent_size >= frame.size()) {
            return true;
        }
        return WriteExact(socket_, frame.data() + sent_size, frame.size() - sent_size);
    }

    bool ReceiveHandle(Common::BackingDescriptor& descriptor) override {
        if (!pending_handles_.empty()) {
            descriptor = pending_handles_.front();
            pending_handles_.pop_front();
            return true;
        }

        for (;;) {
            FrameHeader header{};
            std::vector<u8> payload;
            int received_fd = -1;
            if (!ReadRawFrame(header, payload, received_fd)) {
                return false;
            }

            if (IsHandleFrame(header)) {
                return DecodeHandleFrame(header, payload, received_fd, descriptor);
            }

            if (received_fd >= 0) {
                ::close(received_fd);
                return false;
            }

            if (!StashDataFrame(header, std::move(payload))) {
                return false;
            }
        }
    }

private:
    bool ReadRawFrame(FrameHeader& header, std::vector<u8>& payload, int& received_fd) {
        received_fd = -1;

        auto* const header_bytes = reinterpret_cast<u8*>(&header);
        std::size_t header_bytes_read = 0;

        union ControlBuffer {
            cmsghdr header;
            u8 bytes[CMSG_SPACE(sizeof(int))];
        };

        iovec vector{};
        vector.iov_base = header_bytes;
        vector.iov_len = sizeof(FrameHeader);

        ControlBuffer control{};
        msghdr message{};
        message.msg_iov = &vector;
        message.msg_iovlen = 1;
        message.msg_control = control.bytes;
        message.msg_controllen = sizeof(control.bytes);

        ssize_t received = -1;
        do {
            received = ::recvmsg(socket_, &message, 0);
        } while (received < 0 && errno == EINTR);

        if (received <= 0) {
            return false;
        }
        header_bytes_read = static_cast<std::size_t>(received);

        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&message); cmsg != nullptr;
             cmsg = CMSG_NXTHDR(&message, cmsg)) {
            if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
                continue;
            }
            if (cmsg->cmsg_len < CMSG_LEN(sizeof(int))) {
                continue;
            }

            int fd = -1;
            std::memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
            if (fd < 0) {
                continue;
            }
            if (received_fd < 0) {
                received_fd = fd;
            } else {
                ::close(fd);
            }
        }

        if ((message.msg_flags & MSG_CTRUNC) != 0) {
            if (received_fd >= 0) {
                ::close(received_fd);
                received_fd = -1;
            }
            return false;
        }

        if (header_bytes_read < sizeof(FrameHeader) &&
            !ReadExact(socket_, header_bytes + header_bytes_read,
                       sizeof(FrameHeader) - header_bytes_read)) {
            if (received_fd >= 0) {
                ::close(received_fd);
                received_fd = -1;
            }
            return false;
        }

        if (!IsValidFrameHeader(header)) {
            if (received_fd >= 0) {
                ::close(received_fd);
                received_fd = -1;
            }
            return false;
        }

        payload.resize(header.size);
        if (!payload.empty() && !ReadExact(socket_, payload.data(), payload.size())) {
            if (received_fd >= 0) {
                ::close(received_fd);
                received_fd = -1;
            }
            return false;
        }
        return true;
    }

    bool DecodeHandleFrame(const FrameHeader& header, std::span<const u8> payload, int received_fd,
                           Common::BackingDescriptor& descriptor) {
        if (header.size != sizeof(HandlePayload) || payload.size() != header.size ||
            received_fd < 0) {
            if (received_fd >= 0) {
                ::close(received_fd);
            }
            return false;
        }

        const auto handle_payload = ReadPod<HandlePayload>(payload);
        if (!handle_payload.has_value() || handle_payload->size == 0) {
            ::close(received_fd);
            return false;
        }
        if (!FitsSizeType<std::size_t>(handle_payload->size)) {
            ::close(received_fd);
            return false;
        }

        descriptor.native_handle = FdToHandle(received_fd);
        descriptor.size = static_cast<std::size_t>(handle_payload->size);
        return true;
    }

    bool StashDataFrame(const FrameHeader& header, std::vector<u8>&& payload) {
        if (payload.size() > kMaxPendingDataBytes - pending_data_bytes_) {
            return false;
        }

        pending_data_bytes_ += payload.size();
        pending_data_.push_back(PendingFrame{header, std::move(payload)});
        return true;
    }

    int socket_{-1};
    std::deque<PendingFrame> pending_data_;
    std::deque<Common::BackingDescriptor> pending_handles_;
    std::size_t pending_data_bytes_{0};
};

#endif // _WIN32

} // namespace

std::unique_ptr<Channel> CreateChannel(std::string_view name, bool is_server) {
    if (!IsValidChannelName(name)) {
        return nullptr;
    }

#ifdef _WIN32
    const std::wstring pipe_name = std::wstring(kPipeNamePrefix) + ToWide(name);

    if (is_server) {
        HANDLE pipe = ::CreateNamedPipeW(
            pipe_name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
            kPipeBufferSize, kPipeBufferSize, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            return nullptr;
        }

        if (::ConnectNamedPipe(pipe, nullptr) == FALSE &&
            ::GetLastError() != ERROR_PIPE_CONNECTED) {
            ::CloseHandle(pipe);
            return nullptr;
        }

        return std::make_unique<Win32Channel>(pipe, true);
    }

    const ULONGLONG deadline = ::GetTickCount64() + kConnectTimeoutMs;
    for (;;) {
        HANDLE pipe = ::CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            return std::make_unique<Win32Channel>(pipe, false);
        }

        const DWORD error = ::GetLastError();
        if (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND &&
            error != ERROR_PIPE_NOT_CONNECTED) {
            return nullptr;
        }
        if (::GetTickCount64() >= deadline) {
            return nullptr;
        }

        if (error == ERROR_PIPE_BUSY) {
            ::WaitNamedPipeW(pipe_name.c_str(), 100);
        } else {
            ::Sleep(kConnectRetryDelayMs);
        }
    }
#else
    const std::string address = MakeSocketAddress(name);

    sockaddr_un socket_address{};
    if (address.size() + 1 > sizeof(socket_address.sun_path)) {
        return nullptr;
    }

    socket_address.sun_family = AF_UNIX;
    std::memcpy(socket_address.sun_path, address.data(), address.size());

    const auto address_length =
        static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + address.size());

    if (is_server) {
        const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listener < 0) {
            return nullptr;
        }

        if constexpr (!kAbstractSocket) {
            ::unlink(address.c_str());
        }

        if (::bind(listener, reinterpret_cast<const sockaddr*>(&socket_address), address_length) !=
            0) {
            ::close(listener);
            return nullptr;
        }
        if (::listen(listener, 1) != 0) {
            ::close(listener);
            return nullptr;
        }

        int connection = -1;
        do {
            connection = ::accept(listener, nullptr, nullptr);
        } while (connection < 0 && errno == EINTR);

        if constexpr (!kAbstractSocket) {
            ::unlink(address.c_str());
        }
        ::close(listener);

        if (connection < 0) {
            return nullptr;
        }
        return std::make_unique<PosixChannel>(connection);
    }

    const s64 deadline = SteadyClockMilliseconds() + static_cast<s64>(kConnectTimeoutMs);
    for (;;) {
        // A failed connect() leaves the socket in an unspecified state, so retry with a new one.
        const int connection = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (connection < 0) {
            return nullptr;
        }

        if (::connect(connection, reinterpret_cast<const sockaddr*>(&socket_address),
                      address_length) == 0) {
            return std::make_unique<PosixChannel>(connection);
        }

        const int error = errno;
        ::close(connection);

        if (error != EINTR && error != ENOENT && error != ECONNREFUSED && error != EAGAIN &&
            error != EADDRNOTAVAIL) {
            return nullptr;
        }
        if (SteadyClockMilliseconds() >= deadline) {
            return nullptr;
        }
        std::this_thread::sleep_for(kConnectRetryDelay);
    }
#endif
}

} // namespace GfxIpc
