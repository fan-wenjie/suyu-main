// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// gfx_ipc_echo_server -- P3-C loopback peer (server side) for GfxIpc::Channel.
//
// The server listens on a named channel, echoes every request frame back verbatim and then serves
// one shared-memory round trip. Both executables are separate processes: nothing here is a thread
// pretending to be a peer.
//
// Wire contract (keep in sync with echo_client.cpp; no shared header is used because the P3-C
// write scope only covers the two .cpp files):
//
//   method 0x1001  echo request   [u64 sequence LE][data block]
//   method 0x1002  echo reply     identical bytes
//   method 0x1003  shm offer      [u64 forward magic]; the client's HostMemory backing was sent
//                                 with Channel::SendHandle() right before this frame. Channel::
//                                 Receive() consumes handle frames transparently and queues the
//                                 descriptor for ReceiveHandle(), so the offer data frame arrives
//                                 here with the descriptor waiting in the channel.
//   method 0x1004  shm ack        [u64 observed forward][u64 reverse magic][u32 flags][u32 pad]
//   method 0x1005  shutdown       empty payload; the client sends it after its final checks.
//
// Shared-memory phase: the client stores 0xDEADBEEF at offset 0 of its backing and passes the
// handle. This process imports the backing with HostMemory::ImportBacking(), reads the value back,
// writes 0xCAFEBABE through the imported view, hands the same backing back (a second
// SendHandle round trip, so the reverse direction is exercised too) and reports what it saw in
// the ack. The client then checks that its own view sees 0xCAFEBABE: a copied instead of a shared
// mapping shows up as 0xDEADBEEF and fails the test.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "common/host_memory.h"
#include "gfx_ipc/channel.h"
#include "gfx_ipc/frame.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

// ---------------------------------------------------------------------------------------------
// Wire contract (keep in sync with echo_client.cpp).
// ---------------------------------------------------------------------------------------------

/// Application methods are positive; frame.h reserves -1 for out-of-band handle frames.
constexpr s32 kMethodEchoRequest = 0x1001;
constexpr s32 kMethodEchoReply = 0x1002;
constexpr s32 kMethodSharedMemoryOffer = 0x1003;
constexpr s32 kMethodSharedMemoryAck = 0x1004;
constexpr s32 kMethodShutdown = 0x1005;

/// Echo payload layout: u64 sequence number followed by the data block.
constexpr std::size_t kEchoSequenceSize = sizeof(u64);

/// Offer payload: the value the client wrote at offset 0 before sending its backing handle.
constexpr std::size_t kOfferPayloadSize = sizeof(u64);

/// Ack payload: observed_forward (u64), reverse magic (u64), flags (u32), reserved (u32).
constexpr std::size_t kAckPayloadSize = 2 * sizeof(u64) + 2 * sizeof(u32);
constexpr u32 kAckFlagReverseHandle = 1u << 0;

/// Magic values written at offset 0 of the shared backing, one per direction.
constexpr u64 kForwardMagic = 0xDEADBEEFull;
constexpr u64 kReverseMagic = 0xCAFEBABEull;

constexpr u32 kDefaultFrames = 10000;
constexpr u64 kMaxFrames = 1'000'000;
constexpr u64 kMaxSharedSize = 256ull * 1024ull * 1024ull;
constexpr u64 kSharedAlignment = 4096;

constexpr int kExitSuccess = 0;
constexpr int kExitUsage = 1;
constexpr int kExitChannel = 2;
constexpr int kExitProtocol = 3;
constexpr int kExitSharedMemory = 4;

// ---------------------------------------------------------------------------------------------
// Little-endian helpers. The wire format is explicitly little-endian (see gfx_ipc/frame.h) and
// these stay independent of host alignment and of std::span support in the callers.
// ---------------------------------------------------------------------------------------------

u64 LoadU64LE(const u8* source) noexcept {
    u64 value = 0;
    for (std::size_t index = 0; index < sizeof(u64); ++index) {
        value |= static_cast<u64>(source[index]) << (8 * index);
    }
    return value;
}

void StoreU64LE(u8* destination, u64 value) noexcept {
    for (std::size_t index = 0; index < sizeof(u64); ++index) {
        destination[index] = static_cast<u8>(value >> (8 * index));
    }
}

void StoreU32LE(u8* destination, u32 value) noexcept {
    for (std::size_t index = 0; index < sizeof(u32); ++index) {
        destination[index] = static_cast<u8>(value >> (8 * index));
    }
}

