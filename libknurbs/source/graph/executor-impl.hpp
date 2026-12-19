#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/function.hpp"
#include "knurbs/graph/executor.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/node.hpp"
#include "knurbs/log.hpp"
#include "knurbs/ref.hpp"
#include "knurbs/thread.hpp"

#include "instance-holder.hpp"

namespace knurbs::graph::detail {

	// The state of a cached result: claimed by nobody yet, being evaluated by one thread (others wait), or there.
	enum class entry_state : std::uint8_t {
		pending,
		running,
		done,
	};

	// A result of a node at one time, for one result generation (see exec_node::result_gen).
	struct cache_entry {
		timestamp     time  = 0;
		std::uint64_t gen   = 0;
		entry_state   state = entry_state::pending;
		value_map     outputs;
	};

	// A value an input of a cycle-breaking node had at one time, and where it came from (see capture_target::source).
	struct capture {
		timestamp   time;
		value       v;
		std::string source;
	};

	// What the executor keeps about one node across plans.
	class node_runtime final : public object {
		public:
		explicit node_runtime(node_id n) : id(n) {}

		const node_id id;

		// Guarded by the executor's mutex.
		std::vector<cache_entry> cache; // at most `history` done entries, plus those running
		// Notified (under the executor's mutex) when an entry of this node became done; only the threads waiting for
		// this node wake up.
		std::condition_variable done;
		// Of a node that breaks cycles: the values its inputs were given, per input key, sorted by time, and the
		// instance they were captured for (a recreated instance starts over).
		std::map<std::string, std::vector<capture>, std::less<>> captures;
		ref<instance_holder>                                     captured_for;

		// Guarded by `lock` (never held while plugin code runs).
		mutable std::mutex lock;
		std::uint64_t      runs       = 0;
		std::int64_t       last_ns    = 0;
		std::int64_t       average_ns = 0;
		std::int64_t       max_ns     = 0;
		bool               failed     = false;
		std::string        failure;
		std::string        result_key; // of the newest prepared plan; cleared when the node leaves the plan
		std::uint64_t      result_gen = 0;
		// The settings the node runs under: a plan with other settings (another generation) re-enables a failed node.
		std::string   settings_json;
		std::uint64_t settings_gen = 0;

		// Ticks that have this node in their activity, and the latest tick time at which some root used it. The
		// lifecycle itself belongs to each instance (instance_holder).
		std::uint32_t users       = 0;
		timestamp     last_active = 0;

		void record_run(std::int64_t ns) noexcept;
		// Records that the node threw, if `gen` is still the generation of its settings (a plan with other settings was
		// prepared since: the failure belongs to settings that no longer apply). Only the first failure is kept.
		// Returns true when this call disabled the node.
		bool fail(const char* what, std::uint64_t gen) noexcept;
		bool is_failed() const noexcept;
		// Called when a plan is prepared: returns the generation of `json`, a new one when the settings changed, which
		// re-enables a failed node (`reenabled` is set then: its instance activates again).
		std::uint64_t settle(std::string json, bool& reenabled);
		// Called when a plan is prepared: returns the result generation for `key` (what the node's results depend on:
		// its instance, settings and inputs, with their result generations), a new one when `key` changed.
		std::uint64_t result_generation(std::string key);
		// Called when the node left the current plan: should it come back, its old results are not served.
		void left_plan() noexcept;
		// A tick takes the node into its activity at `t`, and leaves it again.
		void enter(timestamp t) noexcept;
		void leave() noexcept;
		// Claims deactivate() of `holder` (see instance_holder::claim_idle) when no tick uses the node and it was last
		// used before `limit`.
		bool claim_idle(instance_holder& holder, timestamp limit) noexcept;
	};

	// Where an input's value comes from.
	struct input_source {
		std::string key;
		node_id     node;
		std::string port;
		ref<format> fmt; // the format the plan negotiated for the wire; null when there is none
	};

	// An output that feeds an input of a node that breaks cycles: its values are captured for that node.
	struct capture_target {
		std::string        port;
		ref<node_runtime>  breaker;
		ref<instance_holder> breaker_instance;
		std::string        input;
		// The producer's output, its result generation and the wire's resolved format in the plan: the breaker only
		// takes captures whose source is the one its own plan has for the input.
		std::string source;
	};

