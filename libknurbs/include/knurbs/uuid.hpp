#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "knurbs/export.hpp"

namespace knurbs {

	// A 128-bit UUID (RFC 9562), stored big-endian. The default value is the nil UUID.
	class uuid {
		std::array<std::uint8_t, 16> bytes_{};

		public:
		constexpr uuid() noexcept = default;
		constexpr explicit uuid(const std::array<std::uint8_t, 16>& bytes) noexcept : bytes_(bytes) {}

		// A UUIDv7: 48-bit Unix milliseconds, version 7, variant 10, and random bits from a per-process generator seeded
		// from the system's random source. IDs made by one process in the same millisecond are strictly increasing
		// (the 12-bit rand_a field counts). Thread-safe.
		KNURBS_API static uuid generate();
		// A deterministic UUIDv8 (version 8, variant 10), the other 122 bits from a 128-bit hash of `parent` and
		// `name`. The same on every platform.
		KNURBS_API static uuid derive(const uuid& parent, std::string_view name);
		// The canonical 8-4-4-4-12 form, lowercase or uppercase hex digits; empty for anything else.
		KNURBS_API static std::optional<uuid> parse(std::string_view text);

		// The lowercase 8-4-4-4-12 form.
		KNURBS_API std::string to_string() const;

		constexpr const std::array<std::uint8_t, 16>& bytes() const noexcept
		{
			return bytes_;
		}
		constexpr bool is_nil() const noexcept
		{
			for (std::uint8_t b : bytes_) {
				if (b != 0) {
					return false;
				}
			}
			return true;
		}

		friend constexpr bool                 operator==(const uuid&, const uuid&) noexcept  = default;
		friend constexpr std::strong_ordering operator<=>(const uuid&, const uuid&) noexcept = default;
	};

} // namespace knurbs

template<>
struct std::hash<knurbs::uuid> {
	std::size_t operator()(const knurbs::uuid& u) const noexcept
	{
		std::uint64_t h = 0;
		for (std::size_t i = 0; i < 16; ++i) {
			h = (h ^ u.bytes()[i]) * 0x100000001b3ULL;
		}
		return static_cast<std::size_t>(h ^ (h >> 32));
	}
};
