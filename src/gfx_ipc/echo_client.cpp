// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// gfx_ipc_echo_client -- P3-C loopback peer (client side) for GfxIpc::Channel.
//
// The client connects to a running gfx_ipc_echo_server and drives the whole protocol:
//
//   1. Send --frames echo requests, one at a time. Every request payload is
//      [u64 sequence LE][--block bytes of deterministic pseudo random data derived from the
//      sequence]. After each send the matching reply is read back and compared byte for byte; the
//      first difference is reported with its offset and both values. The request/reply order is
//      strict so neither side can fill the pipe while waiting for the other.
//   2. Shared memory: create a HostMemory backing of --shared bytes, store 0xDEADBEEF at offset 0,
//      export the backing and send the handle with Channel::SendHandle(), then send the
//      shared-memory offer frame. The server imports the backing, reports what it read, writes
//      0xCAFEBABE and hands the backing back.
//   3. Verify: the ack carries the value the server observed, and this process checks that its own
//      view now reads 0xCAFEBABE. A copy instead of a shared mapping stays 0xDEADBEEF here and
//      fails. When the server could export the backing again, the reverse handle is imported and
//      checked through a second, independent mapping as well.
//   4. Send the shutdown frame so the server terminates cleanly, then print the final markers.
//
// Wire contract (keep in sync with echo_server.cpp; no shared header is used because the P3-C
// write scope only covers the two .cpp files):
//
//   method 0x1001  echo request   [u64 sequence LE][data block]
//   method 0x1002  echo reply     identical bytes
//   method 0x1003  shm offer      [u64 forward magic]; the backing handle travels out of band via
//                                 Channel::SendHandle() right before this frame
//   method 0x1004  shm ack        [u64 observed forward][u64 reverse magic][u32 flags][u32 pad]
//   method 0x1005  shutdown       empty payload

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
#include <span>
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
// Wire contract (keep in sync with echo_server.cpp).
// ---------------------------------------------------------------------------------------------

/// Application methods are positive; frame.h reserves -1 for out-of-band handle frames.
constexpr s32 kMethodEchoRequest = 0x1001;
constexpr s32 kMethodEchoReply = 0x1002;
constexpr s32 kMethodSharedMemoryOffer = 0x1003;
constexpr s32 kMethodSharedMemoryAck = 0x1004;
constexpr s32 kMethodShutdown = 0x1005;

/// Echo payload layout: u64 sequence number followed by the data block.
constexpr std::size_t kEchoSequenceSize = sizeof(u64);

/// Offer payload: the value written at offset 0 of the shared backing before sending the handle.
constexpr std::size_t kOfferPayloadSize = sizeof(u64);

/// Ack payload: observed_forward (u64), reverse magic (u64), flags (u32), reserved (u32).
constexpr std::size_t kAckPayloadSize = 2 * sizeof(u64) + 2 * sizeof(u32);
constexpr u32 kAckFlagReverseHandle = 1u << 0;

/// Magic values written at offset 0 of the shared backing, one per direction.
constexpr u64 kForwardMagic = 0xDEADBEEFull;
constexpr u64 kReverseMagic = 0xCAFEBABEull;

constexpr u32 kDefaultFrames = 10000;
constexpr u64 kMaxFrames = 1'000'000;
constexpr std::size_t kDefaultBlockSize = 1024u * 1024u;
constexpr u64 kMaxBlockSize = 32ull * 1024ull * 1024ull;
constexpr std::size_t kDefaultSharedSize = 2u * 1024u * 1024u;
constexpr u64 kMaxSharedSize = 256ull * 1024ull * 1024ull;
constexpr u64 kSharedAlignment = 4096;

constexpr int kExitSuccess = 0;
constexpr int kExitUsage = 1;
constexpr int kExitChannel = 2;
constexpr int kExitProtocol = 3;
constexpr int kExitEchoMismatch = 4;
constexpr int kExitSharedMemory = 5;

// ---------------------------------------------------------------------------------------------
// Little-endian helpers. The wire format is explicitly little-endian (see gfx_ipc/frame.h) and
// these stay independent of host alignment and of the wire structs.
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

u32 LoadU32LE(const u8* source) noexcept {
    u32 value = 0;
    for (std::size_t index = 0; index < sizeof(u32); ++index) {
        value |= static_cast<u32>(source[index]) << (8 * index);
    }
    return value;
}

// ---------------------------------------------------------------------------------------------
// Payload generation and comparison.
// ---------------------------------------------------------------------------------------------

