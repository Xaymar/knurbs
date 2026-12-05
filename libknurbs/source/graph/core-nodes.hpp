#pragma once

#include <string>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/graph/node.hpp"
#include "knurbs/registry.hpp"

namespace knurbs::graph::detail {

	// Registers the node types every core has: the structural ones (previous-frame, repeat, template, collect) and the
	// list nodes (make-list, get, length, concat).
	void register_core_node_types(registry& r);

	// What the compiler tells a core list node when it resolves formats, beyond what output_formats gets: a list's
	// length is known at compile time from the node's slots, whether or not its items report formats.
	struct list_resolve {
		std::vector<std::string> inputs;   // the keys of the node's inputs (all required, so all wired)
		std::string              out_type; // the type of the output `out`; empty while it is unbound
	};

	struct list_resolution {
		format_map  formats;
		std::string warning; // for plan::warnings(); empty when there is none
	};

	// Implemented by the instances of the core list nodes; the compiler calls resolve() in place of output_formats().
	// Same rules as output_formats: must not change the instance's state.
	class list_node {
		public:
		virtual list_resolution resolve(const format_map& offered, const list_resolve& what, const data& settings) = 0;

		protected:
		~list_node() = default;
	};

} // namespace knurbs::graph::detail