	// One node of a prepared plan: its instance, wiring and persistent state. What dispatch() holds for a call.
	class exec_node final : public object {
		public:
		node_id                     id;
		std::string                 type_id;
		const node_record*          record = nullptr; // in the plan's snapshot, which the prepared plan holds
		ref<instance_holder>        holder;           // the instance with its lifecycle
		ref<node_instance>          instance;         // holder->instance
		ref<node_runtime>           state;
		bool                        breaks_cycles = false;
		bool                        keep_active   = false; // the setting `keep-active`
		ref<data>                   settings;              // as in the plan: what the instance is update()d with
		std::string                 settings_json;
		std::uint64_t               settings_gen  = 0;
		// Results are cached per time and result generation: a plan in which the node, or anything upstream of it, has
		// another instance, other settings or other wiring does not take the results of an older plan.
		std::uint64_t               result_gen = 0;
		ref<log::logger>            logger;
		std::vector<input_source>   inputs;
		std::vector<capture_target> captures;
		// Of a node that breaks cycles: per input key, the source of the captures it takes (capture_target::source).
		std::map<std::string, std::string, std::less<>> capture_sources;
	};

	struct root_run {
		std::vector<ref<exec_node>> nodes; // the schedule
		std::size_t                 deferred = 0;
		// The nodes that break cycles: they need nothing of the tick, so they run first, all at once.
		std::vector<ref<exec_node>> breakers;
		// The rest of the schedule by dependency level (plan::independent_groups): a level's nodes run concurrently.
		std::vector<std::vector<ref<exec_node>>> levels;
		rate                                     clock;
	};

	// What a tick asks of a node that takes part in it: the inputs it is given (all connected ones when `all`).
	struct node_activity {
		bool                     all = true;
		std::vector<std::string> inputs;
	};
	// The nodes a tick runs, by ID.
	using activity_map = std::map<node_id, node_activity>;

	// A plan with everything a tick needs resolved up front. Deleted on the core's destruction queue, whichever thread
	// releases it last (a tick, a worker, set_plan): it holds node states and instances. Once its nodes are released,
	// the executor forgets the states that no plan uses any more.
	class prepared_plan final : public thread::deferred_object {
		public:
		prepared_plan(ref<thread::task_queue> queue, weak<executor> owner) noexcept : deferred_object(std::move(queue)), owner_(std::move(owner)) {}
		~prepared_plan() override;

		ref<plan>                         source;
		std::uint64_t                     seq = 0; // set_plan order: a higher one is a newer plan
		std::map<node_id, ref<exec_node>> nodes;
		std::map<node_id, root_run>       roots;
		// The slowest root's period plus the 1 ns that rounding of tick times can add: a node that no root used for
		// longer is deactivated.
		timestamp idle_limit = 1;
		// Set by the first node that reports a format change while running this plan.
		std::atomic<bool> stale{false};

		private:
		weak<executor> owner_;
	};

	class executor_impl;

	// One group of nodes that run concurrently: the ticking thread and the workers claim nodes one by one.
	struct level_job {
		std::vector<ref<exec_node>>        nodes;
		ref<prepared_plan>                 keep;
		executor_impl*                     owner;
		timestamp                          t;
		const std::map<node_id, value_map>* local; // only valid until the job is complete
		const activity_map*                act;   // likewise
		std::vector<value_map>             results;

		std::atomic<std::size_t> next{0};
		std::mutex               lock;
		std::condition_variable  finished;
		std::size_t              remaining = 0; // guarded by lock
		std::exception_ptr       error;         // guarded by lock

		// Claims and runs nodes until none is left.
		void work();
	};

	class executor_impl final : public executor {
		friend struct level_job;

		ref<thread::task_queue> destruction_; // the core's destruction queue
		ref<log::logger>        logger_;
		options                 options_;
		std::size_t             history_;

		mutable std::mutex                   mutex_;
		ref<prepared_plan>                   current_;
		std::map<node_id, ref<node_runtime>> states_;

		// Serialises set_plan: the last swap wins for the plan and for every node's current instance.
		std::mutex    plan_lock_;
		std::uint64_t plan_seq_ = 0; // of the last prepared plan; guarded by plan_lock_