// ---------------------------------------------------------------------------------------------
// Command line.
// ---------------------------------------------------------------------------------------------

struct Options {
    std::string name{"suyu_gfx_echo"};
    u32 frames{kDefaultFrames};
    std::size_t expected_shared_size{0}; // 0: accept whatever size the client offers
    bool show_help{false};
};

bool ParseU64(std::string_view text, u64& value) {
    if (text.empty()) {
        return false;
    }

    const std::string owned{text};
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(owned.c_str(), &end, 0);
    if (errno != 0 || end == owned.c_str() || end == nullptr || *end != '\0') {
        return false;
    }

    value = static_cast<u64>(parsed);
    return true;
}

bool GetValue(int argc, char** argv, int& index, std::string_view& value) {
    if (index + 1 >= argc) {
        return false;
    }
    value = argv[index + 1];
    ++index;
    return true;
}

void PrintUsage(std::FILE* stream) {
    std::fprintf(stream,
                 "usage: gfx_ipc_echo_server [options]\n"
                 "\n"
                 "  --name <name>     channel name, [A-Za-z0-9_.-]{1,64} (default: suyu_gfx_echo)\n"
                 "  --frames <n>      echo frames to serve before the shared-memory phase\n"
                 "                    (default: 10000)\n"
                 "  --shared <bytes>  expected size of the shared backing the client offers,\n"
                 "                    page aligned; when omitted any size is accepted\n"
                 "                    (the verify script passes 2097152)\n"
                 "  --help            show this message\n"
                 "\n"
                 "This is the server side: start it first, then run gfx_ipc_echo_client with the\n"
                 "same --name.\n");
}

bool ParseOptions(int argc, char** argv, Options& options, std::string& error) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};

        if (argument == "--help" || argument == "-h") {
            options.show_help = true;
            return true;
        }

        if (argument != "--name" && argument != "--frames" && argument != "--shared") {
            error = "unknown option: " + std::string{argument};
            return false;
        }

        std::string_view value;
        if (!GetValue(argc, argv, index, value)) {
            error = std::string{argument} + " needs a value";
            return false;
        }

        if (argument == "--name") {
            if (value.empty()) {
                error = "--name must not be empty";
                return false;
            }
            options.name = std::string{value};
            continue;
        }

        if (argument == "--frames") {
            u64 frame_count = 0;
            if (!ParseU64(value, frame_count) || frame_count == 0 || frame_count > kMaxFrames) {
                error = "--frames expects an integer in [1, 1000000]";
                return false;
            }
            options.frames = static_cast<u32>(frame_count);
            continue;
        }

        // --shared
        u64 shared_bytes = 0;
        if (!ParseU64(value, shared_bytes) || shared_bytes == 0 || shared_bytes > kMaxSharedSize ||
            shared_bytes % kSharedAlignment != 0) {
            error = "--shared expects a page aligned size in [4096, 268435456]";
            return false;
        }
        options.expected_shared_size = static_cast<std::size_t>(shared_bytes);
    }

    return true;
}

// ---------------------------------------------------------------------------------------------
// Ownership helper.
// ---------------------------------------------------------------------------------------------

/// Closes a descriptor whose ownership was transferred to us by ReceiveHandle() but which
/// HostMemory::ImportBacking() rejected: on failure ImportBacking() deliberately leaves the handle
/// open for the caller to close. The handle is never closed twice because ImportBacking() takes
/// ownership only on success.
void CloseImportedDescriptor(Common::BackingDescriptor& descriptor) noexcept {
#ifdef _WIN32
    if (descriptor.native_handle != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(descriptor.native_handle));
    }
#else
    if (descriptor.native_handle != nullptr) {
        const int fd = static_cast<int>(reinterpret_cast<std::intptr_t>(descriptor.native_handle));
        if (fd >= 0) {
            ::close(fd);
        }
    }
#endif
    descriptor.native_handle = nullptr;
    descriptor.size = 0;
}

} // namespace

