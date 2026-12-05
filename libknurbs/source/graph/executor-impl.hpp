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
#include "knurbs/graph/executor.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/node.hpp"
#include "knurbs/ref.hpp"

namespace knurbs::graph::detail {

	// The state of a cached result: claimed by nobody yet, being evaluated by one thread (others wait), or there.
	enum class entry_state : std::uint8_t {
		pending,
		running,
		done,
	};

	struct cache_entry {
		timestamp   time  = 0;
		entry_state state = entry_state::pending;
		value_map   outputs;
	};

	// A value an input of a cycle-breaking node had at one time.
	struct capture {
		timestamp time;
		value     v;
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
		ref<node_instance>                                       captured_for;

		// Guarded by `lock` (never held while plugin code runs).
		mutable std::mutex lock;
		std::uint64_t      runs       = 0;
		std::int64_t       last_ns    = 0;
		std::int64_t       average_ns = 0;
		std::int64_t       max_ns     = 0;
		bool               failed     = false;
		std::string        failure;

		void record_run(std::int64_t ns) noexcept;
		// Records that the node threw. Only the first failure is kept. Task 10 adds logging and executor::disabled().
		void fail(const char* what) noexcept;
		bool is_failed() const noexcept;
	};

	// Where an input's value comes from.
	struct input_source {
		std::string key;
		node_id     node;
		std::string port;
	};

	// An output that feeds an input of a node that breaks cycles: its values are captured for that node.
	struct capture_target {
		std::string        port;
		ref<node_runtime>  breaker;
		ref<node_instance> breaker_instance;
		std::string        input;
	};

	// One node of a prepared plan: its instance, wiring and persistent state. What dispatch() holds for a call.
	class exec_node final : public object {
		public:
		node_id                     id;
		std::string                 type_id;
		const node_record*          record = nullptr; // in the plan's snapshot, which the prepared plan holds
		ref<node_instance>          instance;
		ref<node_runtime>           state;
		bool                        breaks_cycles = false;
		std::vector<input_source>   inputs;
		std::vector<capture_target> captures;
	};

	struct root_run {
		std::vector<ref<exec_node>> nodes; // the schedule
		std::size_t                 deferred = 0;
		// The nodes that break cycles: they need nothing of the tick, so they run first, all at once.
		std::vector<ref<exec_node>> breakers;
		// The rest of the schedule by dependency level (plan::independent_groups): a level's nodes run concurrently.
		std::vector<std::vector<ref<exec_node>>> levels;
	};

	// A plan with everything a tick needs resolved up front.
	class prepared_plan final : public object {
		public:
		ref<plan>                         source;
		std::map<node_id, ref<exec_node>> nodes;
		std::map<node_id, root_run>       roots;
	};

	class executor_impl;

	// One group of nodes that run concurrently: the ticking thread and the workers claim nodes one by one.
	struct level_job {
		const std::vector<ref<exec_node>>* nodes; // in the prepared plan, which `keep` holds
		ref<prepared_plan>                 keep;
		executor_impl*                     owner;
		timestamp                          t;
		const std::map<node_id, value_map>* local; // only valid until the job is complete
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

		weak<core>          core_;
		ref<instance_store> store_;
		options             options_;
		std::size_t         history_;

		mutable std::mutex                   mutex_;
		ref<prepared_plan>                   current_;
		std::map<node_id, ref<node_runtime>> states_;

		// The worker pool. pool_lock_ guards queue_ and stopping_ only.
		std::mutex                           pool_lock_;
		std::condition_variable              pool_wake_;
		std::deque<std::shared_ptr<level_job>> queue_;
		bool                                 stopping_ = false;
		std::mutex                           stop_lock_; // serialises joining
		std::uint32_t                        worker_count_ = 0;
		std::vector<std::jthread>            workers_;

		void worker_main(std::uint32_t index);
		// Runs `nodes` (all of one level) on the workers and the calling thread, and returns their outputs.
		std::vector<value_map> run_level(const ref<prepared_plan>& p, const std::vector<ref<exec_node>>& nodes, timestamp t, const std::map<node_id, value_map>& local);

		// The values of this tick so far, by node.
		using tick_values = std::map<node_id, value_map>;

		// What is dropped under mutex_: released once the lock is gone, since destructors of instances and payloads are
		// plugin code. Declare it before the lock.
		struct garbage {
			std::vector<value_map>          maps;
			std::vector<value>              values;
			std::vector<ref<node_instance>> instances;
		};

		ref<prepared_plan> prepare(const ref<plan>& p);
		value_map          evaluate(const ref<exec_node>& n, timestamp t, const tick_values& local);
		// Under mutex_: forgets the captures of `state` when they were taken for another instance than `instance`.
		static void reconcile(node_runtime& state, const ref<node_instance>& instance, garbage& trash);
		// Under mutex_: the inputs of a node that breaks cycles, from what was captured before `t`.
		value_map captured_inputs(exec_node& n, timestamp t, garbage& trash);
		// Under mutex_: stores the result of `n` at `t`, captures what breakers need, and wakes the waiters.
		void finish(exec_node& n, timestamp t, const value_map& outputs, garbage& trash);

		protected:
		void destroy() noexcept override;

		public:
		executor_impl(ref<core> c, ref<instance_store> store, options opts);

		void                     set_plan(ref<plan> p);
		void                     tick(node_id root, timestamp t);
		value                    result(const endpoint& output, timestamp t) const;
		void                     stop() noexcept;
		std::vector<node_timing> timings() const;
	};

} // namespace knurbs::graph::detail
