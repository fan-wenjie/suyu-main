// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <bit>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>

#include "common/bit_cast.h"
#include "common/common_types.h"
#include "common/math_util.h"
#include "core/hle/service/nvdrv/nvdata.h"
#include "gfx_ipc/frame.h"
#include "video_core/framebuffer_config.h"

namespace GfxIpc {

/// Size on the wire of a serialized `Service::Nvidia::NvFence`.
inline constexpr std::size_t kNvFenceWireSize = 8;

/// Size on the wire of a serialized `Tegra::FramebufferConfig`.
///
/// The encoding is field-by-field and has no padding, unlike `sizeof()` of the in-memory
/// structure (which is 56 on LP64 because of the trailing alignment padding). Layout:
///
///   offset  0: address         u64
///   offset  8: offset          u32
///   offset 12: width           u32
///   offset 16: height          u32
///   offset 20: stride          u32
///   offset 24: pixel_format    u32
///   offset 28: transform_flags u32
///   offset 32: crop_rect.left    s32
///   offset 36: crop_rect.top     s32
///   offset 40: crop_rect.right   s32
///   offset 44: crop_rect.bottom  s32
///   offset 48: blending        u32
inline constexpr std::size_t kFramebufferConfigWireSize = 52;

namespace detail {

/// Reads a little-endian integral value from a caller-provided buffer.
///
/// The caller must guarantee that at least `sizeof(T)` readable bytes are available at `src`.
/// The value is assembled byte-by-byte, so no alignment or aliasing requirement applies.
template <typename T>
[[nodiscard]] T LoadIntegralLE(const u8* src) noexcept {
    static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>,
                  "LoadIntegralLE is restricted to non-bool integral types");
    using U = std::make_unsigned_t<T>;

    u64 bits = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        bits |= static_cast<u64>(src[i]) << (8 * i);
    }
    return Common::BitCast<T>(static_cast<U>(bits));
}

/// Writes a little-endian integral value to a caller-provided buffer.
///
/// The caller must guarantee that at least `sizeof(T)` writable bytes are available at `dst`.
template <typename T>
void StoreIntegralLE(u8* dst, T value) noexcept {
    static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>,
                  "StoreIntegralLE is restricted to non-bool integral types");
    using U = std::make_unsigned_t<T>;

    const U bits = Common::BitCast<U>(value);
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        dst[i] = static_cast<u8>(bits >> (8 * i));
    }
}

/// Wire codec for fixed-size POD structures.
///
/// The default implementation is a byte-for-byte copy, which is only correct when the host is
/// little-endian. Structures whose in-memory layout is not exactly their wire layout (padding,
/// enum widths, ...) must provide an explicit specialization.
template <typename T>
struct PodCodec {
    static constexpr std::size_t WireSize = sizeof(T);

    [[nodiscard]] static std::optional<T> Read(std::span<const u8> src) {
        static_assert(std::is_trivially_copyable_v<T>,
                      "PodCodec requires a trivially copyable type");
        static_assert(std::is_default_constructible_v<T>,
                      "PodCodec requires a default constructible type");
        static_assert(std::has_unique_object_representations_v<T>,
                      "The default PodCodec requires a type without padding or "
                      "non-unique representations; provide a field-level specialization instead");
        static_assert(std::endian::native == std::endian::little,
                      "The default PodCodec is a raw copy and therefore requires a "
                      "little-endian host; provide a field-level specialization instead");

        if (src.size() < WireSize) {
            return std::nullopt;
        }

        T value{};
        std::memcpy(&value, src.data(), WireSize);
        return value;
    }

    [[nodiscard]] static bool Write(std::span<u8> dst, const T& value) {
        static_assert(std::is_trivially_copyable_v<T>,
                      "PodCodec requires a trivially copyable type");
        static_assert(std::has_unique_object_representations_v<T>,
                      "The default PodCodec requires a type without padding or "
                      "non-unique representations; provide a field-level specialization instead");
        static_assert(std::endian::native == std::endian::little,
                      "The default PodCodec is a raw copy and therefore requires a "
                      "little-endian host; provide a field-level specialization instead");

        if (dst.size() < WireSize) {
            return false;
        }

        std::memcpy(dst.data(), &value, WireSize);
        return true;
    }
};