/// Fills `block` with data that is fully determined by `sequence`, so the server can echo it and
/// this process can compare without keeping 10000 blocks around. splitmix64 is used because it is
/// fast enough to run over ten gigabytes of payload and needs no state beyond one word.
void FillDeterministicBlock(std::span<u8> block, u64 sequence) noexcept {
    u64 state = sequence * 0x9E3779B97F4A7C15ull + 0xD1B54A32D192ED03ull;
    for (std::size_t offset = 0; offset < block.size(); offset += sizeof(u64)) {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        const u64 value = state * 0x2545F4914F6CDD1Dull;

        const std::size_t remaining = block.size() - offset;
        const std::size_t chunk = remaining < sizeof(u64) ? remaining : sizeof(u64);
        for (std::size_t byte = 0; byte < chunk; ++byte) {
            block[offset + byte] = static_cast<u8>(value >> (8 * byte));
        }
    }
}

/// Returns true when both buffers are identical. On the first difference `difference` is set to
/// its offset; when the sizes differ it is set to the first offset that exists on only one side.
bool FindFirstDifference(std::span<const u8> expected, std::span<const u8> actual,
                         std::size_t& difference) noexcept {
    if (expected.size() != actual.size()) {
        difference = expected.size() < actual.size() ? expected.size() : actual.size();
        return false;
    }

    for (std::size_t index = 0; index < expected.size(); ++index) {
        if (expected[index] != actual[index]) {
            difference = index;
            return false;
        }
    }

    difference = 0;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Command line.
// ---------------------------------------------------------------------------------------------

struct Options {
    std::string name{"suyu_gfx_echo"};
    u32 frames{kDefaultFrames};
    std::size_t block_size{kDefaultBlockSize};
    std::size_t shared_size{kDefaultSharedSize};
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
                 "usage: gfx_ipc_echo_client [options]\n"
                 "\n"
                 "  --name <name>     channel name, [A-Za-z0-9_.-]{1,64} (default: suyu_gfx_echo)\n"
                 "  --frames <n>      echo frames to send and verify (default: 10000)\n"
                 "  --block <bytes>   size of each frame's data block (default: 1048576)\n"
                 "  --shared <bytes>  size of the HostMemory backing to share, page aligned\n"
                 "                    (default: 2097152)\n"
                 "  --help            show this message\n"
                 "\n"
                 "Start gfx_ipc_echo_server first; both sides must agree on --name, --frames and\n"
                 "--shared.\n");
}

