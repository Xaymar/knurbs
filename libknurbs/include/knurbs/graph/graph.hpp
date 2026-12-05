#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/export.hpp"
#include "knurbs/object.hpp"
#include "knurbs/ref.hpp"
#include "knurbs/uuid.hpp"

namespace knurbs {
	class core;
}

namespace knurbs::graph {

	namespace detail {
		class graph_impl;
		class snapshot_impl;
	} // namespace detail

	// Node, slot and pin IDs. New ones are UUIDv7 (uuid::generate), so no two IDs on one system collide; nodes and
	// pins made by expanding templates and repeat groups derive theirs from the parent (uuid::derive). The nil UUID
	// is invalid.
	using node_id = uuid;
	using slot_id = uuid;
	using pin_id  = uuid;

	// A port of a node by its port key (see port_key), resolved against the current slot positions. A convenience
	// for callers: the graph itself keys everything by pin ID.
	struct endpoint {
		node_id     node;
		std::string port;
	};

	struct pin_record {
		pin_id      id;
		std::string key; // the port key at the slot's current position
		bool        output;
		std::string port; // the port name, without group and slot
		slot_id     slot; // the slot the pin belongs to; nil for the pin of a single port
	};

	struct slot_record {
		slot_id     id;
		std::string group;
		ref<data>   settings;
	};

	struct node_record {
		node_id                                            id;
		std::string                                        type_id;
		std::uint32_t                                      type_version;
		ref<data>                                          settings;
		std::vector<slot_record>                           slots; // in slot order, group by group
		std::vector<pin_record>                            pins;
		std::map<std::string, std::string, std::less<>>    bound_types; // type variable -> type ID, bound ones only
		bool                                               missing; // the type is not registered
		// Why a node of a registered type is missing anyway, when it is (its type is older than the one the node was
		// saved with, or refused its settings); empty otherwise.
		std::string missing_reason;
	};

	// Wires reference pins, never positions.
	struct wire_record {
		pin_id from;
		pin_id to;
	};

	struct published_record {
		std::string name;
		pin_id      output;
	};

	// The state of a graph at one revision. Immutable: its settings are copies that later edits never touch.
	class KNURBS_API snapshot : public object {
		// Only created by graph::snapshot().
		snapshot() noexcept = default;
		friend class detail::snapshot_impl;

		public:
		std::string_view                     domain() const noexcept;
		std::uint64_t                        revision() const noexcept;
		const std::vector<node_record>&      nodes() const noexcept;
		const std::vector<wire_record>&      wires() const noexcept;
		const std::vector<published_record>& published() const noexcept;
		// Empty for a pin that is not in the snapshot.
		std::optional<endpoint> endpoint_of(pin_id pin) const;
		std::optional<pin_id>   pin_of(const endpoint& e) const;
	};

	class plan;

	// A graph of nodes of one domain. Thread-safe (one mutex). Every successful edit increments the revision once.
	//
	// Errors: an unknown node is error::not_found. An unknown port, an output used as an input or the other way
	// round, a type mismatch ("type mismatch: <a> vs <b>"), a type outside a variable's class ("<type> is not
	// <class>") and an invalid published name are error::invalid_argument. A second wire into an input and a
	// duplicate published name are error::already_exists.
	class KNURBS_API graph : public object {
		// Only created by create().
		graph() noexcept = default;
		friend class detail::graph_impl;

		public:
		// A graph of the domain `domain_id` of `c` (error::not_found for an unknown domain). Holds a weak<core> and
		// freezes the domain.
		static ref<graph> create(ref<core> c, std::string_view domain_id);

		// Adds a node with a fresh ID and fresh pin IDs. A type of another domain is error::invalid_argument. An
		// unregistered type ID makes a `missing` node: its pins are made on demand by the wires that reference them,
		// and no types are checked on its side. Variadic groups start with `min` slots.
		node_id add_node(std::string_view type_id, ref<data> settings);
		// Also removes the node's wires and publications.
		void remove_node(node_id node);
		// Ports that are gone with the new settings lose their wires and publications; the other pins keep their IDs.
		void set_settings(node_id node, ref<data> settings);

		// Slots of variadic groups. Port keys hold slot positions; removing or moving a slot only changes positions,
		// so wires, publications and slot settings stay with their pins and slots. A slot number outside the group
		// and adding a slot beyond `max` are error::out_of_range; removing one below `min` is
		// error::invalid_argument, as is a group that is not variadic.
		std::uint32_t slot_count(node_id node, std::string_view group) const;
		// Returns the position of the new slot (by default the end).
		std::uint32_t add_slot(node_id node, std::string_view group, std::optional<std::uint32_t> at = {});
		// Drops the wires and publications of the slot's pins.
		void      remove_slot(node_id node, std::string_view group, std::uint32_t slot);
		void      move_slot(node_id node, std::string_view group, std::uint32_t from, std::uint32_t to);
		ref<data> slot_settings(node_id node, std::string_view group, std::uint32_t slot) const;
		void      set_slot_settings(node_id node, std::string_view group, std::uint32_t slot, ref<data> settings);

		// Translate between endpoints and pins; error::not_found for unknown ones.
		pin_id   pin(const endpoint& e) const;
		endpoint endpoint_of(pin_id pin) const;

		// Wires `output` to `input` and returns the nodes it inserted (usually none). When both types are fixed and
		// differ, and the domain has a bridge for the pair, the bridge node is added (with the settings key
		// `auto-inserted` = true) and wired in between, in one edit. Connecting to slot `slot_count` of a variadic
		// group adds that slot first.
		std::vector<node_id> connect(const endpoint& output, const endpoint& input);
		// Removes the wire into `input` (error::not_found when there is none). In an `auto_shrink` group, a slot left
		// with no wires is removed, but never below `min`.
		void disconnect(const endpoint& input);

		// Fixes the format mismatches of `compiled` (a plan of this graph): for every mismatch whose input is still
		// wired to the same output as in the plan, asks the domain's converter for the input's type and, when it returns
		// settings, adds that converter node (with the settings key `auto-inserted` = true) between the two, all in one
		// edit. Mismatches without a converter, or with empty settings, are left alone. Returns the inserted nodes; the
		// caller compiles again.
		std::vector<node_id> insert_conversions(const plan& compiled);

		// `name` must be a valid key.
		void publish(const endpoint& output, std::string_view name);
		void unpublish(std::string_view name);

		// The port's fixed type, or the type its variable is bound to; empty while the variable is unbound (and for
		// the ports of a missing node).
		std::optional<std::string> port_type(const endpoint& e) const;

		ref<knurbs::graph::snapshot> snapshot() const;
		std::uint64_t                revision() const noexcept;
	};

} // namespace knurbs::graph
