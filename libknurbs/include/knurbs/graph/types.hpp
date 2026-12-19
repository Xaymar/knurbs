#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "knurbs/export.hpp"
#include "knurbs/object.hpp"
#include "knurbs/ref.hpp"

namespace knurbs::graph {

	namespace detail {
		class list_format_impl;
		class value_list_impl;
	} // namespace detail

	// The type of a port: exactly one of `type` (a fixed port type ID) or `variable` (a type variable name local to
	// the node, such as "t") is set. `constraint` is the class name the variable must stay within; empty means "any".
	// With `list` set the port is a list of that type: `type_expr{{}, "t", "video", true}` is a list of t, t being a
	// video type (the constraint is on the element), and its type is list_type(<t's type>). A fixed list type can also
	// be given as it is (`type_expr{"list.audio", {}, {}}`). Lists of lists do not exist.
	struct type_expr {
		std::string type;
		std::string variable;
		std::string constraint;
		bool        list = false;
	};

	// The ID of the list type of the element type `element`: "list.<element>". Every domain has one for each of its
	// other types (see domain::add_type).
	KNURBS_API std::string list_type(std::string_view element);
	// The element type of `type` when it is a list type ("list.<element>", with a non-empty element), else empty.
	KNURBS_API std::optional<std::string> list_element(std::string_view type);

	enum class arity : std::uint8_t {
		single,
		variadic,
	};

	struct port_decl {
		std::string name;
		type_expr   type;
		bool        required = true;
	};

	// A group of ports. A variadic group is a list of slots; every slot has all of the group's ports, so the ports of
	// one slot are added and removed together. A single group is just a set of ordinary ports.
	struct port_group {
		std::string            name;
		arity                  count = arity::single;
		std::uint32_t          min   = 0;
		std::uint32_t          max   = 0; // 0: unlimited
		bool                   auto_shrink = false;
		std::vector<port_decl> inputs;
		std::vector<port_decl> outputs;
	};

	struct port_set {
		std::vector<port_group> groups;
	};

	struct port_ref {
		std::string                group;
		std::optional<std::uint32_t> slot;
		std::string                port;
	};

	// The key of a port. A port of a single group is its plain name ("in"); a port of slot n of a variadic group is
	// "<group>.<n>.<port>" ("layer.3.video"), or "<group>.<n>" ("operands.2") when the port has the group's name.
	// With no slot, `group` is ignored and the key is `port`.
	KNURBS_API std::string port_key(std::string_view group, std::optional<std::uint32_t> slot, std::string_view port);

	// The reverse of port_key, for the ports of `ports`; the node's port set is needed to tell the short form from
	// the long one. Empty for a key that port_key could not have produced for a port of `ports` (the slot is not
	// checked against the group's min and max).
	KNURBS_API std::optional<port_ref> parse_port_key(const port_set& ports, std::string_view key);

	// The description of what flows through a port, as far as the port type alone does not say. Implemented by the
	// layers that own the data (and by tests).
	class KNURBS_API format : public object {
		public:
		// The port type this format belongs to.
		virtual std::string_view type() const noexcept = 0;
		virtual bool             equals(const format& other) const noexcept = 0;
		virtual std::string      describe() const = 0;
	};

	// The format of a list (a port of a list type): the formats of its items, in order, so its length too. An item may
	// have none (an empty ref). Two list formats are equal when their types are and their items are, one by one.
	// Immutable.
	class KNURBS_API list_format : public format {
		// Only created by create().
		list_format() noexcept = default;
		friend class detail::list_format_impl;

		public:
		// `type` is the port type of the list (such as list.video-gpu).
		static ref<list_format> create(std::string type, std::vector<ref<format>> items);

		const std::vector<ref<format>>& items() const noexcept;
	};

	// Nanoseconds on the core clock.
	using timestamp = std::int64_t;

	// Ticks per second, num/den. Both must be positive, and at most 1'000'000'000 ticks per second (so that ticks
	// land on distinct timestamps).
	struct rate {
		std::int64_t num;
		std::int64_t den;
	};

	// floor(k * 1'000'000'000 * den / num), without overflow in the intermediate, so that ticks of 60 and 30 per
	// second land on identical timestamps. Throws error::invalid_argument for an invalid rate or a negative k, and
	// error::out_of_range when the result does not fit.
	KNURBS_API timestamp tick_time(rate r, std::int64_t k);
	// The largest k with tick_time(r, k) <= t. Throws error::invalid_argument for an invalid rate or a negative t.
	KNURBS_API std::int64_t tick_index_at_or_before(rate r, timestamp t);

	// What flows through a port at one timestamp. A null `payload` is the fallback value (a transparent frame,
	// silence, no packets: whatever the consumer's type implies).
	struct value {
		ref<object> payload;
		ref<format> fmt;
	};

	class KNURBS_API value_list : public object {
		// Only created by create().
		value_list() noexcept = default;
		friend class detail::value_list_impl;

		public:
		static ref<value_list> create(std::vector<value> values);

		std::size_t size() const noexcept;
		// Throws error::out_of_range when `index` >= size().
		const value& at(std::size_t index) const;
	};

} // namespace knurbs::graph
