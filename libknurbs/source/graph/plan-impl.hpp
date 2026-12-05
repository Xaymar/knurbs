#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "knurbs/graph/node.hpp"
#include "knurbs/graph/plan.hpp"

#include "instance-holder.hpp"

namespace knurbs::graph::detail {

	struct root_schedule {
		std::vector<node_id>              nodes;
		std::size_t                       deferred = 0;
		std::vector<std::vector<node_id>> groups;
	};

	class plan_impl final : public plan {
		public:
		std::uint64_t         revision = 0;
		std::vector<diagnostic> disabled;
		std::vector<node_id>  order;
		ref<snapshot>         snap; // what the plan was compiled from
		std::map<std::pair<node_id, std::string>, ref<format>> formats;
		std::vector<wire_info>       wire_list;
		std::vector<format_mismatch> mismatch_list;
		std::vector<root_info>       root_list;
		std::map<node_id, root_schedule> schedules;
		std::set<node_id>                breakers; // the enabled nodes with the breaks_cycles flag
		// The instances of the enabled nodes, as the compile took them from the store: the plan runs these, whatever the
		// store holds later.
		std::map<node_id, ref<instance_holder>> instances;
	};

} // namespace knurbs::graph::detail
