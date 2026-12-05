#pragma once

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
	};

} // namespace knurbs::graph
