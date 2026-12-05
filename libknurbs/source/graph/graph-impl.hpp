#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/graph/domain.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/node.hpp"
#include "knurbs/graph/types.hpp"
#include "knurbs/ref.hpp"

namespace knurbs::graph::detail {

	struct pin_state {
		pin_id      id;
		std::string group; // empty for the pins of a missing node
		std::string port;  // the port name; the whole port key for the pins of a missing node
		bool        output  = false;
		bool        in_slot = false; // a port of a slot of a variadic group
		slot_id     slot;            // nil unless in_slot
		type_expr   type;            // empty for the pins of a missing node
	};

	struct slot_state {
		slot_id             id;
		ref<data>           settings;
		std::vector<pin_id> pins;
	};

	// The slots of one variadic group, in position order.
	struct group_state {
		std::string             name;
		std::vector<slot_state> slots;
	};

	struct node_state {
		node_id        id;
		std::string    type_id;
		std::uint32_t  type_version = 0;
		ref<data>      settings;
		ref<node_type> type; // empty for a missing node
		bool           missing = false;
		std::string    missing_reason; // see node_record
		port_set       ports; // from type->ports(settings)
		// The pins of the single groups in port order, or the on-demand pins of a missing node.
		std::vector<pin_id>                             single_pins;
		std::vector<group_state>                        groups; // the variadic groups, in port order
		std::map<pin_id, pin_state>                     pins;
		std::map<std::string, std::string, std::less<>> bound; // type variable -> type ID
	};

	struct graph_state {
		std::map<node_id, node_state>         nodes;
		std::vector<node_id>                  order; // insertion order, for snapshots
		std::unordered_map<pin_id, node_id>   pin_owner;
		std::vector<wire_record>              wires;
		std::vector<published_record>         published;

		bool has_wire(pin_id pin) const noexcept;
	};

	class snapshot_impl final : public snapshot {
		public:
		std::string                                           domain_;
		std::uint64_t                                         revision_ = 0;
		std::vector<node_record>                              nodes_;
		std::vector<wire_record>                              wires_;
		std::vector<published_record>                         published_;
		std::unordered_map<pin_id, endpoint>                  endpoints_;
		std::map<std::pair<node_id, std::string>, pin_id>     pins_;
	};

	class graph_impl final : public graph {
		// What an endpoint refers to: an existing pin, or one that connect() would make (a new slot at the end of a
		// variadic group, or an on-demand pin of a missing node).
		struct target {
			node_state*           node = nullptr;
			std::optional<pin_id> pin;
			bool                  new_slot    = false;
			bool                  new_missing = false;
			std::string           group;
			std::string           port;
			bool                  output = false;
			type_expr             type;
		};

		enum class mode {
			lookup,  // anything unknown is error::not_found
			connect, // unknown ports are error::invalid_argument, slots beyond the end error::out_of_range
		};

		weak<core>                 core_;
		ref<knurbs::graph::domain> domain_;
		std::string                domain_id_;
		mutable std::mutex         mutex_;
		graph_state                state_;
		std::atomic<std::uint64_t> revision_{0};

		ref<core>   lock_core() const;
		node_state  make_node(std::string_view type_id, ref<data> settings) const;
		void        insert_node(node_state n);
		node_state  load_node(const node_record& file) const;
		node_state& node(node_id id);
		const node_state& node(node_id id) const;

		static const port_group* decl_group(const node_state& n, std::string_view name);
		group_state&             variadic(node_state& n, std::string_view name);
		const group_state&       variadic(const node_state& n, std::string_view name) const;
		std::uint32_t            position_of(const node_state& n, const pin_state& p) const;
		std::string              key_of(const node_state& n, const pin_state& p) const;

		target resolve(const endpoint& e, mode m, std::optional<bool> want_output) const;
		pin_id materialize(const target& t);
		slot_state make_slot(node_state& n, const port_group& g);
		void       add_pin(node_state& n, pin_state p);
		void       erase_pins(node_state& n, const std::vector<pin_id>& pins);

		std::set<pin_id> drop_wires_of(const std::set<pin_id>& pins);
		void             drop_publications_of(const std::set<pin_id>& pins);
		void             settle(const std::set<pin_id>& touched);
		void             recheck_wires(node_state& n);
		void             bump() noexcept;

		public:
		graph_impl(weak<core> c, ref<knurbs::graph::domain> d);

		node_id add_node(std::string_view type_id, ref<data> settings);
		// For from_data only, on a graph nobody else has yet: adds the node of a graph file with the IDs of the file (of the
		// node, its slots and its pins), the settings migrated if its type is newer than the file's. A node whose type is not
		// registered (or newer than the registered one, or that throws while being asked for its ports) becomes a missing
		// node that keeps what the file says: slots and pins included. Pins of ports the type no longer has are dropped,
		// pins the file lacks are made. Throws error::invalid_argument for a node of another domain, an ID that is used
		// already, and slots of a group the type does not have or beyond its maximum.
		void add_node_with_id(const node_record& file);
		// For from_data only, after every node was added: adds the wires and publications of a graph file, in order. Those
		// that name a pin dropped by add_node_with_id are left out. The directions of the pins of missing nodes follow from
		// their wires and publications. Throws error::invalid_argument for a wire that does not run from an output to an
		// input, a second wire into one input, wires whose types disagree (or need a bridge), and a publication of an input
		// or with an invalid or repeated name.
		void load_links(const std::vector<wire_record>& wires, const std::vector<published_record>& published);
		void remove_node(node_id id);
		void    set_settings(node_id id, ref<data> settings);

		std::uint32_t slot_count(node_id id, std::string_view group) const;
		std::uint32_t add_slot(node_id id, std::string_view group, std::optional<std::uint32_t> at);
		void          remove_slot(node_id id, std::string_view group, std::uint32_t slot);
		void          move_slot(node_id id, std::string_view group, std::uint32_t from, std::uint32_t to);
		ref<data>     slot_settings(node_id id, std::string_view group, std::uint32_t slot) const;
		void          set_slot_settings(node_id id, std::string_view group, std::uint32_t slot, ref<data> settings);

		pin_id   pin(const endpoint& e) const;
		endpoint endpoint_of(pin_id id) const;

		std::vector<node_id>       insert_conversions(const plan& compiled);
		std::vector<node_id>       connect(const endpoint& output, const endpoint& input);
		void                       disconnect(const endpoint& input);
		void                       publish(const endpoint& output, std::string_view name);
		void                       unpublish(std::string_view name);
		std::optional<std::string> port_type(const endpoint& e) const;

		ref<knurbs::graph::snapshot> snapshot() const;
		std::uint64_t                revision() const noexcept
		{
			return revision_.load(std::memory_order_acquire);
		}
	};

} // namespace knurbs::graph::detail
