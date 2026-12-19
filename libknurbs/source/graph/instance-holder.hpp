#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>

#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/node.hpp"
#include "knurbs/log.hpp"
#include "knurbs/object.hpp"
#include "knurbs/ref.hpp"
#include "knurbs/thread.hpp"

namespace knurbs::graph::detail {

	// One node instance, as the store, the plans and the executor share it, with the lifecycle of that instance. Calls
	// into the instance are ordered: activate, (process)*, deactivate, activate, ...; an activate, update or deactivate
	// in flight excludes every other call, and waits for the calls in flight (process, active_inputs). process() calls are
	// serialized too: one at a time, in the order the threads get to the instance (not necessarily timestamp order, when
	// ticks of different roots run at once); active_inputs() may run while process() does. Each instance has
	// a lifecycle of its own: one that replaced another instance of its node activates and runs without waiting for the
	// old one to be deactivated, so the two may overlap briefly.
	//
	// Settings belong to plans: the instance is update()d, as a step of its lifecycle, the first time a call comes from
	// a plan newer (a higher sequence number) than the one whose settings it has, if that plan's settings differ. A call
	// from an older plan runs with the settings the instance has.
	//
	// Deleted on the destruction queue, whichever thread lets go of it last (a plan the frontend kept, for example):
	// an instance that is still activated then gets deactivate() there, and is released there.
	class instance_holder final : public thread::deferred_object {
		public:
		// What a thread that wants to call into the instance is told to do next.
		enum class step : std::uint8_t {
			skip,     // do not call it (a retired instance that is not activated)
			run,      // call it now, then end()
			activate, // call activate(), then finish_transition(ok)
			update,   // call update() with the plan's settings, then finish_update()
		};

		// `settings_json` are the settings `instance` was created with. `queue` (the core's destruction queue) is where a
		// retired instance is deactivated.
		instance_holder(node_id node, ref<node_instance> instance, std::string settings_json, ref<thread::task_queue> queue, ref<log::logger> logger) noexcept;
		~instance_holder() override;

		const node_id            node;
		const ref<node_instance> instance;

		// For a call from the plan with the sequence number `seq`, whose settings for the node are `json`: process() when
		// `process` (which needs the instance activated), else active_inputs() (which does not). Waits while a transition
		// is in flight, and an update while calls are in flight, then decides.
		// A process() waits for the one in flight to end.
		step begin(std::uint64_t seq, const std::string& json, bool process);
		// Ends the call begun by begin() with step::run; `process` as given to begin().
		void end(bool process) noexcept;
		// Ends the activate (`ok`: it returned) or deactivate transition begun by begin() or claim_idle().
		void finish_transition(bool ok) noexcept;
		// Ends the update begun by begin(), whether update() returned or threw (the node is disabled then).
		void finish_update() noexcept;
		// Claims deactivate() of an activated instance that is neither retired nor failed and has no call in flight.
		bool claim_idle() noexcept;
		// The node threw: the instance is deactivated like a retired one (on the destruction queue, once no call is in
		// flight), best effort. Returns true when the caller has to call retire() once it holds no lock.
		bool mark_failed() noexcept;
		// The node was re-enabled: the instance activates again before its next process (if it was deactivated).
		void clear_failure() noexcept;

		// Marks the instance as run by the current plan, or retired from it. Returns true when the caller has to call
		// retire() once it holds no lock (the instance is activated and idle).
		bool set_current(bool current) noexcept;
		// Has a retired (or failed), activated instance deactivated on the destruction queue (on the calling thread once
		// the queue is stopped). A call that is still in flight does it when it ends instead.
		void retire() noexcept;

		private:
		ref<thread::task_queue> retire_queue_; // the destruction queue
		ref<log::logger>        logger_;

		enum class life_state : std::uint8_t {
			inactive,
			activating,
			active,
			deactivating,
			updating,
		};
		mutable std::mutex      lock_;
		std::condition_variable changed_;
		life_state              life_            = life_state::inactive;
		life_state              resume_          = life_state::inactive; // what an update returns to
		std::uint32_t           in_flight_       = 0;
		std::uint32_t           updates_waiting_ = 0; // for the calls in flight to end; no call starts meanwhile
		bool                    processing_      = false; // a process() is in flight
		bool                    retired_         = false;
		bool                    failed_          = false; // the node threw (see mark_failed)
		bool                    retire_pending_  = false; // a retire task is queued
		std::uint64_t           applied_seq_     = 0;     // the plan whose settings the instance has (0: create())
		std::string             applied_json_;
		std::uint64_t           pending_seq_ = 0; // of the update in flight
		std::string             pending_json_;

		// Under lock_: true when a retire task is due now (and marks it queued).
		bool retire_due() noexcept;
		// On the destruction queue: deactivates the instance if it is still retired (or failed), activated and idle.
		void run_retire() noexcept;
		// Calls deactivate() on the instance with no lock held; a throw is logged at level::warning, since the node now
		// belongs to another instance, left the plan or is disabled already. `what` says which instance it is.
		void deactivate_retired(const char* what) noexcept;
	};

} // namespace knurbs::graph::detail