bool ParseOptions(int argc, char** argv, Options& options, std::string& error) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};

        if (argument == "--help" || argument == "-h") {
            options.show_help = true;
            return true;
        }

        if (argument != "--name" && argument != "--frames" && argument != "--block" &&
            argument != "--shared") {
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

        if (argument == "--block") {
            u64 block_bytes = 0;
            if (!ParseU64(value, block_bytes) || block_bytes == 0 || block_bytes > kMaxBlockSize) {
                error = "--block expects a size in [1, 33554432]";
                return false;
            }
            options.block_size = static_cast<std::size_t>(block_bytes);
            continue;
        }

        // --shared
        u64 shared_bytes = 0;
        if (!ParseU64(value, shared_bytes) || shared_bytes == 0 || shared_bytes > kMaxSharedSize ||
            shared_bytes % kSharedAlignment != 0) {
            error = "--shared expects a page aligned size in [4096, 268435456]";
            return false;
        }
        options.shared_size = static_cast<std::size_t>(shared_bytes);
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
        std::fprintf(stderr, "gfx_ipc_echo_client: %s\n", parse_error.c_str());
        PrintUsage(stderr);
        return kExitUsage;
    }
    if (options.show_help) {
        PrintUsage(stdout);
        return kExitSuccess;
    }

    std::unique_ptr<GfxIpc::Channel> channel = GfxIpc::CreateChannel(options.name, false);
    if (channel == nullptr) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_client: CreateChannel(\"%s\", client) failed (is the server "
                     "running, and does --name match?)\n",
                     options.name.c_str());
        return kExitChannel;
    }

    std::printf("gfx_ipc_echo_client: name=%s frames=%u block=%llu shared=%llu\n",
                options.name.c_str(), static_cast<unsigned>(options.frames),
                static_cast<unsigned long long>(options.block_size),
                static_cast<unsigned long long>(options.shared_size));
    std::fflush(stdout);

    // -----------------------------------------------------------------------------------------
    // Phase 1: send, receive, compare. Strict lockstep: one frame in flight at a time, so the
    // 64 KiB pipe buffer can never deadlock against the server's replies.
    // -----------------------------------------------------------------------------------------

    const std::size_t payload_size = kEchoSequenceSize + options.block_size;
    std::vector<u8> payload(payload_size);
    std::vector<u8> reply;

    u64 echoed_bytes = 0;

    for (u32 frame = 0; frame < options.frames; ++frame) {
        StoreU64LE(payload.data(), static_cast<u64>(frame));
        FillDeterministicBlock(
            std::span<u8>{payload.data() + kEchoSequenceSize, options.block_size},
            static_cast<u64>(frame));

        const GfxIpc::FrameHeader header =
            GfxIpc::MakeFrameHeader(kMethodEchoRequest, payload.size());
        if (!channel->Send(header, payload)) {
            std::fprintf(stderr, "gfx_ipc_echo_client: Send() failed at frame %u\n",
                         static_cast<unsigned>(frame));
            return kExitChannel;
        }

        GfxIpc::FrameHeader reply_header{};
        if (!channel->Receive(reply_header, reply)) {
            std::fprintf(stderr, "gfx_ipc_echo_client: Receive() failed at frame %u\n",
                         static_cast<unsigned>(frame));
            return kExitChannel;
        }
        if (reply_header.method != kMethodEchoReply) {
            std::fprintf(stderr, "gfx_ipc_echo_client: frame %u: expected echo reply (0x%x), got "
                                 "method %d\n",
                         static_cast<unsigned>(frame),
                         static_cast<unsigned>(kMethodEchoReply),
                         static_cast<int>(reply_header.method));
            return kExitProtocol;
        }
        if (reply.size() != payload.size()) {
            std::fprintf(stderr, "gfx_ipc_echo_client: frame %u: echoed %llu bytes, sent %llu\n",
                         static_cast<unsigned>(frame),
                         static_cast<unsigned long long>(reply.size()),
                         static_cast<unsigned long long>(payload.size()));
            return kExitEchoMismatch;
        }

        const u64 reply_sequence = LoadU64LE(reply.data());
        if (reply_sequence != static_cast<u64>(frame)) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_client: frame %u: echoed sequence is %llu, expected %llu\n",
                         static_cast<unsigned>(frame),
                         static_cast<unsigned long long>(reply_sequence),
                         static_cast<unsigned long long>(frame));
            return kExitEchoMismatch;
        }

        std::size_t difference = 0;
        if (!FindFirstDifference(payload, reply, difference)) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_client: echo mismatch at frame %u, first difference at "
                         "offset %llu (sent 0x%02x, received 0x%02x)\n",
                         static_cast<unsigned>(frame),
                         static_cast<unsigned long long>(difference),
                         static_cast<unsigned>(payload[difference]),
                         static_cast<unsigned>(reply[difference]));
            return kExitEchoMismatch;
        }

        echoed_bytes += static_cast<u64>(payload.size());
    }

    std::printf("ECHO OK frames=%u bytes=%llu\n", static_cast<unsigned>(options.frames),
                static_cast<unsigned long long>(echoed_bytes));
    std::fflush(stdout);

    // -----------------------------------------------------------------------------------------
    // Phase 2: share the backing. The handle is sent first, then the offer data frame; the server
    // sees exactly that order because Receive() consumes handle frames transparently.
    // -----------------------------------------------------------------------------------------

    std::unique_ptr<Common::HostMemory> shared =
        std::make_unique<Common::HostMemory>(options.shared_size, options.shared_size);

    u8* const backing = shared->BackingBasePointer();
    if (backing == nullptr) {
        std::fprintf(stderr, "gfx_ipc_echo_client: HostMemory has no backing base pointer\n");
        return kExitSharedMemory;
    }
    StoreU64LE(backing, kForwardMagic);

    const Common::BackingDescriptor export_descriptor = shared->ExportBacking();
    if (export_descriptor.native_handle == nullptr || export_descriptor.size == 0) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_client: HostMemory::ExportBacking() returned an empty "
                     "descriptor; this platform has no shareable backing store\n");
        return kExitSharedMemory;
    }
    if (!channel->SendHandle(export_descriptor)) {
        std::fprintf(stderr, "gfx_ipc_echo_client: SendHandle() failed\n");
        return kExitChannel;
    }

    std::array<u8, kOfferPayloadSize> offer{};
    StoreU64LE(offer.data(), kForwardMagic);
    const GfxIpc::FrameHeader offer_header =
        GfxIpc::MakeFrameHeader(kMethodSharedMemoryOffer, offer.size());
    if (!channel->Send(offer_header, offer)) {
        std::fprintf(stderr, "gfx_ipc_echo_client: Send() of the shared-memory offer failed\n");
        return kExitChannel;
    }

    // -----------------------------------------------------------------------------------------
    // Phase 3: verify the shared mapping in both directions.
    // -----------------------------------------------------------------------------------------

    GfxIpc::FrameHeader ack_header{};
    std::vector<u8> ack;
    if (!channel->Receive(ack_header, ack)) {
        std::fprintf(stderr, "gfx_ipc_echo_client: Receive() of the shared-memory ack failed\n");
        return kExitChannel;
    }
    if (ack_header.method != kMethodSharedMemoryAck) {
        std::fprintf(stderr, "gfx_ipc_echo_client: expected the shared-memory ack (0x%x), got "
                             "method %d\n",
                     static_cast<unsigned>(kMethodSharedMemoryAck),
                     static_cast<int>(ack_header.method));
        return kExitProtocol;
    }
    if (ack.size() != kAckPayloadSize) {
        std::fprintf(stderr, "gfx_ipc_echo_client: malformed ack payload (%llu bytes)\n",
                     static_cast<unsigned long long>(ack.size()));
        return kExitProtocol;
    }

    const u64 observed_forward = LoadU64LE(ack.data());
    const u64 server_magic = LoadU64LE(ack.data() + sizeof(u64));
    const u32 flags = LoadU32LE(ack.data() + 2 * sizeof(u64));

    if (observed_forward != kForwardMagic) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_client: the server read 0x%016llx from the shared backing, "
                     "expected 0x%016llx\n",
                     static_cast<unsigned long long>(observed_forward),
                     static_cast<unsigned long long>(kForwardMagic));
        return kExitSharedMemory;
    }
    if (server_magic != kReverseMagic) {
        std::fprintf(stderr, "gfx_ipc_echo_client: the server reported writing 0x%016llx, "
                             "expected 0x%016llx\n",
                     static_cast<unsigned long long>(server_magic),
                     static_cast<unsigned long long>(kReverseMagic));
        return kExitSharedMemory;
    }
    std::printf("SHM FORWARD OK value=0x%016llx server-observed\n",
                static_cast<unsigned long long>(observed_forward));
    std::fflush(stdout);

    // The server wrote 0xCAFEBABE after importing the same backing. Seeing it through our own
    // view is the actual proof that the pages are shared rather than copied.
    const u64 local_value = LoadU64LE(backing);
    if (local_value != kReverseMagic) {
        std::fprintf(stderr,
                     "gfx_ipc_echo_client: own view holds 0x%016llx, expected the server's "
                     "0x%016llx (the backing is not shared)\n",
                     static_cast<unsigned long long>(local_value),
                     static_cast<unsigned long long>(kReverseMagic));
        return kExitSharedMemory;
    }

    const char* via = "own-view";
    if ((flags & kAckFlagReverseHandle) != 0) {
        // The server sent its imported backing back through SendHandle(). Receive() already
        // queued that handle frame while waiting for the ack, so ReceiveHandle() returns
        // immediately.
        Common::BackingDescriptor reverse_descriptor{};
        if (!channel->ReceiveHandle(reverse_descriptor)) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_client: the server announced a reverse handle but "
                         "ReceiveHandle() failed\n");
            return kExitChannel;
        }

        std::unique_ptr<Common::HostMemory> reverse =
            Common::HostMemory::ImportBacking(reverse_descriptor, reverse_descriptor.size);
        if (reverse == nullptr) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_client: ImportBacking() failed for the reverse handle "
                         "(%llu bytes)\n",
                         static_cast<unsigned long long>(reverse_descriptor.size));
            CloseImportedDescriptor(reverse_descriptor);
            return kExitSharedMemory;
        }

        const u8* const reverse_backing = reverse->BackingBasePointer();
        if (reverse_backing == nullptr) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_client: the reverse HostMemory exposes no backing base "
                         "pointer\n");
            return kExitSharedMemory;
        }

        const u64 reverse_value = LoadU64LE(reverse_backing);
        if (reverse_value != kReverseMagic) {
            std::fprintf(stderr,
                         "gfx_ipc_echo_client: the reverse mapping holds 0x%016llx, expected "
                         "0x%016llx\n",
                         static_cast<unsigned long long>(reverse_value),
                         static_cast<unsigned long long>(kReverseMagic));
            return kExitSharedMemory;
        }

        via = "handle";
    }

    std::printf("SHM REVERSE OK value=0x%016llx via=%s\n",
                static_cast<unsigned long long>(local_value), via);
    std::fflush(stdout);

    // -----------------------------------------------------------------------------------------
    // Phase 4: tell the server to stop. The server replies with nothing; it just exits.
    // -----------------------------------------------------------------------------------------

    const GfxIpc::FrameHeader shutdown_header =
        GfxIpc::MakeFrameHeader(kMethodShutdown, 0);
    if (!channel->Send(shutdown_header, std::span<const u8>{})) {
        std::fprintf(stderr, "gfx_ipc_echo_client: Send() of the shutdown frame failed\n");
        return kExitChannel;
    }

    std::printf("GFX_IPC CLIENT PASS\n");
    std::fflush(stdout);
    return kExitSuccess;
}
