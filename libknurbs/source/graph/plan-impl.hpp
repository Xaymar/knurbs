#pragma once

#include <cstdint>
#include <vector>

#include "knurbs/graph/plan.hpp"

namespace knurbs::graph::detail {

	class plan_impl final : public plan {
		public:
		std::uint64_t         revision = 0;
		std::vector<diagnostic> disabled;
		std::vector<node_id>  order;
	};

} // namespace knurbs::graph::detail