// The following layout checks pin the hard-coded offsets used by the field-level codecs below.
// If an upstream structure changes, these fire at compile time instead of silently corrupting
// frames.
static_assert(std::is_trivially_copyable_v<Tegra::FramebufferConfig>);
static_assert(std::is_standard_layout_v<Tegra::FramebufferConfig>);
static_assert(offsetof(Tegra::FramebufferConfig, address) == 0);
static_assert(offsetof(Tegra::FramebufferConfig, offset) == 8);
static_assert(offsetof(Tegra::FramebufferConfig, width) == 12);
static_assert(offsetof(Tegra::FramebufferConfig, height) == 16);
static_assert(offsetof(Tegra::FramebufferConfig, stride) == 20);
static_assert(offsetof(Tegra::FramebufferConfig, pixel_format) == 24);
static_assert(offsetof(Tegra::FramebufferConfig, transform_flags) == 28);
static_assert(offsetof(Tegra::FramebufferConfig, crop_rect) == 32);
static_assert(offsetof(Tegra::FramebufferConfig, blending) == 48);

static_assert(std::is_trivially_copyable_v<Service::Nvidia::NvFence>);
static_assert(std::is_standard_layout_v<Service::Nvidia::NvFence>);
static_assert(sizeof(Service::Nvidia::NvFence) == kNvFenceWireSize);
static_assert(offsetof(Service::Nvidia::NvFence, id) == 0);
static_assert(offsetof(Service::Nvidia::NvFence, value) == 4);
static_assert(std::is_trivially_copyable_v<HandlePayload>);
static_assert(std::is_standard_layout_v<HandlePayload>);
static_assert(offsetof(HandlePayload, opaque_handle) == 0);
static_assert(offsetof(HandlePayload, size) == 8);

template <>
struct PodCodec<Service::Nvidia::NvFence> {
    static constexpr std::size_t WireSize = kNvFenceWireSize;

    [[nodiscard]] static std::optional<Service::Nvidia::NvFence> Read(std::span<const u8> src) {
        if (src.size() < WireSize) {
            return std::nullopt;
        }

        const u8* const p = src.data();
        Service::Nvidia::NvFence fence{};
        fence.id = LoadIntegralLE<s32>(p + 0);
        fence.value = LoadIntegralLE<u32>(p + 4);
        return fence;
    }

    [[nodiscard]] static bool Write(std::span<u8> dst, const Service::Nvidia::NvFence& fence) {
        if (dst.size() < WireSize) {
            return false;
        }

        u8* const p = dst.data();
        StoreIntegralLE<s32>(p + 0, fence.id);
        StoreIntegralLE<u32>(p + 4, fence.value);
        return true;
    }
};

template <>
struct PodCodec<Tegra::FramebufferConfig> {
    static constexpr std::size_t WireSize = kFramebufferConfigWireSize;

    [[nodiscard]] static std::optional<Tegra::FramebufferConfig> Read(std::span<const u8> src) {
        if (src.size() < WireSize) {
            return std::nullopt;
        }

        const u8* const p = src.data();
        Tegra::FramebufferConfig config{};
        config.address = LoadIntegralLE<u64>(p + 0);
        config.offset = LoadIntegralLE<u32>(p + 8);
        config.width = LoadIntegralLE<u32>(p + 12);
        config.height = LoadIntegralLE<u32>(p + 16);
        config.stride = LoadIntegralLE<u32>(p + 20);
        config.pixel_format =
            static_cast<Service::android::PixelFormat>(LoadIntegralLE<u32>(p + 24));
        config.transform_flags =
            static_cast<Service::android::BufferTransformFlags>(LoadIntegralLE<u32>(p + 28));
        config.crop_rect = Common::Rectangle<int>{
            LoadIntegralLE<s32>(p + 32),
            LoadIntegralLE<s32>(p + 36),
            LoadIntegralLE<s32>(p + 40),
            LoadIntegralLE<s32>(p + 44),
        };
        config.blending = static_cast<Tegra::BlendMode>(LoadIntegralLE<u32>(p + 48));
        return config;
    }

