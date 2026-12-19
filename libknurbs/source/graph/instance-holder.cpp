#include "instance-holder.hpp"

#include <exception>
#include <string>
#include <utility>

namespace knurbs::graph::detail {

	instance_holder::instance_holder(node_id n, ref<node_instance> i, std::string settings_json, ref<thread::task_queue> queue, ref<log::logger> logger) noexcept
		: deferred_object(queue), node(n), instance(std::move(i)), retire_queue_(std::move(queue)), logger_(std::move(logger)), applied_json_(std::move(settings_json))
	{}

	instance_holder::~instance_holder()
	{
		// Nobody else holds it: no call is in flight. Activated and never deactivated (the executor went away, or the
		// node failed): deactivated now, here on the destruction queue.
		if (instance && life_ == life_state::active) {
			deactivate_retired("an instance that was let go of");
		}
	}

	instance_holder::step instance_holder::begin(std::uint64_t seq, const std::string& json, bool process)
	{
		std::unique_lock guard(lock_);
		for (;;) {
			if (life_ != life_state::inactive && life_ != life_state::active) {
				changed_.wait(guard); // a transition is in flight
				continue;
			}
			if (seq > applied_seq_) {
				if (json == applied_json_) {
					applied_seq_ = seq; // a newer plan with the same settings
					continue;
				}
				if (in_flight_ > 0) {
					++updates_waiting_;
					changed_.wait(guard);
					--updates_waiting_;
					continue;
				}
				resume_       = life_;
				life_         = life_state::updating;
				pending_seq_  = seq;
				pending_json_ = json;
				return step::update;
			}
			if (updates_waiting_ > 0) {
				changed_.wait(guard); // the update goes first
				continue;
			}
			if (life_ == life_state::active || !process) {
				if (process && processing_) {
					changed_.wait(guard); // one process() at a time
					continue;
				}
				++in_flight_;
				processing_ = processing_ || process;
				return step::run;
			}
			if (retired_) {
				return step::skip; // it is not activated again
			}
			if (in_flight_ > 0) {
				changed_.wait(guard); // active_inputs() of the inactive instance
				continue;
			}
			life_ = life_state::activating;
			return step::activate;
		}
	}

	void instance_holder::end(bool process) noexcept
	{
		bool due = false;
		{
			std::lock_guard guard(lock_);
			--in_flight_;
			if (process) {
				processing_ = false;
			}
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

	void instance_holder::finish_update() noexcept
	{
		bool due = false;
		{
			std::lock_guard guard(lock_);
			life_         = resume_;
			applied_seq_  = pending_seq_;
			applied_json_ = std::move(pending_json_);
			pending_json_.clear();
			due = retire_due();
			changed_.notify_all();
		}
		if (due) {
			retire();
		}
	}

	bool instance_holder::claim_idle() noexcept
	{
		std::lock_guard guard(lock_);
		if (retired_ || failed_ || life_ != life_state::active || in_flight_ > 0) {
			return false;
		}
		life_ = life_state::deactivating;
		return true;
	}

	bool instance_holder::mark_failed() noexcept
	{
		std::lock_guard guard(lock_);
		failed_ = true;
		return retire_due();
	}

	void instance_holder::clear_failure() noexcept
	{
		std::lock_guard guard(lock_);
		failed_ = false;
	}

	bool instance_holder::set_current(bool current) noexcept
	{
		std::lock_guard guard(lock_);
		retired_ = !current;
		return retire_due();
	}

	bool instance_holder::retire_due() noexcept
	{
		if ((!retired_ && !failed_) || life_ != life_state::active || in_flight_ > 0 || retire_pending_) {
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
		const char* what = "a replaced instance";
		{
			std::lock_guard guard(lock_);
			retire_pending_ = false;
			// It may have become current again (or re-enabled), or a call may have started meanwhile (that one's end()
			// comes back here).
			if ((!retired_ && !failed_) || life_ != life_state::active || in_flight_ > 0) {
				return;
			}
			if (!retired_) {
				what = "a failed instance";
			}
			life_ = life_state::deactivating;
		}
		deactivate_retired(what);
		finish_transition(true);
	}

	void instance_holder::deactivate_retired(const char* what) noexcept
	{
		// A throw cannot disable the node: it belongs to the instance that took this one's place, it left the plan, or it
		// is disabled already.
		try {
			instance->deactivate();
		} catch (const std::exception& e) {
			if (logger_) {
				try {
					logger_->write(log::level::warning, "graph: node " + node.to_string() + ": deactivate() of " + what + " threw: " + e.what());
				} catch (...) {
				}
			}
		} catch (...) {
		}
	}

} // namespace knurbs::graph::detail
