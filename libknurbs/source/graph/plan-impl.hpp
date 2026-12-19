#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "knurbs/graph/node.hpp"
#include "knurbs/graph/plan.hpp"

#include "instance-holder.hpp"
#include "subgraph.hpp"

namespace knurbs::graph::detail {

	struct root_schedule {
		std::vector<node_id>              nodes;
		std::size_t                       deferred = 0;
		std::vector<std::vector<node_id>> groups;
	};

	// Diagnostics of the nodes of an expanded snapshot, as the user's graph shows them: what a node inside a template or
	// repeat group says goes to the node it was expanded from, once per message ("inner node <type> (<id>): <message>",
	// and how many more of its inner nodes say the same, the iterations of a repeat group for example).
	class diagnostics_builder {
		public:
		explicit diagnostics_builder(const expansion_origins& origins) : origins_(origins) {}

		void add(node_id n, std::string_view type, const std::string& message)
		{
			auto from = origins_.nodes.find(n);
			if (from == origins_.nodes.end()) {
				list_.push_back({n, message});
				return;
			}
			auto [it, added] = inner_.try_emplace({from->second, message}, list_.size(), 0);
			if (added) {
				list_.push_back({from->second, "inner node " + std::string(type) + " (" + n.to_string() + "): " + message});
			} else {
				++it->second.second;
			}
		}

		std::vector<diagnostic> finish() &&
		{
			for (auto& [key, at] : inner_) {
				if (at.second > 0) {
					list_[at.first].message += " (and " + std::to_string(at.second) + " more inner nodes)";
				}
			}
			return std::move(list_);
		}

		private:
		const expansion_origins&                                        origins_;
		std::vector<diagnostic>                                         list_;
		// (outer node, message) -> (index in list_, how many more)
		std::map<std::pair<node_id, std::string>, std::pair<std::size_t, std::size_t>> inner_;
	};

	class plan_impl final : public plan {
		public:
		std::uint64_t         revision = 0;
		std::vector<diagnostic> disabled; // on the nodes of `source` (see diagnostics_builder)
		std::vector<diagnostic> warnings; // likewise
		std::vector<node_id>  order;
		ref<snapshot>         snap;   // what the plan was compiled from: `source` with its templates and repeat groups expanded
		ref<snapshot>         source; // the snapshot compile() was given (the graph the user edits)
		expansion_origins     origins; // where the nodes and pins of `snap` came from in `source`
		std::map<std::pair<node_id, std::string>, ref<format>> formats;
		std::vector<wire_info>       wire_list;
		std::vector<format_mismatch> mismatch_list;
		std::vector<root_info>       root_list;
		std::map<node_id, root_schedule> schedules;
		std::set<node_id>                breakers; // the enabled nodes with the breaks_cycles flag
		// The instances of the enabled nodes, as the compile took them from the store: the plan runs these, whatever the
		// store holds later.
		std::map<node_id, ref<instance_holder>> instances;

		// The outputs of the expanded template and repeat nodes of `source` -> the inner outputs of `snap` that replaced
		// them.
		std::map<std::pair<node_id, std::string>, endpoint> expanded_outputs;

		// The output of `snap` that is the output `e` of `snap` or of `source` (an expanded node's output is the inner
		// output that replaced it).
		endpoint inner_output(const endpoint& e) const
		{
			auto it = expanded_outputs.find({e.node, e.port});
			return it != expanded_outputs.end() ? it->second : e;
		}
	};

} // namespace knurbs::graph::detail
