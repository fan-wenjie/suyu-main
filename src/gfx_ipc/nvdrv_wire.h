// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// P5 nvdrv ioctl wire contract between the emulator backend and the gfx process.
//
// The 8-byte frame header (method, size) comes from gfx_ipc/frame.h and is shared with the P4
// control methods. This header only defines the payloads that follow it:
//
//   method 2000  Ioctl1: [token u32][command u32][in_size u32][out_size u32][input bytes]
//   method 2001  Ioctl2: [token u32][command u32][in_size u32][out_size u32][inline_in_size u32]
//                        [input bytes][inline input bytes]
//   method 2002  Ioctl3: [token u32][command u32][in_size u32][out_size u32][inline_out_size u32]
//                        [input bytes]
//   method 3000  EventSignal: [event_id u32]
//
// A response to 2000/2001/2002 reuses the request's method number and carries:
//
//   [result s32][out_size u32][output bytes]
//
// `out_size` is the total number of bytes that follow the count. For Ioctl3 the response body is
// the primary output buffer immediately followed by the inline output buffer, so the backend
// splits it at its own `output.size()`. The frontend never invents a different split: it is told
// both sizes by the request.
//
// All integers are little-endian. frame.h already refuses to compile on a big-endian host, so the
// fixed-size structures below can be copied with memcpy just like the P4 PODs.
//
// The structures mirror the private ioctl parameter structures in core/hle/service/nvdrv. They are
// duplicated instead of included so that suyu_gfx does not have to pull `Core::System` and the
// kernel headers through nvdevice.h. Every layout is pinned by a static_assert below; when a
// device structure changes, the two sides fail to compile instead of silently disagreeing.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>

#include "common/common_types.h"
#include "gfx_ipc/frame.h"

