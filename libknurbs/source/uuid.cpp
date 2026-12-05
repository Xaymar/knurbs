#include "knurbs/uuid.hpp"

#include <chrono>
#include <mutex>
#include <random>

namespace knurbs {

	namespace {

		// The state behind generate(): IDs only need to be unique, so one generator per process is enough.
		struct v7_state {
			std::mutex      lock;
			std::mt19937_64 random;
			std::uint64_t   last_ms = 0;
			std::uint32_t   counter = 0; // rand_a, 12 bits

			v7_state()
			{
				std::random_device       device;
				std::seed_seq            seed{device(), device(), device(), device(), device(), device(), device(), device()};
				random.seed(seed);
			}
		};

		// The one exception to the rule against process-wide mutable state: UUIDv7 IDs are unique (and monotonic within a
		// millisecond) only if every caller in the process draws from the same generator, whichever core it belongs to.
		v7_state& state()
		{
			static v7_state s;
			return s;
		}

		constexpr std::uint64_t fnv_prime = 0x100000001b3ULL;

		std::uint64_t splitmix(std::uint64_t x) noexcept
		{
			x += 0x9e3779b97f4a7c15ULL;
			x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
			x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
			return x ^ (x >> 31);
		}

		// FNV-1a over the parent's bytes, the name's length and the name, from `basis`.
		std::uint64_t fnv1a(std::uint64_t basis, const uuid& parent, std::string_view name) noexcept
		{
			std::uint64_t h = basis;
			for (std::uint8_t b : parent.bytes()) {
				h = (h ^ b) * fnv_prime;
			}
			std::uint64_t size = name.size();
			for (int i = 0; i < 8; ++i) {
				h = (h ^ ((size >> (8 * i)) & 0xff)) * fnv_prime;
			}
			for (char c : name) {
				h = (h ^ static_cast<std::uint8_t>(c)) * fnv_prime;
			}
			return h;
		}

		void put_be(std::array<std::uint8_t, 16>& out, std::size_t at, std::uint64_t v, int count) noexcept
		{
			for (int i = count - 1; i >= 0; --i) {
				out[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v & 0xff);
				v >>= 8;
			}
		}

		int hex_value(char c) noexcept
		{
			if (c >= '0' && c <= '9') {
				return c - '0';
			}
			if (c >= 'a' && c <= 'f') {
				return c - 'a' + 10;
			}
			if (c >= 'A' && c <= 'F') {
				return c - 'A' + 10;
			}
			return -1;
		}

		bool is_dash_position(std::size_t i) noexcept
		{
			return i == 8 || i == 13 || i == 18 || i == 23;
		}

	} // namespace

	uuid uuid::generate()
	{
		const auto now = static_cast<std::uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());

		std::uint64_t ms;
		std::uint32_t counter;
		std::uint64_t random;
		{
			v7_state&        s = state();
			std::lock_guard guard(s.lock);
			if (now > s.last_ms) {
				// A new millisecond: start the counter at a random value in the lower half, leaving room to count.
				s.last_ms = now;
				s.counter = static_cast<std::uint32_t>(s.random() & 0x7ff);
			} else if (s.counter < 0xfff) {
				++s.counter;
			} else {
				// The counter ran out: borrow the next millisecond.
				++s.last_ms;
				s.counter = 0;
			}
			ms      = s.last_ms;
			counter = s.counter;
			random  = s.random();
		}

		std::array<std::uint8_t, 16> b{};
		put_be(b, 0, ms, 6);
		b[6] = static_cast<std::uint8_t>(0x70 | ((counter >> 8) & 0x0f));
		b[7] = static_cast<std::uint8_t>(counter & 0xff);
		put_be(b, 8, random, 8);
		b[8] = static_cast<std::uint8_t>(0x80 | (b[8] & 0x3f));
		return uuid(b);
	}

	uuid uuid::derive(const uuid& parent, std::string_view name)
	{
		const std::uint64_t high = splitmix(fnv1a(0xcbf29ce484222325ULL, parent, name));
		const std::uint64_t low  = splitmix(fnv1a(0x84222325cbf29ce4ULL, parent, name) ^ high);
		std::array<std::uint8_t, 16> b{};
		put_be(b, 0, high, 8);
		put_be(b, 8, low, 8);
		b[6] = static_cast<std::uint8_t>(0x80 | (b[6] & 0x0f));
		b[8] = static_cast<std::uint8_t>(0x80 | (b[8] & 0x3f));
		return uuid(b);
	}

	std::optional<uuid> uuid::parse(std::string_view text)
	{
		if (text.size() != 36) {
			return std::nullopt;
		}
		std::array<std::uint8_t, 16> b{};
		std::size_t                  nibble = 0;
		for (std::size_t i = 0; i < text.size(); ++i) {
			if (is_dash_position(i)) {
				if (text[i] != '-') {
					return std::nullopt;
				}
				continue;
			}
			const int v = hex_value(text[i]);
			if (v < 0) {
				return std::nullopt;
			}
			b[nibble / 2] = static_cast<std::uint8_t>(b[nibble / 2] | (nibble % 2 == 0 ? v << 4 : v));
			++nibble;
		}
		return uuid(b);
	}

	std::string uuid::to_string() const
	{
		constexpr const char* digits = "0123456789abcdef";
		std::string           s;
		s.reserve(36);
		for (std::size_t i = 0; i < 16; ++i) {
			if (i == 4 || i == 6 || i == 8 || i == 10) {
				s += '-';
			}
			s += digits[bytes_[i] >> 4];
			s += digits[bytes_[i] & 0x0f];
		}
		return s;
	}

} // namespace knurbs
