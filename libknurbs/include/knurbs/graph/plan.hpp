#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "knurbs/export.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/types.hpp"
#include "knurbs/object.hpp"
#include "knurbs/ref.hpp"

namespace knurbs::graph {

	namespace detail {
		class plan_impl;
	}

	// Why a node does not run (plan::disabled), or what is wrong with one that does (plan::warnings).
	struct diagnostic {
		node_id     node;
		std::string message;
	};

	// A wire of the plan with the format that flows through it (empty when the producer reports none).
	struct wire_info {
		endpoint    from;
		endpoint    to;
		ref<format> fmt;
	};

	// An input whose producer offers a format the consumer does not accept. The consumer is disabled.
	struct format_mismatch {
		endpoint    input;
		ref<format> offered;
		ref<format> wanted;
	};

	// A clock root of a plan and the rate it ticks at.
	struct root_info {
		node_id node;
		rate    r;
	};

	// A compiled graph: what the executor runs. Immutable.
	//
	// The plan runs the graph with its template and repeat nodes expanded: their inner nodes have IDs derived from the
	// expanded node's ID (uuid::derive), and order(), wires() and the schedules list those. What the plan reports
	// about the graph is about the graph's own nodes: disabled() and mismatches() name the expanded node where an inner
	// node is concerned, and output_format() takes the outputs of an expanded node.
	class KNURBS_API plan : public object {
		// Only created by compile().
		plan() noexcept = default;
		friend class detail::plan_impl;

		public:
		// The revision of the snapshot this plan was compiled from.
		std::uint64_t graph_revision() const noexcept;
		// The nodes that do not run, with the reason, in snapshot order. A disabled node inside a template or repeat
		// group is reported on the node it was expanded from, as "inner node <type id> (<inner id>): <reason>", once per
		// reason (" (and N more inner nodes)" when other inner nodes of it have the same one).
		const std::vector<diagnostic>& disabled() const noexcept;
		// What the compile found wrong with nodes that do run, such as a get node whose index is outside its list (it
		// gives the fallback value then), in snapshot order and reported on the graph's own nodes like disabled().
		const std::vector<diagnostic>& warnings() const noexcept;
		// A topological order of every enabled node.
		std::vector<node_id> order() const;
		// Every wire of the expanded snapshot, with its format.
		std::vector<wire_info> wires() const;
		// The format reported for an output port; empty when there is none (unknown port, or a disabled node). An output
		// of an expanded template or repeat node gives the format of the inner output that replaced it.
		ref<format> output_format(const endpoint& e) const;
		// The format mismatches found, in order, on inputs of the graph: one on an inner input that an input of an
		// expanded node feeds is reported on that node's input (once per input), so that graph::insert_conversions()
		// puts the convert node on the graph's wire. One between two inner nodes is left out; disabled() reports it.
		std::vector<format_mismatch> mismatches() const;
		// The enabled nodes with the clock_root flag, sorted by node ID.
		std::vector<root_info> roots() const;
		// What a tick of `root` runs, in dependency order: the enabled nodes it depends on, ending with the root
		// itself, then the deferred section: the nodes only needed through the input of a breaks_cycles node (those
		// run after the root, for the next tick). Every node appears once. Throws error::invalid_argument when `root`
		// is not a root of this plan.
		std::vector<node_id> schedule(node_id root) const;
		// The index in schedule(root) where the deferred section starts (the size when there is none). Throws
		// error::invalid_argument when `root` is not a root of this plan.
		std::size_t deferred_start(node_id root) const;
		// schedule(root) split into dependency levels: every node of a level depends only on earlier levels, so an
		// executor may run a level in parallel. The levels of the deferred section come after the root's level and
		// are never shared with the main section. Nodes within a level are sorted by node ID. Throws
		// error::invalid_argument when `root` is not a root of this plan.
		std::vector<std::vector<node_id>> independent_groups(node_id root) const;
	};

} // namespace knurbs::graph