namespace GfxIpc::Nvdrv {

// ---------------------------------------------------------------------------------------------
// Method numbers.
// ---------------------------------------------------------------------------------------------

inline constexpr s32 kMethodIoctl1 = 2000;
inline constexpr s32 kMethodIoctl2 = 2001;
inline constexpr s32 kMethodIoctl3 = 2002;
inline constexpr s32 kMethodEventSignal = 3000;

/// Largest native ioctl buffer this protocol is willing to carry. The frame limit still applies on
/// top of this; keeping the check here documents the intended bound to both sides.
inline constexpr u32 kMaxIoctlBufferSize = kMaxFramePayloadSize;

inline constexpr std::size_t kIoctlRequestHeaderSize1 = 16;
inline constexpr std::size_t kIoctlRequestHeaderSize2 = 20;
inline constexpr std::size_t kIoctlRequestHeaderSize3 = 20;
inline constexpr std::size_t kIoctlResponseHeaderSize = 8;
inline constexpr std::size_t kEventSignalPayloadSize = 4;

[[nodiscard]] constexpr std::size_t IoctlRequestHeaderSize(s32 method) noexcept {
    if (method == kMethodIoctl1) {
        return kIoctlRequestHeaderSize1;
    }
    if (method == kMethodIoctl2) {
        return kIoctlRequestHeaderSize2;
    }
    if (method == kMethodIoctl3) {
        return kIoctlRequestHeaderSize3;
    }
    return 0;
}

[[nodiscard]] constexpr bool IsIoctlMethod(s32 method) noexcept {
    return method == kMethodIoctl1 || method == kMethodIoctl2 || method == kMethodIoctl3;
}

// ---------------------------------------------------------------------------------------------
// Device tokens.
//
// The backend owns the guest-visible DeviceFD allocator and maps every DeviceFD to a token that
// names a frontend device. The token is deliberately self-describing, because P5 intentionally has
// no Open/Close wire method: the frontend creates the device state lazily on the first ioctl that
// mentions the token.
//
//   bits 31..24  DeviceKind
//   bits 23..0   per-kind instance counter chosen by the backend
//
// The instance is not the guest fd. The two sides may number their fds independently; the backend
// keeps device_fd -> token and the frontend only ever sees the token.
// ---------------------------------------------------------------------------------------------

enum class DeviceKind : u32 {
    Invalid = 0,
    AsGpu = 1,
    Gpu = 2,
    CtrlGpu = 3,
    NvMap = 4,
    Disp = 5,
    Ctrl = 6,
    NvDec = 7,
    NvJpg = 8,
    Vic = 9,
};

inline constexpr u32 kDeviceKindShift = 24;
inline constexpr u32 kDeviceInstanceMask = (1u << kDeviceKindShift) - 1u;

[[nodiscard]] constexpr u32 MakeDeviceToken(DeviceKind kind, u32 instance) noexcept {
    return (static_cast<u32>(kind) << kDeviceKindShift) | (instance & kDeviceInstanceMask);
}

[[nodiscard]] constexpr DeviceKind DecodeDeviceKind(u32 token) noexcept {
    return static_cast<DeviceKind>(token >> kDeviceKindShift);
}

[[nodiscard]] constexpr u32 DecodeDeviceInstance(u32 token) noexcept {
    return token & kDeviceInstanceMask;
}

[[nodiscard]] constexpr bool IsValidDeviceToken(u32 token) noexcept {
    const DeviceKind kind = DecodeDeviceKind(token);
    return kind >= DeviceKind::AsGpu && kind <= DeviceKind::Vic;
}

// ---------------------------------------------------------------------------------------------
// Byte helpers. The wire is little-endian and the build is little-endian (frame.h asserts it), so
// these exist mostly to keep explicit offsets out of the call sites.
// ---------------------------------------------------------------------------------------------

[[nodiscard]] inline u32 LoadU32LE(std::span<const u8> source) noexcept {
    return static_cast<u32>(source[0]) | (static_cast<u32>(source[1]) << 8) |
           (static_cast<u32>(source[2]) << 16) | (static_cast<u32>(source[3]) << 24);
}

[[nodiscard]] inline u64 LoadU64LE(std::span<const u8> source) noexcept {
    return static_cast<u64>(LoadU32LE(source.first(4))) |
           (static_cast<u64>(LoadU32LE(source.subspan(4, 4))) << 32);
}

/// Copies a fixed-size structure out of an ioctl buffer.
///
/// A short buffer yields a zero-padded value instead of failing: the in-process ioctl wrapper
/// (ioctl_serialization.h, WrapGeneric) has exactly that behaviour, and ioctls submitted with a
/// truncated input are common enough that changing it in the split path would change behaviour.
template <typename T>
[[nodiscard]] T ReadFixed(std::span<const u8> source) noexcept {
    static_assert(std::is_trivially_copyable_v<T>,
                  "ReadFixed requires a trivially copyable wire structure");
    T value{};
    const std::size_t count = (std::min)(source.size(), sizeof(T));
    if (count != 0) {
        std::memcpy(&value, source.data(), count);
    }
    return value;
}

/// Copies a fixed-size structure into an output buffer, truncating if the guest supplied a smaller
/// buffer. Matches the in-process wrapper's `(std::min)(output.size(), sizeof(FixedArg))` copy.
template <typename T>
void WriteFixed(std::span<u8> destination, const T& value) noexcept {
    static_assert(std::is_trivially_copyable_v<T>,
                  "WriteFixed requires a trivially copyable wire structure");
    const std::size_t count = (std::min)(destination.size(), sizeof(T));
    if (count != 0) {
        std::memcpy(destination.data(), &value, count);
    }
}

// ---------------------------------------------------------------------------------------------
// Request / response views.
// ---------------------------------------------------------------------------------------------

/// A validated view of an ioctl request payload. The spans point into the caller's buffer.
struct IoctlRequest {
    s32 method{};
    u32 fd_token{};
    u32 command{};
    u32 out_size{};
    u32 inline_out_size{};
    std::span<const u8> input{};
    std::span<const u8> inline_input{};
};

/// Parses and validates one 2000/2001/2002 payload.
///
/// Returns std::nullopt when the payload is truncated, the declared sizes do not add up exactly to
/// the payload, or the method is not an ioctl method. Trailing bytes are rejected so that a
/// desynchronised peer is detected here rather than in an ioctl handler.
[[nodiscard]] inline std::optional<IoctlRequest> ParseIoctlRequest(s32 method,
                                                                  std::span<const u8> payload) noexcept {
    const std::size_t header_size = IoctlRequestHeaderSize(method);
    if (header_size == 0 || payload.size() < header_size) {
        return std::nullopt;
    }

    IoctlRequest request{};
    request.method = method;
    request.fd_token = LoadU32LE(payload.subspan(0, sizeof(u32)));
    request.command = LoadU32LE(payload.subspan(4, sizeof(u32)));
    const u32 in_size = LoadU32LE(payload.subspan(8, sizeof(u32)));
    request.out_size = LoadU32LE(payload.subspan(12, sizeof(u32)));

    u32 inline_size = 0;
    if (header_size == kIoctlRequestHeaderSize2) {
        inline_size = LoadU32LE(payload.subspan(16, sizeof(u32)));
    }

    const std::size_t available = payload.size() - header_size;
    if (method == kMethodIoctl1) {
        if (static_cast<std::size_t>(in_size) != available) {
            return std::nullopt;
        }
        request.input = payload.subspan(header_size, in_size);
        return request;
    }

    if (method == kMethodIoctl2) {
        if (static_cast<std::size_t>(in_size) > available ||
            static_cast<std::size_t>(inline_size) > available - in_size ||
            static_cast<std::size_t>(in_size) + inline_size != available) {
            return std::nullopt;
        }
        request.input = payload.subspan(header_size, in_size);
        request.inline_input = payload.subspan(header_size + in_size, inline_size);
        return request;
    }

    // Ioctl3: the inline size describes an output buffer, so no inline bytes follow the input.
    if (static_cast<std::size_t>(in_size) != available) {
        return std::nullopt;
    }
    request.inline_out_size = inline_size;
    request.input = payload.subspan(header_size, in_size);
    return request;
}

/// A validated view of a 2000/2001/2002 response payload.
struct IoctlResponse {
    s32 result{};
    std::span<const u8> output{};
};

[[nodiscard]] inline std::optional<IoctlResponse> ParseIoctlResponse(
    std::span<const u8> payload, std::size_t expected_output_size) noexcept {
    if (payload.size() < kIoctlResponseHeaderSize) {
        return std::nullopt;
    }

    const u32 result = LoadU32LE(payload.subspan(0, sizeof(u32)));
    const u32 out_size = LoadU32LE(payload.subspan(4, sizeof(u32)));
    if (static_cast<std::size_t>(out_size) != expected_output_size ||
        payload.size() != kIoctlResponseHeaderSize + static_cast<std::size_t>(out_size)) {
        return std::nullopt;
    }

    IoctlResponse response{};
    response.result = static_cast<s32>(result);
    response.output = payload.subspan(kIoctlResponseHeaderSize, out_size);
    return response;
}

// ---------------------------------------------------------------------------------------------
// Wire structures. Layouts mirror the definitions in src/core/hle/service/nvdrv/devices.
// ---------------------------------------------------------------------------------------------

/// nvhost_ctrl_gpu "GPU characteristics" payload. Mirrors IoctlGpuCharacteristics (160 bytes).
struct GpuCharacteristics {
    u32 arch{};
    u32 impl{};
    u32 rev{};
    u32 num_gpc{};
    u64 l2_cache_size{};
    u64 on_board_video_memory_size{};
    u32 num_tpc_per_gpc{};
    u32 bus_type{};
    u32 big_page_size{};
    u32 compression_page_size{};
    u32 pde_coverage_bit_count{};
    u32 available_big_page_sizes{};
    u32 gpc_mask{};
    u32 sm_arch_sm_version{};
    u32 sm_arch_spa_version{};
    u32 sm_arch_warp_count{};
    u32 gpu_va_bit_count{};
    u32 reserved{};
    u64 flags{};
    u32 twod_class{};
    u32 threed_class{};
    u32 compute_class{};
    u32 gpfifo_class{};
    u32 inline_to_memory_class{};
    u32 dma_copy_class{};
    u32 max_fbps_count{};
    u32 fbp_en_mask{};
    u32 max_ltc_per_fbp{};
    u32 max_lts_per_ltc{};
    u32 max_tex_per_tpc{};
    u32 max_gpc_count{};
    u32 rop_l2_en_mask_0{};
    u32 rop_l2_en_mask_1{};
    u64 chipname{};
    u64 gr_compbit_store_base_hw{};
};
static_assert(sizeof(GpuCharacteristics) == 160,
              "GpuCharacteristics must match IoctlGpuCharacteristics");
static_assert(offsetof(GpuCharacteristics, l2_cache_size) == 16);
static_assert(offsetof(GpuCharacteristics, flags) == 80);
static_assert(offsetof(GpuCharacteristics, chipname) == 144);
static_assert(offsetof(GpuCharacteristics, gr_compbit_store_base_hw) == 152);

/// IoctlCharacteristics: the two buffer descriptors followed by the characteristics themselves.
struct GpuCharacteristicsArgs {
    u64 gpu_characteristics_buf_size{};
    u64 gpu_characteristics_buf_addr{};
    GpuCharacteristics gc{};
};
static_assert(sizeof(GpuCharacteristicsArgs) == 176);

struct GpuGetTpcMasksArgs {
    u32 mask_buffer_size{};
    u32 pad0{};
    u64 mask_buffer_address{};
    u32 tcp_mask{};
    u32 pad1{};
};
static_assert(sizeof(GpuGetTpcMasksArgs) == 24);

struct GpuActiveSlotMask {
    u32 slot{};
    u32 mask{};
};
static_assert(sizeof(GpuActiveSlotMask) == 8);

struct ZcullGetCtxSize {
    u32 size{};
};
static_assert(sizeof(ZcullGetCtxSize) == 4);

struct NvgpuZcullGetInfoArgs {
    u32 width_align_pixels{};
    u32 height_align_pixels{};
    u32 pixel_squares_by_aliquots{};
    u32 aliquot_total{};
    u32 region_byte_multiplier{};
    u32 region_header_size{};
    u32 subregion_header_size{};
    u32 subregion_width_align_pixels{};
    u32 subregion_height_align_pixels{};
    u32 subregion_count{};
};
static_assert(sizeof(NvgpuZcullGetInfoArgs) == 40);

struct ZbcSetTable {
    std::array<u32, 4> color_ds{};
    std::array<u32, 4> color_l2{};
    u32 depth{};
    u32 format{};
    u32 type{};
};
static_assert(sizeof(ZbcSetTable) == 44);

struct ZbcQueryTable {
    std::array<u32, 4> color_ds{};
    std::array<u32, 4> color_l2{};
    u32 depth{};
    u32 ref_cnt{};
    u32 format{};
    u32 type{};
    u32 index_size{};
};
static_assert(sizeof(ZbcQueryTable) == 52);

struct FlushL2 {
    u32 flush{};
    u32 reserved{};
};
static_assert(sizeof(FlushL2) == 8);

struct GetGpuTime {
    u64 gpu_time{};
    u32 pad0{};
    u32 pad1{};
};
static_assert(sizeof(GetGpuTime) == 16);

struct GetWaitbase {
    u32 unknown{};
    u32 value{};
};
static_assert(sizeof(GetWaitbase) == 8);

struct ClientData {
    u64 data{};
};
static_assert(sizeof(ClientData) == 8);

struct SetNvmapFD {
    s32 fd{};
};
static_assert(sizeof(SetNvmapFD) == 4);

struct ChannelSetTimeout {
    u32 timeout{};
};
static_assert(sizeof(ChannelSetTimeout) == 4);

struct SetTimeslice {
    u32 timeslice{};
};
static_assert(sizeof(SetTimeslice) == 4);

struct ChannelSetPriority {
    u32 priority{};
};
static_assert(sizeof(ChannelSetPriority) == 4);

struct AllocObjectContext {
    u32 class_num{};
    u32 flags{};
    u64 obj_id{};
};
static_assert(sizeof(AllocObjectContext) == 16);

struct ZcullBind {
    u64 gpu_va{};
    u32 mode{};
    u32 pad{};
};
static_assert(sizeof(ZcullBind) == 16);

struct SetErrorNotifier {
    u64 offset{};
    u64 size{};
    u32 mem{};
    u32 pad{};
};
static_assert(sizeof(SetErrorNotifier) == 24);

struct BindChannel {
    s32 fd{};
};
static_assert(sizeof(BindChannel) == 4);

// ---------------------------------------------------------------------------------------------
// P5-B2: nvmap command ids and parameter structures.
//
// nvmap is `Ioctl1` only, group 0x1. The structures mirror
// src/core/hle/service/nvdrv/devices/nvmap.h; keeping the group/cmd constants here means the
// backend and the frontend agree on which (group, cmd) pair carries a guest VA without either
// side including the device headers (which pull Core::System).
// ---------------------------------------------------------------------------------------------

inline constexpr u32 kNvmapGroup = 0x1;

inline constexpr u32 kNvmapCmdCreate = 0x1;
inline constexpr u32 kNvmapCmdFromId = 0x3;
inline constexpr u32 kNvmapCmdAlloc = 0x4;
inline constexpr u32 kNvmapCmdFree = 0x5;
inline constexpr u32 kNvmapCmdParam = 0x9;
inline constexpr u32 kNvmapCmdGetId = 0xe;

/// Mirrors nvmap::HandleParameterType.
enum class NvmapHandleParam : u32 {
    Size = 1,
    Alignment = 2,
    Base = 3,
    Heap = 4,
    Kind = 5,
    IsSharedMemMapped = 6,
};

/// Mirrors nvmap::IocCreateParams (input: size, output: handle).
struct NvmapIocCreate {
    u32 size{};
    u32 handle{};
};
static_assert(sizeof(NvmapIocCreate) == 8);

/// Mirrors nvmap::IocFromIdParams (input: id, output: handle).
struct NvmapIocFromId {
    u32 id{};
    u32 handle{};
};
static_assert(sizeof(NvmapIocFromId) == 8);

/// Mirrors nvmap::IocAllocParams. `address` is a *guest virtual address*: it is the one nvmap
/// field that needs the backend's page tables. The backend appends a translation appendix (see
/// below) immediately after this structure; the frontend must never trust `address` by itself.
struct NvmapIocAlloc {
    u32 handle{};
    u32 heap_mask{};
    u32 flags{};
    u32 align{};
    u8 kind{};
    u8 reserved[7]{};
    u64 address{};
};
static_assert(sizeof(NvmapIocAlloc) == 32);
static_assert(offsetof(NvmapIocAlloc, kind) == 16);
static_assert(offsetof(NvmapIocAlloc, address) == 24);

/// Mirrors nvmap::IocFreeParams (input: handle, output: address/size/flags of the freed handle).
struct NvmapIocFree {
    u32 handle{};
    u32 reserved{};
    u64 address{};
    u32 size{};
    u32 flags{};
};
static_assert(sizeof(NvmapIocFree) == 24);

/// Mirrors nvmap::IocParamParams.
struct NvmapIocParam {
    u32 handle{};
    u32 param{};
    u32 result{};
};
static_assert(sizeof(NvmapIocParam) == 12);

/// Mirrors nvmap::IocGetIdParams (input: handle, output: id). Handles and ids are 1:1 in this
/// tree, exactly like the in-process NvMap, so the frontend can echo the handle.
struct NvmapIocGetId {
    u32 id{};
    u32 handle{};
};
static_assert(sizeof(NvmapIocGetId) == 8);

// ---------------------------------------------------------------------------------------------
// P5-B3: nvhost-as-gpu (group 'A') parameter structures.
//
// None of these carry a guest VA: `va_range_*`, `offset` and the MapBufferEx mapping address are
// GPUVAddrs, resolved through the frontend's GMMU. The one handle-shaped field (MapBufferEx's
// `handle`) is an nvmap handle id, which the frontend already owns after B2.
// ---------------------------------------------------------------------------------------------

inline constexpr u32 kNvhostAsGpuGroup = 'A';
inline constexpr u32 kNvhostAsGpuCmdBindChannel = 0x1;
inline constexpr u32 kNvhostAsGpuCmdAllocateSpace = 0x2;
inline constexpr u32 kNvhostAsGpuCmdFreeSpace = 0x3;
inline constexpr u32 kNvhostAsGpuCmdUnmapBuffer = 0x5;
inline constexpr u32 kNvhostAsGpuCmdMapBufferEx = 0x6;
inline constexpr u32 kNvhostAsGpuCmdGetVaRegions = 0x8;
inline constexpr u32 kNvhostAsGpuCmdAllocAsEx = 0x9;
inline constexpr u32 kNvhostAsGpuCmdRemap = 0x14;

/// Mirrors nvhost_as_gpu::MappingFlags (a u32 enum with the usual flag semantics).
inline constexpr u32 kMappingFlagFixed = 1u << 0;
inline constexpr u32 kMappingFlagSparse = 1u << 1;
inline constexpr u32 kMappingFlagRemap = 1u << 8;

/// Mirrors nvhost_as_gpu::IoctlAllocAsEx (40 bytes). Note the field order: start, end, split.
struct AsGpuAllocAsEx {
    u32 flags{};
    s32 as_fd{};
    u32 big_page_size{};
    u32 reserved{};
    u64 va_range_start{};
    u64 va_range_end{};
    u64 va_range_split{};
};
static_assert(sizeof(AsGpuAllocAsEx) == 40);

/// Mirrors nvhost_as_gpu::IoctlAllocSpace. `offset` doubles as the requested alignment when the
/// Fixed flag is clear.
struct AsGpuAllocSpace {
    u32 pages{};
    u32 page_size{};
    u32 flags{};
    u32 reserved{};
    u64 offset{};
};
static_assert(sizeof(AsGpuAllocSpace) == 24);

/// Mirrors nvhost_as_gpu::IoctlFreeSpace.
struct AsGpuFreeSpace {
    u64 offset{};
    u32 pages{};
    u32 page_size{};
};
static_assert(sizeof(AsGpuFreeSpace) == 16);

/// Mirrors nvhost_as_gpu::IoctlRemapEntry.
struct AsGpuRemapEntry {
    u16 flags{};
    u16 kind{};
    u32 handle{};
    u32 handle_offset_big_pages{};
    u32 as_offset_big_pages{};
    u32 big_pages{};
};
static_assert(sizeof(AsGpuRemapEntry) == 20);

/// Mirrors nvhost_as_gpu::IoctlMapBufferEx.
struct AsGpuMapBufferEx {
    u32 flags{};
    u32 kind{};
    u32 handle{};
    u32 page_size{};
    s64 buffer_offset{};
    u64 mapping_size{};
    s64 offset{};
};
static_assert(sizeof(AsGpuMapBufferEx) == 40);

/// Mirrors nvhost_as_gpu::IoctlUnmapBuffer.
struct AsGpuUnmapBuffer {
    s64 offset{};
};
static_assert(sizeof(AsGpuUnmapBuffer) == 8);

/// Mirrors nvhost_as_gpu::VaRegion (0x18 bytes).
struct AsGpuVaRegion {
    u64 offset{};
    u32 page_size{};
    u32 reserved{};
    u64 pages{};
};
static_assert(sizeof(AsGpuVaRegion) == 24);

/// Mirrors nvhost_as_gpu::IoctlGetVaRegions (0x10 bytes of header plus two regions).
struct AsGpuGetVaRegions {
    u64 buf_addr{};
    u32 buf_size{};
    u32 reserved{};
    std::array<AsGpuVaRegion, 2> regions{};
};
static_assert(sizeof(AsGpuGetVaRegions) == 64);

// ---------------------------------------------------------------------------------------------
// P5-B4: nvhost-gpu submission (group 'H') and nvhost-ctrl events (group 0x0).
// ---------------------------------------------------------------------------------------------

inline constexpr u32 kNvhostGpuGroup = 'H';
inline constexpr u32 kNvhostCtrlGroup = 0x0;

inline constexpr u32 kNvhostGpuCmdSubmitGpfifoInline = 0x8;
inline constexpr u32 kNvhostGpuCmdAllocGpfifoEx = 0x18;
inline constexpr u32 kNvhostGpuCmdAllocGpfifoEx2 = 0x1a;
inline constexpr u32 kNvhostGpuCmdSubmitGpfifo = 0x1b;

/// Mirrors NvFence, which is the on-wire shape of every fence field below.
struct NvFenceWire {
    s32 id{};
    u32 value{};
};
static_assert(sizeof(NvFenceWire) == 8);

/// Mirrors nvhost_gpu::IoctlAllocGpfifoEx (32 bytes).
struct GpuAllocGpfifoEx {
    u32 num_entries{};
    u32 num_jobs{};
    u32 flags{};
    NvFenceWire fence_out{};
    std::array<u32, 3> reserved{};
};
static_assert(sizeof(GpuAllocGpfifoEx) == 32);
static_assert(offsetof(GpuAllocGpfifoEx, fence_out) == 12);
static_assert(offsetof(GpuAllocGpfifoEx, reserved) == 20);

/// Mirrors nvhost_gpu::IoctlSubmitGpfifo (24 bytes). `address` is a guest VA in the kickoff form
/// (cmd 0x1b, Ioctl1) and unused when the command list headers are carried inline.
struct GpuSubmitGpfifo {
    u64 address{};
    u32 num_entries{};
    u32 flags{};
    NvFenceWire fence{};
};
static_assert(sizeof(GpuSubmitGpfifo) == 24);
static_assert(offsetof(GpuSubmitGpfifo, fence) == 16);

/// IoctlSubmitGpfifo::flags bit positions.
inline constexpr u32 kSubmitFlagFenceWait = 1u << 0;
inline constexpr u32 kSubmitFlagFenceIncrement = 1u << 1;
inline constexpr u32 kSubmitFlagNewHwFormat = 1u << 2;
inline constexpr u32 kSubmitFlagSuppressWfi = 1u << 4;
inline constexpr u32 kSubmitFlagIncrementValue = 1u << 8;

/// One command list header, as read from the GPFIFO. Mirrors Tegra::CommandListHeader's raw u64;
/// the frontend only ever copies the value into a Tegra::CommandListHeader.
inline constexpr std::size_t kCommandListHeaderSize = 8;

/// Largest GPFIFO submission this bridge carries. 64K entries is 512 KiB of headers, i.e. 128
/// translated pages; anything larger is a broken or hostile peer, not a real submission.
inline constexpr u32 kMaxSubmitGpfifoEntries = 0x10000;

/// Mirrors nvhost_ctrl::IocCtrlEventWaitParams (16 bytes).
struct CtrlEventWait {
    NvFenceWire fence{};
    u32 timeout{};
    u32 value{};
};
static_assert(sizeof(CtrlEventWait) == 16);

/// Mirrors nvhost_ctrl::IocCtrlEventRegisterParams.
struct CtrlEventRegister {
    u32 user_event_id{};
};
static_assert(sizeof(CtrlEventRegister) == 4);

/// Mirrors nvhost_ctrl::IocCtrlEventUnregisterParams.
struct CtrlEventUnregister {
    u32 user_event_id{};
};
static_assert(sizeof(CtrlEventUnregister) == 4);

/// Mirrors nvhost_ctrl::IocCtrlEventUnregisterBatchParams.
struct CtrlEventUnregisterBatch {
    u64 user_events{};
};
static_assert(sizeof(CtrlEventUnregisterBatch) == 8);

/// Mirrors nvhost_ctrl::IocCtrlEventClearParams.
struct CtrlClearEventWait {
    u32 event_id{};
};
static_assert(sizeof(CtrlClearEventWait) == 4);

inline constexpr u32 kNvhostCtrlCmdClearEventWait = 0x1c;
inline constexpr u32 kNvhostCtrlCmdEventWait = 0x1d;
inline constexpr u32 kNvhostCtrlCmdEventWaitAsync = 0x1e;
inline constexpr u32 kNvhostCtrlCmdEventRegister = 0x1f;
inline constexpr u32 kNvhostCtrlCmdEventUnregister = 0x20;
inline constexpr u32 kNvhostCtrlCmdEventUnregisterBatch = 0x21;

/// Constants mirrored from src/core/hle/service/nvdrv/nvdata.h. They are duplicated so that
/// gfx_ipc does not have to include nvdrv headers; the users static_assert them against the
/// service values.
inline constexpr u32 kNvEvents = 64;
inline constexpr u32 kNvSyncPoints = 192;

/// Mirrors nvhost_ctrl::SyncpointEventValue. The union has three views of the same u32:
///
///   allocation form:  bits  0..3   partial slot
///                     bits  4..31  syncpoint id
///   struct form:      bits  0..15  slot
///                     bits 16..27  syncpoint id (allocation)
///                     bit  28      event allocated
///
/// The frontend produces the value the guest passes to QueryEvent, so both sides must agree on
/// the encoding; keeping it in the wire header is what makes that agreement checkable.
namespace EventValue {

inline constexpr u32 kEventAllocatedBit = 1u << 28;
inline constexpr u32 kAllocationSlotMask = 0xF;
inline constexpr u32 kAllocationSyncpointShift = 16;
inline constexpr u32 kAllocationSyncpointMask = 0xFFF;
inline constexpr u32 kSlotMask = 0xFFFF;
inline constexpr u32 kSyncpointShift = 4;

[[nodiscard]] constexpr bool IsAllocationEncoding(u32 value) noexcept {
    return (value & kEventAllocatedBit) != 0;
}

/// Slot the backend must look up in its KEvent table. Mirrors nvhost_ctrl::QueryEvent: the
/// allocation form only has four bits of slot, the direct form has sixteen.
[[nodiscard]] constexpr u32 DecodeSlot(u32 value) noexcept {
    return IsAllocationEncoding(value) ? (value & kAllocationSlotMask) : (value & kSlotMask);
}

[[nodiscard]] constexpr u32 EncodeAllocation(u32 slot, u32 syncpoint) noexcept {
    // Mirrors nvhost_ctrl::IocCtrlEventWait: the whole slot is OR-ed into the low bits (the
    // partial-slot field is only four bits wide, but the single-process device writes more).
    return (slot & kSlotMask) |
           ((syncpoint & kAllocationSyncpointMask) << kAllocationSyncpointShift) |
           kEventAllocatedBit;
}

/// The direct (non-allocation) form. nvhost_ctrl zeroes the value, assigns the syncpoint id to bits
/// 4..31 and then ORs the guest-supplied value back in, so the result is exactly
/// `(syncpoint << 4) | source_value`. Reproducing that keeps a title that works in the
/// single-process build seeing the same value here.
[[nodiscard]] constexpr u32 EncodeDirect(u32 source_value, u32 syncpoint) noexcept {
    return ((syncpoint & 0xFFFFFFFu) << kSyncpointShift) | source_value;
}

} // namespace EventValue

// ---------------------------------------------------------------------------------------------
// P5-D10: nvhost-nvdec / nvhost-nvjpg / nvhost-vic (group 0x0 and group 'H').
//
// These three device nodes were the P5 bridge's last gap: their ioctls fell through
// HandleFrame()'s default branch and answered NotSupported, which the guest driver does not
// tolerate - it walked off to PC=0 on the first NVDEC command (docs/gpu-split-debug-log.md §11).
//
// nvhost_nvdec.cpp and nvhost_vic.cpp share one command table, implemented by
// nvhost_nvdec_common.{h,cpp}; nvhost_nvjpg.cpp implements nothing but the 'H'/0x1 handshake. The
// structures below mirror nvhost_nvdec_common.h:34-118 one for one, with a static_assert on every
// size, so a layout change on either side fails to compile instead of silently disagreeing.
//
// None of these commands carries a guest VA: the only handle-shaped fields are nvmap handle ids
// (Submit's `memory_id`, MapBuffer's `map_handle`), which the B2 table already owns, plus the map
// addresses the frontend hands back to the guest.
// ---------------------------------------------------------------------------------------------

inline constexpr u32 kNvhostNvDecCommonGroup = 0x0;
inline constexpr u32 kNvhostNvMapFdGroup = 'H';

inline constexpr u32 kNvhostNvDecCommonCmdSubmit = 0x1;
inline constexpr u32 kNvhostNvDecCommonCmdGetSyncpoint = 0x2;
inline constexpr u32 kNvhostNvDecCommonCmdGetWaitbase = 0x3;
inline constexpr u32 kNvhostNvDecCommonCmdSetSubmitTimeout = 0x7;
inline constexpr u32 kNvhostNvDecCommonCmdMapBuffer = 0x9;
inline constexpr u32 kNvhostNvDecCommonCmdUnmapBuffer = 0xa;
inline constexpr u32 kNvhostNvDecCommonCmdGetClkRate = 0x23;
/// 'H'/0x1, shared by all three nodes (nvhost_nvjpg only has this one).
inline constexpr u32 kNvhostNvDecCommonCmdSetNvmapFd = 0x1;

/// Mirrors nvhost_nvdec_common::IoctlSubmit (0x10): how many of each variable-length record
/// follow the fixed block, in this order: command buffers, relocations, relocation shifts,
/// syncpoint increments, fence thresholds.
struct NvDecSubmitParams {
    u32 cmd_buffer_count{};
    u32 relocation_count{};
    u32 syncpoint_count{};
    u32 fence_count{};
};
static_assert(sizeof(NvDecSubmitParams) == 0x10);

/// Mirrors nvhost_nvdec_common::CommandBuffer (0xC). `memory_id` is an nvmap handle id and
/// `offset` is relative to that handle's guest base address, exactly as the in-process Submit()
/// uses `object->address + cmd_buffer.offset`.
struct NvDecCommandBuffer {
    s32 memory_id{};
    u32 offset{};
    s32 word_count{};
};
static_assert(sizeof(NvDecCommandBuffer) == 0xC);

/// Mirrors nvhost_nvdec_common::Reloc (0x10). Echoed only: the in-process device never reads it.
struct NvDecReloc {
    s32 cmd_buffer_memory{};
    s32 cmd_buffer_offset{};
    s32 target{};
    s32 target_offset{};
};
static_assert(sizeof(NvDecReloc) == 0x10);

/// Mirrors nvhost_nvdec_common::SyncptIncr (0x14). Every entry increments one syncpoint before the
/// command buffers are pushed, and produces one fence threshold in the reply.
struct NvDecSyncptIncr {
    u32 id{};
    u32 increments{};
    u32 unk0{};
    u32 unk1{};
    u32 unk2{};
};
static_assert(sizeof(NvDecSyncptIncr) == 0x14);

/// Mirrors nvhost_nvdec_common::IoctlMapBuffer (0xC). The struct name carries a `Params` suffix so
/// it cannot collide with the NvdrvServer member function of the same ioctl.
struct NvDecMapBufferParams {
    u32 num_entries{};
    u32 data_address{};      ///< Ignored by the driver, and by the in-process device.
    u32 attach_host_ch_das{};
};
static_assert(sizeof(NvDecMapBufferParams) == 0xC);

/// Mirrors nvhost_nvdec_common::MapBufferEntry (0x8). `map_handle` is an nvmap handle id;
/// `map_address` is what the frontend writes back.
struct NvDecMapBufferEntry {
    u32 map_handle{};
    u32 map_address{};
};
static_assert(sizeof(NvDecMapBufferEntry) == 0x8);

/// Mirrors nvhost_nvdec_common::IoctlGetSyncpoint and ::IoctlGetWaitbase (both 0x8).
struct NvDecSyncpointValue {
    u32 param{}; ///< IoctlGetWaitbase calls this `unknown`; the device ignores both.
    u32 value{};
};
static_assert(sizeof(NvDecSyncpointValue) == 0x8);

/// Mirrors nvhost_nvdec_common::IoctlGetClkRate (0x8).
struct NvDecClkRate {
    u32 clk_rate{};
    u32 module_id{};
};
static_assert(sizeof(NvDecClkRate) == 0x8);

/// nvhost_nvdec_common::SetSubmitTimeout() takes a bare u32 and is a stub in-process.
using NvDecSubmitTimeout = u32;
static_assert(sizeof(NvDecSubmitTimeout) == 0x4);

/// Largest command list this bridge reads out of one nvmap handle, in 32-bit words (1 MiB). The
/// in-process Submit() has no bound at all; this one exists so a desynchronised or hostile peer
/// cannot turn a 12-byte CommandBuffer into an arbitrary allocation. Real NVDEC lists are a few
/// hundred words.
inline constexpr u32 kMaxNvDecCommandWords = 0x40000;

// ---------------------------------------------------------------------------------------------
// P5-B2: translation appendix.
//
// The backend owns the guest page tables; the gfx process owns nothing but the shared
// Core::DeviceMemory. For every command that carries a guest VA the backend therefore appends a
// translation appendix to the *input* span it hands to RemoteGpuBackend::Ioctl1():
//
//   [u32 page_count][u32 start_offset][page_count * u32 raw physical page]
//
// `start_offset` is the sub-page offset of the described range inside the first page. It is 0 for
// every page-aligned range (nvmap IocAlloc); a kickoff SubmitGPFIFO's `address` need not be page
// aligned, and the frontend has to read the headers at that offset.
//
// The wire frame itself is unchanged, so the 2000/2001/2002 request header keeps its P5-B1 layout
// and B1 requests are byte-for-byte identical to before. The appendix starts at the first byte
// after the command's own parameter structure, which is why every structure above carries a
// static_assert on its size.
//
// `raw physical page` is `PAddr >> 12`, where PAddr is what Core::DeviceMemory::GetRawPhysicalAddr
// returns: an offset from the start of the shared backing, NOT the 0x80000000-biased
// Common::PhysicalAddress. Page i describes `address + i * 4096`. The frontend turns it into a
// DAddr / host pointer with `backing_base + (raw_physical_page << 12)`.
//
// page_count == 0 means "no appendix": either a command that carries no guest VA, or a backend
// that did not translate. A command that requires a translation and sees page_count == 0 must fail
// rather than treat the address as zero.
// ---------------------------------------------------------------------------------------------

inline constexpr std::size_t kTranslationAppendixHeaderSize = 8;
/// A guest VA is translated page by page. 64 MiB / 4 KiB is the frame limit divided by 4 bytes, so
/// this bound is implied by kMaxFramePayloadSize; it is spelled out to keep the arithmetic honest.
inline constexpr u32 kMaxTranslatedPages = kMaxIoctlBufferSize / 4;

struct TranslationAppendixHeader {
    u32 page_count{};
    /// Sub-page offset of the described range inside the first page (see the format comment).
    u32 start_offset{};
};
static_assert(sizeof(TranslationAppendixHeader) == kTranslationAppendixHeaderSize);

/// A validated view of the translation appendix that follows a fixed parameter structure.
struct TranslationAppendix {
    /// Raw bytes of the page list; empty when the backend appended nothing.
    std::span<const u8> pages{};
    /// Byte offset of the described range inside the first page. Always 0 for page-aligned
    /// ranges (nvmap IocAlloc); the GPFIFO array of a kickoff SubmitGPFIFO need not be aligned,
    /// so the backend carries `address & 0xFFF` in the header's reserved word.
    u32 start_offset{};

