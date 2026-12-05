#include "instance-holder.hpp"

#include <exception>
#include <string>
#include <utility>

namespace knurbs::graph::detail {

	instance_holder::instance_holder(node_id n, ref<node_instance> i, ref<thread::task_queue> queue, ref<log::logger> logger) noexcept
		: deferred_object(queue), node(n), instance(std::move(i)), retire_queue_(std::move(queue)), logger_(std::move(logger))
	{}

	instance_holder::~instance_holder()
	{
		// Nobody else holds it: no call is in flight. Activated and never deactivated (the executor went away, or the
		// node failed): deactivated now, here on the destruction queue.
		if (instance && life_ == life_state::active) {
			deactivate_retired();
		}
	}

	instance_holder::step instance_holder::begin()
	{
		std::unique_lock guard(lock_);
		for (;;) {
			switch (life_) {
			case life_state::activating:
			case life_state::deactivating:
				changed_.wait(guard);
				continue;
			case life_state::active:
				++in_flight_;
				return step::run;
			case life_state::inactive:
				if (retired_) {
					return step::skip; // it is not activated again
				}
				life_ = life_state::activating;
				return step::activate;
			}
		}
	}

	void instance_holder::end() noexcept
	{
		bool due = false;
		{
			std::lock_guard guard(lock_);
			--in_flight_;
			due = retire_due();
			changed_.notify_all();
		}
		if (due) {
			retire();
		}
	}

	void instance_holder::finish_transition(bool ok) noexcept
	{
		bool due = false;
		{
			std::lock_guard guard(lock_);
			life_ = life_ == life_state::activating && ok ? life_state::active : life_state::inactive;
			due   = retire_due();
			changed_.notify_all();
		}
		if (due) {
			retire();
		}
	}

	bool instance_holder::claim_idle() noexcept
	{
		std::lock_guard guard(lock_);
		if (retired_ || life_ != life_state::active || in_flight_ > 0) {
			return false;
		}
		life_ = life_state::deactivating;
		return true;
	}

	void instance_holder::forget_activation() noexcept
	{
		std::lock_guard guard(lock_);
		if (life_ == life_state::active) {
			life_ = life_state::inactive;
		}
	}

	bool instance_holder::set_current(bool current) noexcept
	{
		std::lock_guard guard(lock_);
		retired_ = !current;
		return retire_due();
	}

	bool instance_holder::retire_due() noexcept
	{
		if (!retired_ || life_ != life_state::active || in_flight_ > 0 || retire_pending_) {
			return false;
		}
		retire_pending_ = true;
		return true;
	}

	void instance_holder::retire() noexcept
	{
		if (retire_queue_) {
			try {
				retire_queue_->post([self = ref<instance_holder>::retain(this)] { self->run_retire(); });
				return;
			} catch (...) {
				// The queue is stopped (the core has shut down): here instead.
			}
		}
		run_retire();
	}

	void instance_holder::run_retire() noexcept
	{
		{
			std::lock_guard guard(lock_);
			retire_pending_ = false;
			// It may have become current again, or a call may have started meanwhile (that one's end() comes back here).
			if (!retired_ || life_ != life_state::active || in_flight_ > 0) {
				return;
			}
			life_ = life_state::deactivating;
		}
		deactivate_retired();
		finish_transition(true);
	}

	void instance_holder::deactivate_retired() noexcept
	{
		// A throw cannot disable the node: it belongs to the instance that took this one's place (or it left the plan).
		try {
			instance->deactivate();
		} catch (const std::exception& e) {
			if (logger_) {
				try {
					logger_->write(log::level::warning, "graph: node " + node.to_string() + ": deactivate() of a replaced instance threw: " + e.what());
				} catch (...) {
				}
			}
		} catch (...) {
		}
	}

} // namespace knurbs::graph::detail
