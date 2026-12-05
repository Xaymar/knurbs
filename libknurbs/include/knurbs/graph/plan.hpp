#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "knurbs/export.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/object.hpp"

namespace knurbs::graph {

	namespace detail {
		class plan_impl;
	}

	// Why a node does not run.
	struct diagnostic {
		node_id     node;
		std::string message;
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
	};

} // namespace knurbs::graph
