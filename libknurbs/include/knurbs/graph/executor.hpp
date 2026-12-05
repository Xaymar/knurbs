#pragma once

#include <cstdint>
#include <vector>

#include "knurbs/export.hpp"
#include "knurbs/function.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/plan.hpp"
#include "knurbs/graph/types.hpp"
#include "knurbs/object.hpp"
#include "knurbs/ref.hpp"

namespace knurbs {
	class core;
}

namespace knurbs::graph {

	namespace detail {
		class executor_impl;
	}

	// Runs plans tick by tick. Thread-safe: tick() may be called from several threads at once for different roots.
	//
	// A tick of a root evaluates the root's schedule (plan::schedule) for one timestamp. Results are cached per node
	// for its last `history` timestamps, so a node runs at most once per timestamp, whichever root asks for it; a
	// request for a (node, timestamp) that another thread is evaluating waits for that evaluation.
	//
	// A node that breaks cycles (previous-frame) sees, as its inputs at time t, what its producers output at their
	// latest evaluation before t; on its first tick, and on the first tick after its instance was recreated, it sees
	// no inputs and gives the fallback value.
	//
	// Parallel branches: the nodes of one dependency level of the schedule (plan::independent_groups) run concurrently
	// on the workers and on the thread that called tick(), which takes part instead of only waiting; the next level
	// starts when the level before is done. Nodes that break cycles run first. Several threads may tick different
	// roots at once; they share the workers, and a node another thread is already running is waited for, not run
	// again. A node must not block on another node of the graph. After stop() a tick still works, on the calling
	// thread alone (it does not throw and does not hang).
	//
	// Plugin code is never called with an executor lock held, and every call into a node is guarded: a node that
	// throws is disabled, and its outputs give the fallback value.
	class KNURBS_API executor : public object {
		// Only created by create().
		executor() noexcept = default;
		friend class detail::executor_impl;

		public:
		struct options {
			// Worker threads for parallel branches, named knurbs-graph-<n>. 0 means the number of hardware threads minus
			// one, at least 1 (the ticking thread works too).
			std::uint32_t workers = 0;
			// The number of timestamps a node's results are kept for (at least 1). The window is counted across all
			// roots: a root that is more than `history` timestamps behind the others finds its nodes evicted and runs
			// them again, so roots that share nodes must be ticked in step.
			std::uint32_t history = 4;
			// Called when a node reports a format change (not used yet).
			knurbs::move_only_function<void()> recompile_needed;
		};

		// Throws error::invalid_argument for a null core or store.
		static ref<executor> create(ref<core> c, ref<instance_store> store, options opts);

		// The plan to run; takes effect at the start of the next tick. Instances are taken from the store now.
		void set_plan(ref<plan> p);

		// Runs root's schedule for time `t`, including its deferred section, and returns when it has run. Throws
		// error::invalid_argument when no plan is set or `root` is not a root of the current plan.
		void tick(node_id root, timestamp t);

		// The value of `output` at time `t`: the cached result, or the fallback value when there is none.
		value result(const endpoint& output, timestamp t) const;

		// Joins the workers; ticks that are running finish on their calling threads. Idempotent; also called by the last
		// release. Later ticks run on the calling thread alone.
		void stop() noexcept;

		struct node_timing {
			node_id       node;
			std::uint64_t runs;
			std::int64_t  last_ns;
			// An exponential moving average with weight 1/16.
			std::int64_t average_ns;
			std::int64_t max_ns;
		};

		// The wall time of `process` per node, for the nodes that ran at least once, sorted by node ID.
		std::vector<node_timing> timings() const;
	};

} // namespace knurbs::graph