    [[nodiscard]] static bool Write(std::span<u8> dst, const Tegra::FramebufferConfig& config) {
        if (dst.size() < WireSize) {
            return false;
        }

        u8* const p = dst.data();
        StoreIntegralLE<u64>(p + 0, config.address);
        StoreIntegralLE<u32>(p + 8, config.offset);
        StoreIntegralLE<u32>(p + 12, config.width);
        StoreIntegralLE<u32>(p + 16, config.height);
        StoreIntegralLE<u32>(p + 20, config.stride);
        StoreIntegralLE<u32>(p + 24, static_cast<u32>(config.pixel_format));
        StoreIntegralLE<u32>(p + 28, static_cast<u32>(config.transform_flags));
        StoreIntegralLE<s32>(p + 32, config.crop_rect.left);
        StoreIntegralLE<s32>(p + 36, config.crop_rect.top);
        StoreIntegralLE<s32>(p + 40, config.crop_rect.right);
        StoreIntegralLE<s32>(p + 44, config.crop_rect.bottom);
        StoreIntegralLE<u32>(p + 48, static_cast<u32>(config.blending));
        return true;
    }
};

template <>
struct PodCodec<HandlePayload> {
    static constexpr std::size_t WireSize = sizeof(HandlePayload);

    [[nodiscard]] static std::optional<HandlePayload> Read(std::span<const u8> src) {
        if (src.size() < WireSize) {
            return std::nullopt;
        }

        const u8* const p = src.data();
        HandlePayload payload{};
        payload.opaque_handle = LoadIntegralLE<u64>(p + 0);
        payload.size = LoadIntegralLE<u64>(p + 8);
        return payload;
    }

    [[nodiscard]] static bool Write(std::span<u8> dst, const HandlePayload& payload) {
        if (dst.size() < WireSize) {
            return false;
        }

        u8* const p = dst.data();
        StoreIntegralLE<u64>(p + 0, payload.opaque_handle);
        StoreIntegralLE<u64>(p + 8, payload.size);
        return true;
    }
};

} // namespace detail

/// Size on the wire of `T`, as produced by `WritePod<T>` and accepted by `ReadPod<T>`.
template <typename T>
inline constexpr std::size_t PodWireSize = detail::PodCodec<T>::WireSize;

/// Reads a fixed-size structure from a little-endian byte buffer.
///
/// Returns `std::nullopt` when `src` is too small. The buffer may be larger than the wire size;
/// trailing bytes are ignored. Uses `detail::PodCodec<T>` so that types with in-memory padding
/// (such as `Tegra::FramebufferConfig`) get a stable, field-level wire encoding.
template <typename T>
[[nodiscard]] std::optional<T> ReadPod(std::span<const u8> src) {
    return detail::PodCodec<T>::Read(src);
}

/// Writes a fixed-size structure to a little-endian byte buffer.
///
/// Returns false when `dst` is smaller than `PodWireSize<T>`. Extra trailing bytes are left
/// untouched.
template <typename T>
[[nodiscard]] bool WritePod(std::span<u8> dst, const T& value) {
    return detail::PodCodec<T>::Write(dst, value);
}

/// Loads a little-endian integral value from a byte buffer, if it is large enough.
template <typename T>
    requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
[[nodiscard]] std::optional<T> LoadLE(std::span<const u8> src) noexcept {
    if (src.size() < sizeof(T)) {
        return std::nullopt;
    }
    return detail::LoadIntegralLE<T>(src.data());
}

/// Stores an integral value as little-endian bytes, if the destination is large enough.
template <typename T>
    requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
bool StoreLE(std::span<u8> dst, T value) noexcept {
    if (dst.size() < sizeof(T)) {
        return false;
    }
    detail::StoreIntegralLE<T>(dst.data(), value);
    return true;
}

} // namespace GfxIpc
