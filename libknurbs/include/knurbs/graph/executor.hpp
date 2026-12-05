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
	// latest evaluation before t; on its first tick, on the first tick after its instance was recreated, and on the
	// first tick of a plan in which an input's producer (its instance, settings or upstream) or the format on that wire
	// changed, it sees no value for that input and gives the fallback value. Other edits keep what it captured.
	//
	// Parallel branches: the nodes of one dependency level of the schedule (plan::independent_groups) run concurrently
	// on the workers and on the thread that called tick(), which takes part instead of only waiting; the next level
	// starts when the level before is done. Nodes that break cycles run first. Several threads may tick different
	// roots at once; they share the workers, and a node another thread is already running is waited for, not run
	// again. process() of one instance is never called twice at once: ticks of different roots that reach it take turns,
	// in the order they get there (not necessarily timestamp order). A node must not block on another node of the graph,
	// nor tick() from inside its own process(). After stop() a tick still works, on the calling thread alone (it does
	// not throw and does not hang).
	//
	// Activity: at the start of a tick the executor walks back from the root and asks each node on the way for its
	// active_inputs(); only nodes that are reached run, and an input a node did not ask for is absent from its inputs.
	// A node whose settings have `keep-active` = true also runs on every tick of the roots it is upstream of, with its
	// own producers, but is not passed to inputs that are not active.
	//
	// Lifecycle: calls into one instance are ordered activate, process*, deactivate, activate, ... An instance gets
	// activate() before its first process (and the first one after a deactivate()). It gets deactivate() when no root
	// has used it for longer than the slowest root's period (checked at tick boundaries, on whichever thread ticks), when
	// a plan swap retired it (see set_plan), or when its node threw (see below): a deactivate() waits for the
	// instance's processes in flight, and the last two run on the core's destruction queue. A node that threw in
	// activate() is not activated, and gets no deactivate(). The
	// lifecycle is per instance: an instance that replaced another one of its node activates and runs without waiting
	// for the old one to be deactivated, so two instances of one node may briefly overlap across a swap (the old one
	// finishing the processes of ticks that started before it, the new one starting). A tick never waits for the
	// destruction queue.
	//
	// Settings belong to plans: compiling never touches a running instance. The first call (process or active_inputs)
	// that a plan newer than the one whose settings an instance has makes into it is preceded by update() with that
	// plan's settings, if they differ, as a step of the instance's lifecycle: no other call into the instance is in
	// flight while update() runs, and none starts before it returned. So a tick runs every node with the settings of
	// its plan, with one exception: a tick of an older plan that reaches an instance a newer plan's tick has already
	// update()d runs it with those newer settings (its result is still cached for the older plan only).
	//
	// Plan swaps: set_plan() takes effect at tick boundaries. A tick that has started finishes on the plan it started
	// with; the next tick of any root uses the newest plan. Nodes that stay in the plan keep their instances, and with
	// them their state. Cached results belong to the plan that produced them: a newer plan in which a node, or anything
	// upstream of it, has another instance, other settings or other wiring does not take them (and runs the node again
	// for a timestamp already run); unchanged nodes keep theirs. What the executor keeps about a node that left the
	// plan is forgotten on the destruction queue once no plan that ran it is still in use.
	//
	// Format changes: a node that calls process_context::report_format_change() marks the plan it runs in stale. For
	// each stale plan, options::recompile_needed is called once, on a worker thread, with no executor lock held. The
	// caller recompiles and calls set_plan(); until then the plan keeps running.
	//
	// Plugin code is never called with an executor lock held, and every call into a node is guarded: a node whose
	// update, process, activate or active_inputs throws is disabled (logged once at level::error as
	// "graph: node <id> (<type id>) disabled: <what>", listed by disabled()), and its outputs give the fallback value;
	// its instance, if activated, gets deactivate() once the calls in flight are done. So is one whose deactivate()
	// throws when the node idled; a throw from deactivate() of a retired instance, or of the instance of a node that
	// threw, is only logged at level::warning (the node belongs to another instance, or is disabled already).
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
			// Called once per plan in which a node reported a format change, on a worker thread, never twice at once and
			// with no executor lock held; may be empty. A throw is caught and logged at level::error. Not called after
			// stop() (requests still pending then are dropped, and later ones are logged at level::warning and dropped),
			// since there are no workers to run it on. The executor holds it: reach the executor through a
			// weak<executor> captured here, since a ref would keep the executor alive forever.
			knurbs::move_only_function<void()> recompile_needed;
		};

		// Throws error::invalid_argument for a null core or store, and what starting a worker thread throws
		// (std::system_error), once the workers that did start have been joined.
		static ref<executor> create(ref<core> c, ref<instance_store> store, options opts);

		// The plan to run; takes effect at the start of the next tick of each root. The plan's instances (those its
		// compile took from the store) are run. Calls are serialised: the plan of the last call is the current one.
		//
		// Does not block on running processes. The instances of the previous plan that `p` does not run (their node
		// left, or got a new instance) are retired: one that is activated gets deactivate() on the core's destruction
		// queue once it has no process in flight (the task is queued by set_plan, or by the process that ends last; the
		// queue never waits for a process). Instances are released on the destruction queue, whichever thread lets go
		// of them last (see compile()), so never on a ticking thread. Once the core has shut down (its queue is
		// stopped) the deactivate() runs on the calling thread instead, after set_plan has let go of its locks (or on
		// the thread whose process ended last). That is why set_plan must not be called from inside a node call
		// (process, update, ... of any node): it would call into a node from there. It may be called from
		// recompile_needed. The instances that `p` runs are update()d to its settings lazily, on the first tick that
		// reaches them, not here.
		void set_plan(ref<plan> p);

		// Runs root's schedule for time `t`, including its deferred section, and returns when it has run. Throws
		// error::invalid_argument when no plan is set or `root` is not a root of the current plan.
		void tick(node_id root, timestamp t);

		// The value of `output` at time `t`: the cached result, or the fallback value when there is none. An output of a
		// template or repeat node of the graph is the inner output that replaced it (a repeat node's carried output: the
		// one of its last iteration).
		value result(const endpoint& output, timestamp t) const;

		// Joins the workers; ticks that are running finish on their calling threads. Idempotent; also called by the last
		// release. Later ticks run on the calling thread alone. Called on a worker (from recompile_needed, or from plugin
		// code a worker runs), it does not join that worker, which leaves once it is back from the call; when the last
		// release happens there, that worker deletes the executor then. While another stop() joins the workers, a call
		// returns at once (without waiting for them): so a worker's stop() never waits for the stop() that joins it.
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

		// The nodes that do not run, with the reason: those the plan disabled (plan::disabled(), including a throw from
		// create(), wanted_format() or output_formats() while compiling) and those that threw while running (update,
		// process, activate, active_inputs, deactivate). A node that threw is re-enabled by a plan in which its settings
		// differ from the plan it failed under; its instance then activates again before it runs. A node inside a
		// template or repeat group is reported on the node of the graph it was expanded from, as plan::disabled() does.
		std::vector<diagnostic> disabled() const;
	};

} // namespace knurbs::graph
