#include "instance-store.hpp"

#include <utility>
#include <vector>

namespace knurbs::graph {

	namespace detail {

		ref<node_instance> instance_store_impl::find(node_id node) const
		{
			std::lock_guard lock(mutex_);
			auto            it = entries_.find(node);
			return it == entries_.end() ? ref<node_instance>() : it->second.holder->instance;
		}

		ref<instance_holder> instance_store_impl::acquire(node_id node, std::string_view type_id, const ref<node_type>& type, const data& settings,
			const ref<thread::task_queue>& queue, const ref<log::logger>& logger)
		{
			std::string json = settings.to_json();

			ref<instance_holder> existing;
			bool               changed = false;
			{
				std::lock_guard lock(mutex_);
				auto            it = entries_.find(node);
				if (it != entries_.end() && it->second.type_id == type_id && it->second.type.get() == type.get()) {
					existing = it->second.holder;
					changed  = it->second.settings_json != json;
				}
			}

			if (existing) {
				if (changed) {
					existing->instance->update(settings);
					std::lock_guard lock(mutex_);
					auto            it = entries_.find(node);
					if (it != entries_.end() && it->second.holder.get() == existing.get()) {
						it->second.settings_json = std::move(json);
					}
				}
				return existing;
			}

			auto  created = make<instance_holder>(node, type->create(settings), queue, logger);
			entry replaced;
			{
				std::lock_guard lock(mutex_);
				auto&           slot = entries_[node];
				replaced             = std::move(slot); // destroyed after the lock is released
				slot                 = entry{std::string(type_id), type, std::move(json), created};
			}
			return created;
		}

		void instance_store_impl::retain_only(const std::set<node_id>& keep)
		{
			std::vector<entry> dropped; // destroyed after the lock is released
			std::lock_guard    lock(mutex_);
			for (auto it = entries_.begin(); it != entries_.end();) {
				if (keep.contains(it->first)) {
					++it;
				} else {
					dropped.push_back(std::move(it->second));
					it = entries_.erase(it);
				}
			}
		}

	} // namespace detail

	ref<node_instance> instance_store::find(node_id node) const
	{
		return static_cast<const detail::instance_store_impl*>(this)->find(node);
	}

	ref<instance_store> instance_store::create()
	{
		return make<detail::instance_store_impl>();
	}

} // namespace knurbs::graph
