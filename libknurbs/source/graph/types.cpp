#include "knurbs/graph/types.hpp"

#include <charconv>
#include <limits>
#include <utility>

#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif

#include "knurbs/error.hpp"

namespace knurbs::graph {

	namespace {

		constexpr std::uint64_t ns_per_second = 1'000'000'000;

		// floor(a * b / d) with the remainder in `rem`, computed with a 128-bit intermediate. Returns false when the
		// quotient does not fit 64 bits. `d` must not be 0. The only place that needs 128-bit arithmetic.
		bool mul_div(std::uint64_t a, std::uint64_t b, std::uint64_t d, std::uint64_t& quotient, std::uint64_t& rem) noexcept
		{
#if defined(__SIZEOF_INT128__)
			const unsigned __int128 product = static_cast<unsigned __int128>(a) * b;
			const unsigned __int128 q       = product / d;
			if (q > std::numeric_limits<std::uint64_t>::max()) {
				return false;
			}
			quotient = static_cast<std::uint64_t>(q);
			rem      = static_cast<std::uint64_t>(product % d);
			return true;
#elif defined(_MSC_VER) && defined(_M_X64)
			std::uint64_t       high;
			const std::uint64_t low = _umul128(a, b, &high);
			if (high >= d) {
				return false;
			}
			quotient = _udiv128(high, low, d, &rem);
			return true;
#else
#error "knurbs::graph needs 128-bit integer arithmetic"
#endif
		}

		void check_rate(rate r)
		{
			if (r.num <= 0 || r.den <= 0) {
				throw error::invalid_argument("rate: numerator and denominator must be positive");
			}
			if (static_cast<std::uint64_t>(r.num - 1) / ns_per_second >= static_cast<std::uint64_t>(r.den)) {
				throw error::invalid_argument("rate: more than 1'000'000'000 ticks per second");
			}
		}

	} // namespace

	timestamp tick_time(rate r, std::int64_t k)
	{
		check_rate(r);
		if (k < 0) {
			throw error::invalid_argument("tick_time: negative tick index");
		}
		const std::uint64_t num = static_cast<std::uint64_t>(r.num);
		const std::uint64_t den = static_cast<std::uint64_t>(r.den);
		// k * den * 1e9 / num, in two steps so that no product exceeds 128 bits:
		// k * den = q1 * num + r1, so the result is q1 * 1e9 + floor(r1 * 1e9 / num).
		std::uint64_t q1, r1, q2, r2;
		if (!mul_div(static_cast<std::uint64_t>(k), den, num, q1, r1)) {
			throw error::out_of_range("tick_time: result does not fit a timestamp");
		}
		mul_div(r1, ns_per_second, num, q2, r2); // r1 < num, so q2 < 1e9
		constexpr std::uint64_t max_q1 = static_cast<std::uint64_t>(std::numeric_limits<timestamp>::max()) / ns_per_second;
		if (q1 > max_q1 || q1 * ns_per_second > static_cast<std::uint64_t>(std::numeric_limits<timestamp>::max()) - q2) {
			throw error::out_of_range("tick_time: result does not fit a timestamp");
		}
		return static_cast<timestamp>(q1 * ns_per_second + q2);
	}

	std::int64_t tick_index_at_or_before(rate r, timestamp t)
	{
		check_rate(r);
		if (t < 0) {
			throw error::invalid_argument("tick_index_at_or_before: negative timestamp");
		}
		const std::uint64_t num = static_cast<std::uint64_t>(r.num);
		const std::uint64_t den = static_cast<std::uint64_t>(r.den);
		// floor(floor(t * num / den) / 1e9) is the largest k with k * 1e9 * den / num <= t, or one less than the
		// answer: the tick time is floored, so the next tick may still be at or before t.
		std::uint64_t q, rem;
		if (!mul_div(static_cast<std::uint64_t>(t), num, den, q, rem)) {
			throw error::out_of_range("tick_index_at_or_before: result does not fit");
		}
		std::int64_t k = static_cast<std::int64_t>(q / ns_per_second);
		for (;;) {
			timestamp next;
			try {
				next = tick_time(r, k + 1);
			} catch (const error::out_of_range&) {
				break;
			}
			if (next > t) {
				break;
			}
			++k;
		}
		return k;
	}

	std::string port_key(std::string_view group, std::optional<std::uint32_t> slot, std::string_view port)
	{
		if (!slot) {
			return std::string(port);
		}
		std::string key(group);
		key += '.';
		key += std::to_string(*slot);
		if (port != group) {
			key += '.';
			key += port;
		}
		return key;
	}