    [[nodiscard]] u32 Count() const noexcept {
        return static_cast<u32>(pages.size() / sizeof(u32));
    }

    [[nodiscard]] bool Empty() const noexcept {
        return pages.empty();
    }

    /// Raw physical offset of page `index`, or 0 when out of range. Callers must check Count().
    [[nodiscard]] PAddr Page(u32 index) const noexcept {
        if (static_cast<std::size_t>(index) * sizeof(u32) + sizeof(u32) > pages.size()) {
            return 0;
        }
        return static_cast<PAddr>(LoadU32LE(pages.subspan(index * sizeof(u32), sizeof(u32))))
               << 12;
    }
};

/// Parses the appendix that must start at `parameter_size`. Returns std::nullopt when the payload
/// is shorter than the parameter block plus a header, or when the declared page count does not
/// match the bytes that actually follow.
[[nodiscard]] inline std::optional<TranslationAppendix> ParseTranslationAppendix(
    std::span<const u8> input, std::size_t parameter_size) noexcept {
    if (input.size() < parameter_size + kTranslationAppendixHeaderSize) {
        return std::nullopt;
    }

    const auto header_span = input.subspan(parameter_size, kTranslationAppendixHeaderSize);
    const u32 page_count = LoadU32LE(header_span.subspan(0, sizeof(u32)));
    const u32 start_offset = LoadU32LE(header_span.subspan(4, sizeof(u32)));
    const std::size_t available = input.size() - parameter_size - kTranslationAppendixHeaderSize;
    if (page_count > kMaxTranslatedPages ||
        static_cast<std::size_t>(page_count) * sizeof(u32) != available) {
        return std::nullopt;
    }
    if (start_offset >= 0x1000u) {
        // Only a sub-page offset is meaningful; anything else means the two sides disagree on
        // what the header carries.
        return std::nullopt;
    }

    TranslationAppendix appendix{};
    appendix.pages = input.subspan(parameter_size + kTranslationAppendixHeaderSize, available);
    appendix.start_offset = start_offset;
    return appendix;
}

// ---------------------------------------------------------------------------------------------
// P5-B4: frontend -> backend event signal (method 3000).
//
// The frontend's GPU thread is the one that observes a syncpoint being reached, but the channel
// is single-writer (every Send() goes through one serialised entry point), so the action only
// queues an event id. The frontend's signal thread drains the queue and sends one 3000 frame per
// event:
//
//   method 3000, payload: [event_id u32]
//
// The backend turns that into a signal on the KEvent it created for the slot. The handler is a
// plain function pointer so that video_core (which encodes/decodes the frame) does not need to
// know about Service::Nvidia::Module, and nvdrv does not need to know about the transport.
// ---------------------------------------------------------------------------------------------

struct EventSignal {
    u32 event_id{};
};
static_assert(sizeof(EventSignal) == kEventSignalPayloadSize);

using EventSignalHandler = void (*)(u32 event_id);

/// The handler is process-global on purpose: one backend process owns exactly one Module, and
/// the ioctl transport that dispatches method 3000 is a singleton as well.
inline std::atomic<EventSignalHandler> event_signal_handler{nullptr};

inline void SetEventSignalHandler(EventSignalHandler handler) noexcept {
    event_signal_handler.store(handler, std::memory_order_release);
}

inline void DispatchEventSignal(u32 event_id) noexcept {
    if (const EventSignalHandler handler = event_signal_handler.load(std::memory_order_acquire)) {
        handler(event_id);
    }
}

} // namespace GfxIpc::Nvdrv
