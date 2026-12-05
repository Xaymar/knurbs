#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "knurbs/graph/plan.hpp"

namespace knurbs::graph::detail {

	class plan_impl final : public plan {
		public:
		std::uint64_t         revision = 0;
		std::vector<diagnostic> disabled;
		std::vector<node_id>  order;
		ref<snapshot>         snap; // what the plan was compiled from
		std::map<std::pair<node_id, std::string>, ref<format>> formats;
		std::vector<wire_info>       wire_list;
		std::vector<format_mismatch> mismatch_list;
	};

} // namespace knurbs::graph::detail
