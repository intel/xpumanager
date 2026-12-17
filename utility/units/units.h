/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * Binary storage and power unit strong types and user-defined literals.
 *
 * Usage:
 *   Bytes b = 4_MiB;
 *   uint64_t kb = b.kibibytes();           // 4096
 *   bool big = b > 1_GiB;                 // false
 *   Bytes total = 4_MiB + 512_KiB;
 *   Bytes scaled = 8 * 1_MiB;
 *
 *   // Wrapping a raw byte count from an external API:
 *   Bytes{ps.sharedSize}.kibibytes()
 *
 *   // Power, with the unit as a std::ratio of a watt (as std::chrono::duration):
 *   Milliwatts mw = 175_W;                 // exact: 175000 mW
 *   Watts w = powerCast<Watts>(187'500_mW); // truncated: 187 W
 *   bool low = Milliwatts{sysmanMinMw} > Watts{requested};
 *
 * UDL operators are only accessible via `using namespace xpum::units` or
 * `using xpum::units::operator""_MiB` etc.
 */

#ifndef XPUM_UTILITY_UNITS_H
#define XPUM_UTILITY_UNITS_H

#include <compare>
#include <cstdint>
#include <ratio>

namespace xpum::units {

class Bytes
{
	static constexpr uint64_t KIB = 1024ULL;

	uint64_t value;

public:
	constexpr explicit Bytes(uint64_t v) noexcept : value(v) {}

	[[nodiscard]] constexpr uint64_t bytes() const noexcept { return value; }
	[[nodiscard]] constexpr uint64_t kibibytes() const noexcept { return value / KIB; }
	[[nodiscard]] constexpr uint64_t mebibytes() const noexcept { return value / (KIB * KIB); }
	[[nodiscard]] constexpr uint64_t gibibytes() const noexcept { return value / (KIB * KIB * KIB); }

	constexpr auto operator<=>(const Bytes &) const noexcept = default;

	[[nodiscard]] constexpr Bytes operator+(Bytes rhs) const noexcept { return Bytes{value + rhs.value}; }
	[[nodiscard]] constexpr Bytes operator-(Bytes rhs) const noexcept { return Bytes{value - rhs.value}; }

	[[nodiscard]] friend constexpr Bytes operator*(uint64_t lhs, Bytes rhs) noexcept { return Bytes{lhs * rhs.value}; }
	[[nodiscard]] friend constexpr Bytes operator*(Bytes lhs, uint64_t rhs) noexcept { return Bytes{lhs.value * rhs}; }
};

// NOLINTBEGIN(google-runtime-int) — UDL parameter type is mandated by the standard
[[nodiscard]] constexpr Bytes operator""_KiB(unsigned long long n) noexcept { return Bytes{n * 1024ULL}; }
[[nodiscard]] constexpr Bytes operator""_MiB(unsigned long long n) noexcept { return Bytes{n * 1024ULL * 1024ULL}; }
[[nodiscard]] constexpr Bytes operator""_GiB(unsigned long long n) noexcept
{
	return Bytes{n * 1024ULL * 1024ULL * 1024ULL};
}
// NOLINTEND(google-runtime-int)

/**
 * @brief A power in units of @p Period watts, e.g. std::milli for milliwatts.
 *
 * Like std::chrono::duration: converting to a finer unit is implicit and exact, converting to a
 * coarser one truncates toward zero and needs powerCast(). The count is an int64_t, so a
 * uint32_t number of watts converts to any unit down to microwatts without overflow.
 */
template <typename Period> class Power
{
	int64_t value;

public:
	using period = Period;

	constexpr explicit Power(int64_t v) noexcept : value(v) {}

	/// Exact conversion from a coarser or equal unit; a finer one needs powerCast().
	template <typename From>
		requires(std::ratio_divide<From, Period>::den == 1)
	// NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions) - lossless, as std::chrono
	constexpr Power(Power<From> other) noexcept : value(other.count() * std::ratio_divide<From, Period>::num)
	{}

	/**
	 * @brief The power as a number of @p Period watts.
	 * @retval int64_t The count, e.g. 175000 for 175 W as Milliwatts.
	 */
	[[nodiscard]] constexpr int64_t count() const noexcept { return value; }

	constexpr auto operator<=>(const Power &) const noexcept = default;
};

using Watts = Power<std::ratio<1>>;
using Milliwatts = Power<std::milli>;

/**
 * @brief Converts a power to another unit, truncating toward zero.
 *
 * @param[in] p The power to convert.
 * @retval To @p p in the unit of @p To.
 */
template <typename To, typename From> [[nodiscard]] constexpr To powerCast(Power<From> p) noexcept
{
	using Ratio = std::ratio_divide<From, typename To::period>;
	return To{p.count() * Ratio::num / Ratio::den};
}

// NOLINTBEGIN(google-runtime-int) - UDL parameter type is mandated by the standard
[[nodiscard]] constexpr Watts operator""_W(unsigned long long n) noexcept { return Watts{static_cast<int64_t>(n)}; }
[[nodiscard]] constexpr Milliwatts operator""_mW(unsigned long long n) noexcept
{
	return Milliwatts{static_cast<int64_t>(n)};
}
// NOLINTEND(google-runtime-int)

} // namespace xpum::units

#endif // XPUM_UTILITY_UNITS_H
