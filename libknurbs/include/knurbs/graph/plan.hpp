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

	// Why a node does not run.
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
	class KNURBS_API plan : public object {
		// Only created by compile().
		plan() noexcept = default;
		friend class detail::plan_impl;

		public:
		// The revision of the snapshot this plan was compiled from.
		std::uint64_t graph_revision() const noexcept;
		// The nodes that do not run, with the reason, in snapshot order.
		const std::vector<diagnostic>& disabled() const noexcept;
		// A topological order of every enabled node.
		std::vector<node_id> order() const;
		// Every wire of the snapshot, with its format.
		std::vector<wire_info> wires() const;
		// The format reported for an output port; empty when there is none (unknown port, or a disabled node).
		ref<format> output_format(const endpoint& e) const;
		// The format mismatches found, in order.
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