	namespace {

		bool has_port(const port_group& g, std::string_view name)
		{
			for (const port_decl& p : g.inputs) {
				if (p.name == name) {
					return true;
				}
			}
			for (const port_decl& p : g.outputs) {
				if (p.name == name) {
					return true;
				}
			}
			return false;
		}

	} // namespace

	std::optional<port_ref> parse_port_key(const port_set& ports, std::string_view key)
	{
		// A plain name: a port of a single group.
		for (const port_group& g : ports.groups) {
			if (g.count == arity::single && has_port(g, key)) {
				return port_ref{g.name, std::nullopt, std::string(key)};
			}
		}
		// <group>.<n> or <group>.<n>.<port>: a port of a variadic group.
		for (const port_group& g : ports.groups) {
			if (g.count != arity::variadic || key.size() <= g.name.size() + 1 || !key.starts_with(g.name) || key[g.name.size()] != '.') {
				continue;
			}
			std::string_view rest   = key.substr(g.name.size() + 1);
			std::uint32_t    slot   = 0;
			auto             result = std::from_chars(rest.data(), rest.data() + rest.size(), slot);
			if (result.ec != std::errc() || result.ptr == rest.data()) {
				continue;
			}
			std::string_view port_name = g.name;
			if (result.ptr != rest.data() + rest.size()) {
				if (*result.ptr != '.') {
					continue;
				}
				port_name = std::string_view(result.ptr + 1, rest.data() + rest.size());
			}
			if (!has_port(g, port_name) || port_key(g.name, slot, port_name) != key) {
				continue;
			}
			return port_ref{g.name, slot, std::string(port_name)};
		}
		return std::nullopt;
	}

	namespace detail {

		class list_format_impl final : public list_format {
			const std::string              type_;
			const std::vector<ref<format>> items_;

			public:
			list_format_impl(std::string type, std::vector<ref<format>> items) : type_(std::move(type)), items_(std::move(items)) {}

			std::string_view type() const noexcept override
			{
				return type_;
			}
			bool equals(const format& other) const noexcept override
			{
				auto* o = dynamic_cast<const list_format_impl*>(&other);
				if (!o || o->type_ != type_ || o->items_.size() != items_.size()) {
					return false;
				}
				for (std::size_t i = 0; i < items_.size(); ++i) {
					const auto& a = items_[i];
					const auto& b = o->items_[i];
					if (static_cast<bool>(a) != static_cast<bool>(b) || (a && !a->equals(*b))) {
						return false;
					}
				}
				return true;
			}
			std::string describe() const override
			{
				std::string result = type_ + "[";
				for (std::size_t i = 0; i < items_.size(); ++i) {
					result += (i ? ", " : "") + (items_[i] ? items_[i]->describe() : std::string("none"));
				}
				return result + "]";
			}
			const std::vector<ref<format>>& items() const noexcept
			{
				return items_;
			}
		};

		class value_list_impl final : public value_list {
			const std::vector<value> values_;

			public:
			explicit value_list_impl(std::vector<value> values) : values_(std::move(values)) {}

			std::size_t size() const noexcept
			{
				return values_.size();
			}
			const value& at(std::size_t index) const
			{
				if (index >= values_.size()) {
					throw error::out_of_range("value_list: index out of range");
				}
				return values_[index];
			}
		};

	} // namespace detail

	namespace {
		constexpr std::string_view list_prefix = "list.";
	}

	std::string list_type(std::string_view element)
	{
		return std::string(list_prefix) + std::string(element);
	}

	std::optional<std::string> list_element(std::string_view type)
	{
		if (!type.starts_with(list_prefix) || type.size() == list_prefix.size()) {
			return std::nullopt;
		}
		return std::string(type.substr(list_prefix.size()));
	}

	ref<list_format> list_format::create(std::string type, std::vector<ref<format>> items)
	{
		return make<detail::list_format_impl>(std::move(type), std::move(items));
	}

	const std::vector<ref<format>>& list_format::items() const noexcept
	{
		return static_cast<const detail::list_format_impl*>(this)->items();
	}

	ref<value_list> value_list::create(std::vector<value> values)
	{
		return make<detail::value_list_impl>(std::move(values));
	}

	std::size_t value_list::size() const noexcept
	{
		return static_cast<const detail::value_list_impl*>(this)->size();
	}

	const value& value_list::at(std::size_t index) const
	{
		return static_cast<const detail::value_list_impl*>(this)->at(index);
	}

} // namespace knurbs::graph