		// The worker pool. pool_lock_ guards queue_, tasks_, stopping_, workers_ and the recompile counters only.
		std::mutex                           pool_lock_;
		std::condition_variable              pool_wake_;
		std::deque<std::shared_ptr<level_job>> queue_;
		std::deque<knurbs::move_only_function<void()>> tasks_; // other work for the workers (recompile requests)
		std::uint32_t                        recompile_pending_   = 0; // stale plans not yet reported
		bool                                 recompile_scheduled_ = false; // a task in tasks_ (or running) reports them
		bool                                 stopping_ = false;
		std::uint32_t                        worker_count_ = 0;
		std::vector<std::jthread>            workers_;
		std::vector<std::thread::id>         worker_ids_;          // written once, in the constructor
		std::uint32_t                        running_workers_ = 0; // guarded by pool_lock_
		std::condition_variable              workers_gone_;        // running_workers_ reached 0
		bool                                 delete_on_exit_ = false; // the last release ran on a worker (pool_lock_)

		bool on_worker() const noexcept;

		void worker_main(std::uint32_t index);
		// Runs `nodes` (all of one level) on the workers and the calling thread, and returns their outputs.
		std::vector<value_map> run_level(
			const ref<prepared_plan>& p, std::vector<ref<exec_node>> nodes, timestamp t, const std::map<node_id, value_map>& local, const activity_map& act);

		// The tick time before which the next scan for idle nodes is not due.
		std::atomic<timestamp> next_idle_scan_{0};

		// The values of this tick so far, by node.
		using tick_values = std::map<node_id, value_map>;

		// What is dropped under mutex_: released once the lock is gone, since destructors of payloads are plugin code
		// (and a holder is deleted on the destruction queue, inline once that is stopped). Declare it before the lock.
		struct garbage {
			std::vector<value_map>            maps;
			std::vector<value>                values;
			std::vector<ref<instance_holder>> holders;
		};

		// Under plan_lock_. What is to be logged goes to `warnings`, for the caller to log once its locks are gone (a log
		// sink is the application's code).
		ref<prepared_plan> prepare(const ref<plan>& p, std::vector<std::string>& warnings);
		public:
		// Under no executor lock: forgets the state of the nodes that are not in the current plan and that nothing else
		// holds. Called when a prepared plan was released.
		void prune_states();

		private:
		// A plan became stale: recompile_needed is called once for it on a worker, without executor locks.
		void request_recompile();
		// On a worker: calls recompile_needed for every stale plan reported so far.
		void run_recompiles();
		value_map          evaluate(prepared_plan& p, const ref<exec_node>& n, timestamp t, const tick_values& local, const activity_map& act);
		// Takes `n`'s instance through the steps a call from `p` needs first (update() to the settings of `p`, and for a
		// process activate()), outside any executor lock. True when the caller may call process() (`process`) or
		// active_inputs(), and has to call holder->end(process) afterwards; false when the node is skipped.
		static bool enter_instance(const prepared_plan& p, const ref<exec_node>& n, bool process);
		// Walks the inputs back from the root (and from every keep-active node of the schedule) and asks each node on
		// the way which inputs it needs this tick; no executor lock is held.
		activity_map plan_activity(const prepared_plan& p, const root_run& run, node_id root, timestamp t);
		// Calls deactivate() on the nodes of `p` that no root used for longer than the slowest root's period.
		void deactivate_idle(const ref<prepared_plan>& p, timestamp t);
		// Under mutex_: forgets the captures of `state` when they were taken for another instance than `instance`.
		static void reconcile(node_runtime& state, const ref<instance_holder>& instance, garbage& trash);
		// Under mutex_: the inputs of a node that breaks cycles, from what was captured before `t`.
		value_map captured_inputs(exec_node& n, timestamp t, garbage& trash);
		// Under mutex_: stores the result of `n` at `t`, captures what breakers need, and wakes the waiters.
		void finish(exec_node& n, timestamp t, const value_map& outputs, garbage& trash);

		protected:
		void destroy() noexcept override;

		public:
		executor_impl(const ref<core>& c, options opts);

		void                     set_plan(ref<plan> p);
		void                     tick(node_id root, timestamp t);
		value                    result(const endpoint& output, timestamp t) const;
		void                     stop() noexcept;
		std::vector<node_timing> timings() const;
		std::vector<diagnostic>  disabled() const;
	};

} // namespace knurbs::graph::detail
