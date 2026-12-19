#pragma once

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

#include "knurbs/data.hpp"
#include "knurbs/export.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/node.hpp"
#include "knurbs/log.hpp"
#include "knurbs/ref.hpp"
#include "knurbs/thread.hpp"

#include "instance-holder.hpp"

namespace knurbs::graph::detail {

	class instance_store_impl final : public instance_store {
		struct entry {
			std::string        type_id;
			ref<node_type>     type; // the type the instance came from; a replaced type invalidates the instance
			ref<instance_holder> holder;
		};

		mutable std::mutex          mutex_;
		std::map<node_id, entry>    entries_;

		public:
		ref<node_instance> find(node_id node) const;
		// The instance of `node`: created from `type` with `settings` when new or when the type ID or the registered type
		// changed. An existing instance is not update()d here (a plan may be running it): the executor does that when a
		// plan with other settings reaches it. Calls into plugin code outside the lock; may throw what the plugin throws
		// (the entry is then left as it was). A new instance gets a holder that retires and releases it on `queue`.
		ref<instance_holder> acquire(node_id node, std::string_view type_id, const ref<node_type>& type, const data& settings,
			const ref<thread::task_queue>& queue, const ref<log::logger>& logger);
		// Forgets the instances of the nodes not in `keep` (their nodes left the graph). The instances are released after
		// the lock; whoever still holds one (a plan, the executor) keeps it alive.
		void retain_only(const std::set<node_id>& keep);
	};

} // namespace knurbs::graph::detail