int main(int argc, char** argv) {
    Options options{};
    std::string parse_error;
    if (!ParseOptions(argc, argv, options, parse_error)) {
        std::fprintf(stderr, "gfx_ipc_echo_server: %s\n", parse_error.c_str());
        PrintUsage(stderr);
        return kExitUsage;
    }
    if (options.show_help) {
        PrintUsage(stdout);
        return kExitSuccess;
    }

    std::unique_ptr<GfxIpc::Channel> channel = GfxIpc::CreateChannel(options.name, true);
    if (channel == nullptr) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_server: CreateChannel(\"%s\", server) failed (invalid name, "
                     "or another server already owns that name)\n",
                     options.name.c_str());
        return kExitChannel;
    }

    std::printf("gfx_ipc_echo_server: name=%s frames=%u shared=%llu\n", options.name.c_str(),
                static_cast<unsigned>(options.frames),
                static_cast<unsigned long long>(options.expected_shared_size));
    std::fflush(stdout);

    // -----------------------------------------------------------------------------------------
    // Phase 1: echo requests back verbatim.
    // -----------------------------------------------------------------------------------------

    GfxIpc::FrameHeader header{};
    std::vector<u8> payload;

    u64 echoed_frames = 0;
    u64 echoed_bytes = 0;

    for (u32 frame = 0; frame < options.frames; ++frame) {
        if (!channel->Receive(header, payload)) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_server: Receive() failed after %u echoed frame(s)\n",
                         static_cast<unsigned>(frame));
            return kExitChannel;
        }
        if (header.method != kMethodEchoRequest) {
            std::fprintf(stderr, "gfx_ipc_echo_server: unexpected method %d at frame %u\n",
                         static_cast<int>(header.method), static_cast<unsigned>(frame));
            return kExitProtocol;
        }
        if (payload.size() < kEchoSequenceSize) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_server: frame %u is too small (%llu bytes, need at least "
                         "%llu)\n",
                         static_cast<unsigned>(frame),
                         static_cast<unsigned long long>(payload.size()),
                         static_cast<unsigned long long>(kEchoSequenceSize));
            return kExitProtocol;
        }

        const u64 sequence = LoadU64LE(payload.data());
        if (sequence != static_cast<u64>(frame)) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_server: frame %u carries sequence %llu (expected %llu)\n",
                         static_cast<unsigned>(frame), static_cast<unsigned long long>(sequence),
                         static_cast<unsigned long long>(frame));
            return kExitProtocol;
        }

        const GfxIpc::FrameHeader reply_header =
            GfxIpc::MakeFrameHeader(kMethodEchoReply, payload.size());
        if (!channel->Send(reply_header, payload)) {
            std::fprintf(stderr, "gfx_ipc_echo_server: Send() failed at frame %u\n",
                         static_cast<unsigned>(frame));
            return kExitChannel;
        }

        echoed_frames += 1;
        echoed_bytes += static_cast<u64>(payload.size());
    }

    std::printf("ECHO SERVER OK frames=%llu bytes=%llu\n",
                static_cast<unsigned long long>(echoed_frames),
                static_cast<unsigned long long>(echoed_bytes));
    std::fflush(stdout);

    // -----------------------------------------------------------------------------------------
    // Phase 2: shared memory. The client's handle frame precedes the offer data frame; Receive()
    // queues it and ReceiveHandle() pops it, so the ordering below is exactly the wire order.
    // -----------------------------------------------------------------------------------------

    if (!channel->Receive(header, payload)) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_server: Receive() failed while waiting for the shared-memory "
                     "offer\n");
        return kExitChannel;
    }
    if (header.method != kMethodSharedMemoryOffer) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_server: expected the shared-memory offer (0x%x), got method "
                     "%d\n",
                     static_cast<unsigned>(kMethodSharedMemoryOffer),
                     static_cast<int>(header.method));
        return kExitProtocol;
    }
    if (payload.size() != kOfferPayloadSize) {
        std::fprintf(stderr, "gfx_ipc_echo_server: malformed offer payload (%llu bytes)\n",
                     static_cast<unsigned long long>(payload.size()));
        return kExitProtocol;
    }

    const u64 expected_forward = LoadU64LE(payload.data());
    if (expected_forward != kForwardMagic) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_server: offer announces 0x%016llx, expected 0x%016llx\n",
                     static_cast<unsigned long long>(expected_forward),
                     static_cast<unsigned long long>(kForwardMagic));
        return kExitProtocol;
    }

    Common::BackingDescriptor descriptor{};
    if (!channel->ReceiveHandle(descriptor)) {
        std::fprintf(stderr, "gfx_ipc_echo_server: ReceiveHandle() failed\n");
        return kExitChannel;
    }

    std::unique_ptr<Common::HostMemory> imported =
        Common::HostMemory::ImportBacking(descriptor, descriptor.size);
    if (imported == nullptr) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_server: ImportBacking() failed for a %llu byte descriptor\n",
                     static_cast<unsigned long long>(descriptor.size));
        CloseImportedDescriptor(descriptor);
        return kExitSharedMemory;
    }

    if (options.expected_shared_size != 0 && descriptor.size < options.expected_shared_size) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_server: descriptor is %llu bytes, expected at least %llu\n",
                     static_cast<unsigned long long>(descriptor.size),
                     static_cast<unsigned long long>(options.expected_shared_size));
        return kExitSharedMemory;
    }

    u8* const backing = imported->BackingBasePointer();
    if (backing == nullptr) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_server: imported HostMemory exposes no backing base pointer\n");
        return kExitSharedMemory;
    }

    const u64 observed_forward = LoadU64LE(backing);
    if (observed_forward != expected_forward) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_server: shared backing holds 0x%016llx, the client announced "
                     "0x%016llx (the mapping is not shared)\n",
                     static_cast<unsigned long long>(observed_forward),
                     static_cast<unsigned long long>(expected_forward));
        return kExitSharedMemory;
    }
    std::printf("SHM FORWARD OK value=0x%016llx size=%llu\n",
                static_cast<unsigned long long>(observed_forward),
                static_cast<unsigned long long>(descriptor.size));
    std::fflush(stdout);

    // Reverse direction: write through the imported view. The client asserts that its own view
    // observes this write, which only holds for a genuinely shared mapping.
    StoreU64LE(backing, kReverseMagic);

    // Hand the same backing back to the client so that the server -> client handle transfer is
    // exercised as well. ExportBacking() returns a borrowed handle: SendHandle() duplicates it
    // into the peer, and this process keeps ownership of its own handle.
    bool reverse_handle_sent = false;
    const Common::BackingDescriptor export_descriptor = imported->ExportBacking();
    if (export_descriptor.native_handle != nullptr && export_descriptor.size != 0) {
        reverse_handle_sent = channel->SendHandle(export_descriptor);
        if (!reverse_handle_sent) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_server: warning: SendHandle() of the imported backing "
                         "failed; the client will verify the reverse direction through its own "
                         "view only\n");
        }
    } else {
        std::fprintf(stderr,
                     "gfx_ipc_echo_server: warning: the imported backing cannot be re-exported; "
                     "the client will verify the reverse direction through its own view only\n");
    }

    std::array<u8, kAckPayloadSize> ack{};
    StoreU64LE(ack.data(), observed_forward);
    StoreU64LE(ack.data() + sizeof(u64), kReverseMagic);
    StoreU32LE(ack.data() + 2 * sizeof(u64),
               reverse_handle_sent ? kAckFlagReverseHandle : static_cast<u32>(0));
    StoreU32LE(ack.data() + 2 * sizeof(u64) + sizeof(u32), static_cast<u32>(0));

    const GfxIpc::FrameHeader ack_header =
        GfxIpc::MakeFrameHeader(kMethodSharedMemoryAck, ack.size());
    if (!channel->Send(ack_header, ack)) {
        std::fprintf(stderr, "gfx_ipc_echo_server: Send() of the shared-memory ack failed\n");
        return kExitChannel;
    }

    std::printf("SHM REVERSE OK wrote=0x%016llx handle=%u\n",
                static_cast<unsigned long long>(kReverseMagic), reverse_handle_sent ? 1u : 0u);
    std::fflush(stdout);

    // -----------------------------------------------------------------------------------------
    // Phase 3: wait for the client's shutdown frame. This keeps the imported mapping alive until
    // the client has finished its own verification, and turns a client crash into a clean EOF
    // instead of a server that keeps running.
    // -----------------------------------------------------------------------------------------

    if (!channel->Receive(header, payload)) {
        std::fprintf(stderr, "gfx_ipc_echo_server: connection closed before the shutdown frame\n");
        return kExitChannel;
    }
    if (header.method != kMethodShutdown) {
        std::fprintf(stderr, "gfx_ipc_echo_server: expected shutdown (0x%x), got method %d\n",
                     static_cast<unsigned>(kMethodShutdown),
                     static_cast<int>(header.method));
        return kExitProtocol;
    }

    std::printf("GFX_IPC SERVER PASS\n");
    std::fflush(stdout);
    return kExitSuccess;
}
