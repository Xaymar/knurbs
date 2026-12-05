#include "knurbs/graph/executor.hpp"

#include <algorithm>
#include <format>
#include <iterator>
#include <thread>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "dispatch.hpp"
#include "executor-impl.hpp"
#include "knurbs/error.hpp"
#include "knurbs/thread.hpp"
#include "plan-impl.hpp"

namespace knurbs::graph {

	namespace detail {

		void node_runtime::record_run(std::int64_t ns) noexcept
		{
			std::lock_guard guard(lock);
			++runs;
			last_ns    = ns;
			max_ns     = runs == 1 ? ns : std::max(max_ns, ns);
			average_ns = runs == 1 ? ns : average_ns + (ns - average_ns) / 16;
		}

		bool node_runtime::fail(const char* what, std::uint64_t gen) noexcept
		{
			std::lock_guard guard(lock);
			if (failed || gen != settings_gen) {
				return false;
			}
			failed = true;
			try {
				failure = what ? what : "";
			} catch (...) {
			}
			return true;
		}

		std::uint64_t node_runtime::settle(std::string json)
		{
			std::lock_guard guard(lock);
			if (settings_gen == 0 || json != settings_json) {
				settings_json = std::move(json);
				++settings_gen;
				if (failed) {
					// Re-enabled: it activates again (a failed node got no deactivate()).
					failed = false;
					failure.clear();
					if (life == life_state::active) {
						life = life_state::inactive;
						life_instance = {};
					}
				}
			}
			return settings_gen;
		}

		std::uint64_t node_runtime::result_generation(std::string key)
		{
			std::lock_guard guard(lock);
			if (result_gen == 0 || key != result_key) {
				result_key = std::move(key);
				++result_gen;
			}
			return result_gen;
		}

		void node_runtime::make_current(const ref<node_instance>& instance, std::vector<ref<node_instance>>& dropped)
		{
			std::lock_guard guard(lock);
			if (!instance) {
				result_key.clear(); // the node left: if it comes back, its old results are not served
			}
			if (current.get() != instance.get()) {
				dropped.push_back(std::exchange(current, instance));
			}
		}

		void node_runtime::enter(timestamp t) noexcept
		{
			std::lock_guard guard(lock);
			++users;
			last_active = std::max(last_active, t);
		}

		void node_runtime::leave() noexcept
		{
			std::lock_guard guard(lock);
			--users;
		}

		node_runtime::step node_runtime::begin_process(const ref<node_instance>& instance)
		{
			std::unique_lock guard(lock);
			for (;;) {
				if (!instance || failed) {
					return step::skip;
				}
				switch (life) {
				case life_state::activating:
				case life_state::deactivating:
					life_changed.wait(guard);
					continue;
				case life_state::active:
					if (life_instance.get() == instance.get()) {
						++in_flight;
						return step::run;
					}
					if (current.get() != instance.get()) {
						return step::skip; // `instance` was replaced and its deactivate() is due
					}
					// An instance that `instance` replaced is still activated: the destruction queue deactivates it
					// (after its processes), then `instance` activates.
					life_changed.wait(guard);
					continue;
				case life_state::inactive:
					if (current.get() != instance.get()) {
						return step::skip;
					}
					life          = life_state::activating;
					life_instance = instance;
					return step::activate;
				}
			}
		}

		void node_runtime::end_process() noexcept
		{
			std::lock_guard guard(lock);
			--in_flight;
			life_changed.notify_all();
		}

		void node_runtime::finish_transition(bool ok) noexcept
		{
			std::lock_guard guard(lock);
			if (life == life_state::activating && ok) {
				life = life_state::active;
			} else {
				life          = life_state::inactive;
				life_instance = {};
			}
			life_changed.notify_all();
		}

		bool node_runtime::claim_idle(const ref<node_instance>& instance, timestamp limit)
		{
			std::lock_guard guard(lock);
			if (!instance || life != life_state::active || life_instance.get() != instance.get() || current.get() != instance.get() || in_flight > 0 || users > 0 || last_active >= limit) {
				return false;
			}
			life = life_state::deactivating;
			return true;
		}

		bool node_runtime::claim_retire(const ref<node_instance>& instance)
		{
			std::unique_lock guard(lock);
			for (;;) {
				// Another instance (or none) is activated: `instance` is not, and never will be again (it is not current),
				// so there is nothing to wait for; in particular not for the processes of the instance that replaced it.
				if (!instance || life_instance.get() != instance.get()) {
					return false;
				}
				if (life == life_state::activating || life == life_state::deactivating || (life == life_state::active && in_flight > 0)) {
					life_changed.wait(guard);
					continue;
				}
				if (life != life_state::active) {
					return false;
				}
				life = life_state::deactivating;
				return true;
			}
		}

		bool node_runtime::is_failed() const noexcept
		{
			std::lock_guard guard(lock);
			return failed;
		}

		namespace {

			// Calls deactivate() on an instance that is no longer the node's current one (replaced, or its node left the
			// plan). A throw cannot disable the node here: it belongs to the instance that took its place. No lock held.
			void deactivate_retired(const ref<log::logger>& logger, node_id id, const ref<node_instance>& instance) noexcept
			{
				try {
					instance->deactivate();
				} catch (const std::exception& e) {
					if (logger) {
						try {
							logger->write(log::level::warning, "graph: node " + id.to_string() + ": deactivate() of a replaced instance threw: " + e.what());
						} catch (...) {
						}
					}
				} catch (...) {
				}
			}

			std::vector<cache_entry>::iterator find_entry(std::vector<cache_entry>& cache, timestamp t, std::uint64_t gen)
			{
				return std::ranges::find_if(cache, [&](const cache_entry& e) { return e.time == t && e.gen == gen; });
			}

		} // namespace

		executor_impl::garbage::~garbage()
		{
			if (instances.empty() || !queue) {
				return;
			}
			try {
				queue->post([list = std::move(instances)]() mutable { list.clear(); });
			} catch (...) {
				// The queue is stopped (or out of memory): released here.
			}
		}

		executor_impl::executor_impl(ref<core> c, ref<instance_store> store, options opts)
			: core_(c), destruction_(c->destruction_queue()), logger_(c->logger()), store_(std::move(store)), history_(std::max<std::uint32_t>(opts.history, 1))
		{
			options_ = std::move(opts);

			// 0 workers means one fewer than the hardware threads (the ticking thread is the other), at least 1.
			std::uint32_t count = options_.workers;
			if (count == 0) {
				auto hw = std::thread::hardware_concurrency();
				count   = hw > 1 ? hw - 1 : 1;
			}
			worker_count_ = count;
			workers_.reserve(count);
			worker_ids_.reserve(count);
			// The workers take pool_lock_ before they look at anything else.
			std::lock_guard guard(pool_lock_);
			for (std::uint32_t i = 0; i < count; ++i) {
				workers_.emplace_back([this, i] { worker_main(i); });
				worker_ids_.push_back(workers_.back().get_id());
				++running_workers_;
			}
		}

		bool executor_impl::on_worker() const noexcept
		{
			return std::ranges::contains(worker_ids_, std::this_thread::get_id());
		}

		void executor_impl::destroy() noexcept
		{
			stop();
			std::unique_lock guard(pool_lock_);
			if (on_worker()) {
				// The last reference went away on a worker (in a callback or a destructor it ran): that worker cannot
				// be joined from here. It deletes the executor once it is back in its loop and leaves it.
				delete_on_exit_ = true;
				return;
			}
			// A worker that stop() could not join (it was called on that worker) may still be on its way out.
			workers_gone_.wait(guard, [&] { return running_workers_ == 0; });
			guard.unlock();
			delete this;
		}

		ref<prepared_plan> executor_impl::prepare(const ref<plan>& p)
		{
			auto&           impl = static_cast<const plan_impl&>(*p);
			const snapshot& snap = *impl.snap;

			std::map<pin_id, pin_id> producer_pin; // input pin -> the output pin wired to it
			for (auto& w : snap.wires()) {
				producer_pin.emplace(w.to, w.from);
			}
			std::set<node_id> enabled(impl.order.begin(), impl.order.end());

			std::map<node_id, ref<node_runtime>> states;
			{
				std::lock_guard lock(mutex_);
				for (auto& id : impl.order) {
					auto& s = states_[id];
					if (!s) {
						s = make<node_runtime>(id);
					}
					states.emplace(id, s);
				}
			}

			// Deleted on the destruction queue (inline once the core has shut down and the queue is stopped).
			auto result    = make<prepared_plan>(destruction_);
			result->source = p;
			for (auto& rec : snap.nodes()) {
				if (!enabled.contains(rec.id)) {
					continue;
				}
				auto n           = make<exec_node>();
				n->id            = rec.id;
				n->type_id       = rec.type_id;
				n->record        = &rec;
				if (auto i = impl.instances.find(rec.id); i != impl.instances.end()) {
					n->instance = i->second;
				}
				n->state         = states.at(rec.id);
				n->breaks_cycles = impl.breakers.contains(rec.id);
				if (rec.settings && rec.settings->has("keep-active")) {
					try {
						n->keep_active = rec.settings->get_bool("keep-active");
					} catch (const std::exception&) {
						// Not a bool: the node is not kept active.
						if (logger_) {
							logger_->write(log::level::warning, "graph: node " + rec.id.to_string() + " (" + rec.type_id + "): setting keep-active is not a bool, ignored");
						}
					}
				}
				n->logger        = logger_;
				n->settings_gen  = n->state->settle(rec.settings ? rec.settings->to_json() : std::string());
				for (auto& pin : rec.pins) {
					if (pin.output) {
						continue;
					}
					auto from = producer_pin.find(pin.id);
					if (from == producer_pin.end()) {
						continue;
					}
					if (auto e = snap.endpoint_of(from->second)) {
						n->inputs.push_back({pin.key, e->node, e->port});
					}
				}
				result->nodes.emplace(rec.id, std::move(n));
			}

			// Result generations, producers first: a node's results depend on its instance, its settings and its inputs'
			// producers with their generations. A node that breaks cycles takes captured values, not this tick's, so its
			// own key ends the walk (and so every cycle).
			{
				std::map<node_id, std::uint64_t> gens;
				std::set<node_id>                visiting;
				auto                             gen_of = [&](this auto& self, exec_node& n) -> std::uint64_t {
					if (auto g = gens.find(n.id); g != gens.end()) {
						return g->second;
					}
					if (!visiting.insert(n.id).second) {
						return 0; // not reached: cycles pass through nodes that break them
					}
					std::string key = std::format("{}/{}", static_cast<const void*>(n.instance.get()), n.settings_gen);
					if (!n.breaks_cycles) {
						for (auto& in : n.inputs) {
							auto producer = result->nodes.find(in.node);
							auto g        = producer != result->nodes.end() ? self(*producer->second) : 0;
							key += std::format("|{}={}.{}@{}", in.key, in.node.to_string(), in.port, g);
						}
					}
					auto g = n.state->result_generation(std::move(key));
					gens.emplace(n.id, g);
					return g;
				};
				for (auto& [id, n] : result->nodes) {
					n->result_gen = gen_of(*n);
				}
			}

			// The values of the producers of breakers are captured after every evaluation.
			for (auto& [id, n] : result->nodes) {
				if (!n->breaks_cycles) {
					continue;
				}
				for (auto& in : n->inputs) {
					auto producer = result->nodes.find(in.node);
					if (producer != result->nodes.end()) {
						producer->second->captures.push_back({in.port, n->state, n->instance, in.key});
					}
				}
			}

			for (auto& [root, sched] : impl.schedules) {
				root_run run;
				run.deferred = sched.deferred;
				for (auto& info : impl.root_list) {
					if (info.node == root) {
						run.clock = info.r;
					}
				}
				if (run.clock.num > 0 && run.clock.den > 0) {
					result->idle_limit = std::max(result->idle_limit, tick_time(run.clock, 1) + 1);
				}
				for (auto& id : sched.nodes) {
					auto& n = result->nodes.at(id);
					run.nodes.push_back(n);
					if (n->breaks_cycles) {
						run.breakers.push_back(n);
					}
				}
				for (auto& group : impl.independent_groups(root)) {
					std::vector<ref<exec_node>> level;
					for (auto& id : group) {
						auto& n = result->nodes.at(id);
						if (!n->breaks_cycles) {
							level.push_back(n);
						}
					}
					if (!level.empty()) {
						run.levels.push_back(std::move(level));
					}
				}
				result->roots.emplace(root, std::move(run));
			}
			return result;
		}

		void executor_impl::set_plan(ref<plan> p)
		{
			if (!p) {
				throw error::invalid_argument("executor: null plan");
			}
			// One swap at a time, so that the plan swapped in last is also the one whose instances are current. No
			// plugin code runs under these locks: retiring (which runs deactivate() here once the destruction queue is
			// stopped) comes after them.
			ref<prepared_plan>              fresh;
			ref<prepared_plan>              old;
			std::vector<ref<node_instance>> dropped; // released after the locks; the plans still hold them
			{
				std::lock_guard serial(plan_lock_);
				fresh = prepare(p);
				std::lock_guard lock(mutex_);
				old = std::exchange(current_, fresh);
				for (auto& [id, n] : fresh->nodes) {
					n->state->make_current(n->instance, dropped);
				}
				if (old) {
					for (auto& [id, n] : old->nodes) {
						if (!fresh->nodes.contains(id)) {
							n->state->make_current({}, dropped);
						}
					}
				}
			}
			dropped.clear();
			if (old) {
				retire(std::move(old), *fresh);
			}
		}

		void executor_impl::retire(ref<prepared_plan> old, const prepared_plan& fresh)
		{
			struct retiree {
				node_id            id;
				ref<node_runtime>  state;
				ref<node_instance> instance;
			};
			// Runs on the destruction queue. Ticks that started on `old` may still run its instances: deactivate()
			// waits for their processes, and the instances go with `old`, which is deleted on the queue too.
			struct job {
				ref<log::logger>        logger;
				ref<thread::task_queue> queue;
				weak<executor>          owner;
				ref<prepared_plan>      plan;
				std::vector<retiree>    list;

				void run() noexcept
				{
					for (auto& r : list) {
						if (r.state->claim_retire(r.instance)) {
							deactivate_retired(logger, r.id, r.instance);
							r.state->finish_transition(true);
						}
					}
					list.clear();
					// When this was the last reference, the plan's delete is queued now. The states of nodes that left
					// are forgotten after it, once nothing holds them.
					plan = {};
					auto prune = [owner = std::move(owner)] {
						if (auto e = owner.lock()) {
							static_cast<executor_impl&>(*e).prune_states();
						}
					};
					try {
						queue->post(prune);
					} catch (...) {
						prune();
					}
				}
			};
			auto work    = std::make_shared<job>();
			work->logger = logger_;
			work->queue  = destruction_;
			work->owner  = weak<executor>(ref<executor>::retain(this));
			for (auto& [id, node] : old->nodes) {
				auto now = fresh.nodes.find(id);
				if (!node->instance || (now != fresh.nodes.end() && now->second->instance.get() == node->instance.get())) {
					continue;
				}
				work->list.push_back({id, node->state, node->instance});
			}
			if (work->list.empty()) {
				return; // `old` is deleted on the destruction queue once its last tick lets go of it
			}
			work->plan = std::move(old);

			try {
				destruction_->post([work] { work->run(); });
				return;
			} catch (...) {
				// The queue is stopped (the core has shut down): run it here instead.
			}
			work->run();
		}

		void executor_impl::prune_states()
		{
			std::vector<ref<node_runtime>> dropped; // released after the lock: they may hold instances and payloads
			{
				std::lock_guard lock(mutex_);
				for (auto it = states_.begin(); it != states_.end();) {
					const bool in_plan = current_ && current_->nodes.contains(it->first);
					if (!in_plan && it->second->use_count() == 1) {
						dropped.push_back(std::move(it->second));
						it = states_.erase(it);
					} else {
						++it;
					}
				}
			}
		}

		void executor_impl::tick(node_id root, timestamp t)
		{
			ref<prepared_plan> p;
			{
				std::lock_guard lock(mutex_);
				p = current_;
			}
			if (!p) {
				throw error::invalid_argument("executor: no plan");
			}
			auto it = p->roots.find(root);
			if (it == p->roots.end()) {
				throw error::invalid_argument("executor: " + root.to_string() + " is not a clock root of the plan");
			}

			// Which nodes take part this tick, and what inputs they are given. No executor lock is held.
			activity_map act = plan_activity(*p, it->second, root, t);
			// The nodes of this tick are in use until it ends: nobody deactivates them meanwhile.
			struct usage {
				std::vector<ref<node_runtime>> held;
				~usage()
				{
					for (auto& s : held) {
						s->leave();
					}
				}
			} using_nodes;
			for (auto& [id, a] : act) {
				auto& state = p->nodes.at(id)->state;
				state->enter(t);
				using_nodes.held.push_back(state);
			}
			deactivate_idle(p, t);

			// Nodes that break cycles output what their inputs were before this tick, so they need nothing of this tick
			// and run first; their consumers may come in an earlier level. Then the levels in order, each one's nodes
			// concurrently, the deferred section's levels after the root's. Only the nodes that take part run.
			tick_values local;
			auto        run = [&](const std::vector<ref<exec_node>>& group) {
				std::vector<ref<exec_node>> nodes;
				for (auto& n : group) {
					if (act.contains(n->id)) {
						nodes.push_back(n);
					}
				}
				if (nodes.empty()) {
					return;
				}
				auto outputs = run_level(p, nodes, t, local, act);
				for (std::size_t i = 0; i < nodes.size(); ++i) {
					local.insert_or_assign(nodes[i]->id, std::move(outputs[i]));
				}
			};
			run(it->second.breakers);
			for (auto& level : it->second.levels) {
				run(level);
			}
		}

		activity_map executor_impl::plan_activity(const prepared_plan& p, const root_run& run, node_id root, timestamp t)
		{
			activity_map     act;
			const tick_info  info{t, run.clock};
			std::vector<node_id> stack;
			auto visit = [&](node_id start) {
				stack.push_back(start);
				while (!stack.empty()) {
					node_id id = stack.back();
					stack.pop_back();
					auto n = p.nodes.find(id);
					if (n == p.nodes.end() || act.contains(id)) {
						continue;
					}
					node_activity a;
					auto          wanted = dispatch(n->second, [&](node_instance& i) { return i.active_inputs(info); });
					if (wanted && !wanted->empty()) {
						a.all    = false;
						a.inputs = std::move(*wanted);
					}
					for (auto& in : n->second->inputs) {
						if (a.all || std::ranges::find(a.inputs, in.key) != a.inputs.end()) {
							stack.push_back(in.node);
						}
					}
					act.emplace(id, std::move(a));
				}
			};
			visit(root);
			// A keep-active node runs on every tick of the roots it is upstream of; so do its own producers.
			for (auto& n : run.nodes) {
				if (n->keep_active) {
					visit(n->id);
				}
			}
			return act;
		}

		void executor_impl::deactivate_idle(const ref<prepared_plan>& p, timestamp t)
		{
			// Scanning every node on every tick is not needed: once per quarter of the idle limit is.
			timestamp due = next_idle_scan_.load();
			if (t < due || !next_idle_scan_.compare_exchange_strong(due, t + std::max<timestamp>(p->idle_limit / 4, 1))) {
				return;
			}
			for (auto& [id, n] : p->nodes) {
				if (n->state->claim_idle(n->instance, t - p->idle_limit)) {
					dispatch(n, [](node_instance& i) { i.deactivate(); });
					n->state->finish_transition(true);
				}
			}
		}

		void level_job::work()
		{
			for (;;) {
				std::size_t i = next.fetch_add(1);
				if (i >= nodes.size()) {
					return;
				}
				std::exception_ptr failure;
				try {
					results[i] = owner->evaluate(*keep, nodes[i], t, *local, *act);
				} catch (...) {
					failure = std::current_exception();
				}
				std::lock_guard guard(lock);
				if (failure && !error) {
					error = failure;
				}
				if (--remaining == 0) {
					finished.notify_all();
				}
			}
		}

		std::vector<value_map> executor_impl::run_level(
			const ref<prepared_plan>& p, std::vector<ref<exec_node>> nodes, timestamp t, const tick_values& local, const activity_map& act)
		{
			if (nodes.size() == 1) {
				std::vector<value_map> one;
				one.push_back(evaluate(*p, nodes.front(), t, local, act));
				return one;
			}

			const std::size_t count = nodes.size();
			auto job       = std::make_shared<level_job>();
			job->nodes     = std::move(nodes);
			job->keep      = p;
			job->owner     = this;
			job->t         = t;
			job->local     = &local;
			job->act       = &act;
			job->results.resize(count);
			job->remaining = count;

			// Ask for as many helpers as there is work for besides this thread, one wake-up each. After stop() nobody is
			// asked: the calling thread does it all.
			{
				std::lock_guard guard(pool_lock_);
				if (!stopping_) {
					std::size_t helpers = std::min<std::size_t>(count - 1, worker_count_);
					for (std::size_t i = 0; i < helpers; ++i) {
						queue_.push_back(job);
						pool_wake_.notify_one();
					}
				}
			}

			job->work();
			std::unique_lock guard(job->lock);
			job->finished.wait(guard, [&] { return job->remaining == 0; });
			if (job->error) {
				std::rethrow_exception(job->error);
			}
			return std::move(job->results);
		}

		void executor_impl::worker_main(std::uint32_t index)
		{
			{
				// Wait for the constructor to finish (it holds pool_lock_).
				std::lock_guard guard(pool_lock_);
			}
			thread::set_current_name("knurbs-graph-" + std::to_string(index));
			for (;;) {
				std::shared_ptr<level_job>         job;
				knurbs::move_only_function<void()> task;
				{
					std::unique_lock guard(pool_lock_);
					pool_wake_.wait(guard, [&] { return stopping_ || !queue_.empty() || !tasks_.empty(); });
					if (stopping_) {
						break;
					}
					// Ticks wait for level jobs; other tasks come after them.
					if (!queue_.empty()) {
						job = std::move(queue_.front());
						queue_.pop_front();
					} else {
						task = std::move(tasks_.front());
						tasks_.pop_front();
					}
				}
				if (job) {
					// A job may be complete already (the others were quicker): work() then finds nothing to claim and
					// does not touch the tick's data.
					job->work();
				} else {
					task();
				}
			}
			bool last = false;
			{
				std::lock_guard guard(pool_lock_);
				--running_workers_;
				last = delete_on_exit_;
				workers_gone_.notify_all();
			}
			if (last) {
				// The last release ran on this worker; stop() detached it, and nobody else touches the executor now.
				delete this;
			}
		}

		void executor_impl::request_recompile()
		{
			if (!options_.recompile_needed) {
				return;
			}
			bool skipped = false;
			try {
				std::lock_guard guard(pool_lock_);
				if (stopping_) {
					skipped = true;
				} else {
					++recompile_pending_;
					if (!recompile_scheduled_) {
						tasks_.emplace_back([this] { run_recompiles(); });
						recompile_scheduled_ = true;
						pool_wake_.notify_one();
					}
				}
			} catch (...) {
				skipped = true; // out of memory
			}
			if (skipped && logger_) {
				try {
					logger_->write(log::level::warning, "graph: a node reported a format change, but the executor is stopped: recompile_needed is not called");
				} catch (...) {
				}
			}
		}

		void executor_impl::run_recompiles()
		{
			// One task reports every stale plan, one call each, so that recompile_needed never runs twice at once.
			for (;;) {
				std::uint32_t count = 0;
				{
					std::lock_guard guard(pool_lock_);
					count              = std::exchange(recompile_pending_, 0);
					if (count == 0 || stopping_) {
						recompile_scheduled_ = false;
						return;
					}
				}
				for (; count > 0; --count) {
					try {
						options_.recompile_needed();
					} catch (const std::exception& e) {
						if (logger_) {
							try {
								logger_->write(log::level::error, std::string("graph: recompile_needed threw: ") + e.what());
							} catch (...) {
							}
						}
					} catch (...) {
						if (logger_) {
							try {
								logger_->write(log::level::error, "graph: recompile_needed threw an unknown exception");
							} catch (...) {
							}
						}
					}
				}
			}
		}

		value_map executor_impl::evaluate(prepared_plan& p, const ref<exec_node>& n, timestamp t, const tick_values& local, const activity_map& act)
		{
			value_map inputs;
			{
				garbage          trash(destruction_.get());
				std::unique_lock lock(mutex_);
				auto&            cache = n->state->cache;
				auto             it    = find_entry(cache, t, n->result_gen);
				while (it != cache.end() && it->state == entry_state::running) {
					n->state->done.wait(lock);
					it = find_entry(cache, t, n->result_gen);
				}
				if (it != cache.end() && it->state == entry_state::done) {
					return it->outputs;
				}
				if (it == cache.end()) {
					it = cache.insert(cache.end(), cache_entry{t, n->result_gen, entry_state::pending, {}});
				}
				it->state = entry_state::running;
				if (n->breaks_cycles) {
					inputs = captured_inputs(*n, t, trash);
				}
			}

			value_map outputs;
			try {
				if (!n->breaks_cycles) {
					auto           mine = act.find(n->id);
					const bool     all  = mine == act.end() || mine->second.all;
					for (auto& in : n->inputs) {
						// An input the node did not ask for is absent from its inputs.
						if (!all && std::ranges::find(mine->second.inputs, in.key) == mine->second.inputs.end()) {
							continue;
						}
						value v;
						if (auto p = local.find(in.node); p != local.end()) {
							if (auto o = p->second.find(in.port); o != p->second.end()) {
								v = o->second;
							}
						}
						inputs.insert_or_assign(in.key, std::move(v));
					}
				}
				auto slots = [record = n->record](std::string_view group, std::uint32_t slot) -> const data* {
					std::uint32_t i = 0;
					for (auto& s : record->slots) {
						if (s.group == group && i++ == slot) {
							return s.settings.get();
						}
					}
					return nullptr;
				};
				// activate() comes before the first process, and before the first one after a deactivate(); other
				// threads wait for a transition in flight, and deactivate() waits for the processes.
				bool format_changed = false;
				for (;;) {
					auto step = n->state->begin_process(n->instance);
					if (step == node_runtime::step::skip) {
						break;
					}
					if (step == node_runtime::step::activate) {
						bool ok = dispatch(n, [](node_instance& i) { i.activate(); });
						n->state->finish_transition(ok);
						continue;
					}
					struct running {
						node_runtime& state;
						~running()
						{
							state.end_process();
						}
					} in_flight{*n->state};
					auto r = dispatch(
						n,
						[&](node_instance& instance) {
							process_context ctx(t, inputs, slots);
							auto            result = instance.process(ctx);
							format_changed         = ctx.format_change_reported();
							return result;
						},
						true);
					if (r) {
						outputs = std::move(*r);
					}
					break;
				}
				// The plan stays in use until the caller has recompiled and set a new one; it asks once.
				if (format_changed && !p.stale.exchange(true)) {
					request_recompile();
				}
			} catch (...) {
				// Never leave the entry running: waiters would wait forever.
				garbage         trash(destruction_.get());
				std::lock_guard lock(mutex_);
				finish(*n, t, {}, trash);
				throw;
			}
			{
				garbage         trash(destruction_.get());
				std::lock_guard lock(mutex_);
				finish(*n, t, outputs, trash);
			}
			return outputs;
		}

		void executor_impl::reconcile(node_runtime& state, const ref<node_instance>& instance, garbage& trash)
		{
			if (state.captured_for.get() == instance.get()) {
				return;
			}
			for (auto& [key, list] : state.captures) {
				for (auto& c : list) {
					trash.values.push_back(std::move(c.v));
				}
			}
			state.captures.clear();
			trash.instances.push_back(std::move(state.captured_for));
			state.captured_for = instance;
		}

		value_map executor_impl::captured_inputs(exec_node& n, timestamp t, garbage& trash)
		{
			reconcile(*n.state, n.instance, trash);
			value_map result;
			for (auto& [key, list] : n.state->captures) {
				// The latest capture before `t`; the list is sorted by time.
				auto it = std::ranges::lower_bound(list, t, {}, &capture::time);
				if (it != list.begin()) {
					result.insert_or_assign(key, std::prev(it)->v);
				}
			}
			return result;
		}

		void executor_impl::finish(exec_node& n, timestamp t, const value_map& outputs, garbage& trash)
		{
			auto& cache = n.state->cache;
			auto  it    = find_entry(cache, t, n.result_gen);
			if (it == cache.end()) {
				it = cache.insert(cache.end(), cache_entry{t, n.result_gen, entry_state::pending, {}});
			}
			it->state   = entry_state::done;
			it->outputs = outputs;

			// Keep the results of the latest `history_` timestamps.
			for (;;) {
				auto done = std::ranges::count(cache, entry_state::done, &cache_entry::state);
				if (static_cast<std::size_t>(done) <= history_) {
					break;
				}
				auto oldest = cache.end();
				for (auto e = cache.begin(); e != cache.end(); ++e) {
					if (e->state == entry_state::done && (oldest == cache.end() || e->time < oldest->time)) {
						oldest = e;
					}
				}
				trash.maps.push_back(std::move(oldest->outputs));
				cache.erase(oldest);
			}

			for (auto& c : n.captures) {
				auto& breaker = *c.breaker;
				reconcile(breaker, c.breaker_instance, trash);
				value v;
				if (auto o = outputs.find(c.port); o != outputs.end()) {
					v = o->second;
				}
				auto& list = breaker.captures[c.input];
				auto  at   = std::ranges::lower_bound(list, t, {}, &capture::time);
				if (at != list.end() && at->time == t) {
					trash.values.push_back(std::exchange(at->v, std::move(v)));
				} else {
					list.insert(at, capture{t, std::move(v)});
				}
				while (list.size() > history_) {
					trash.values.push_back(std::move(list.front().v));
					list.erase(list.begin());
				}
			}

			n.state->done.notify_all();
		}

		value executor_impl::result(const endpoint& output, timestamp t) const
		{
			// The result for the current plan's generation of the node.
			std::lock_guard lock(mutex_);
			if (!current_) {
				return {};
			}
			auto n = current_->nodes.find(output.node);
			if (n == current_->nodes.end()) {
				return {};
			}
			auto& cache = n->second->state->cache;
			auto  it    = find_entry(cache, t, n->second->result_gen);
			if (it == cache.end() || it->state != entry_state::done) {
				return {};
			}
			auto o = it->outputs.find(output.port);
			return o != it->outputs.end() ? o->second : value{};
		}

		void executor_impl::stop() noexcept
		{
			std::lock_guard serial(stop_lock_);
			{
				std::lock_guard guard(pool_lock_);
				stopping_ = true;
				queue_.clear();
				// Format changes not reported yet are dropped: nobody runs recompile_needed after stop().
				tasks_.clear();
				recompile_pending_   = 0;
				recompile_scheduled_ = false;
			}
			pool_wake_.notify_all();
			// Ticks that are running finish on their own threads; the workers are joined here, except the one this is
			// called on (from a callback or a destructor it runs): it leaves its loop once it is back there.
			const auto self = std::this_thread::get_id();
			for (auto& w : workers_) {
				if (w.get_id() == self) {
					w.detach();
				} else if (w.joinable()) {
					w.join();
				}
			}
			workers_.clear();
		}

		std::vector<executor::node_timing> executor_impl::timings() const
		{
			std::vector<ref<node_runtime>> states;
			{
				std::lock_guard lock(mutex_);
				for (auto& [id, s] : states_) {
					states.push_back(s);
				}
			}
			std::vector<node_timing> result;
			for (auto& s : states) {
				std::lock_guard guard(s->lock);
				if (s->runs > 0) {
					result.push_back({s->id, s->runs, s->last_ns, s->average_ns, s->max_ns});
				}
			}
			return result;
		}

		std::vector<diagnostic> executor_impl::disabled() const
		{
			ref<prepared_plan> p;
			{
				std::lock_guard lock(mutex_);
				p = current_;
			}
			std::vector<diagnostic> result;
			if (!p) {
				return result;
			}
			// What the plan disabled (a throw while it was compiled included), then the nodes that threw while running.
			result = p->source->disabled();
			for (auto& [id, n] : p->nodes) {
				std::lock_guard guard(n->state->lock);
				if (n->state->failed) {
					result.push_back({id, n->state->failure});
				}
			}
			return result;
		}

	} // namespace detail

	ref<executor> executor::create(ref<core> c, ref<instance_store> store, options opts)
	{
		if (!c) {
			throw error::invalid_argument("executor: null core");
		}
		if (!store) {
			throw error::invalid_argument("executor: null instance store");
		}
		return make<detail::executor_impl>(std::move(c), std::move(store), std::move(opts));
	}

	void executor::set_plan(ref<plan> p)
	{
		static_cast<detail::executor_impl*>(this)->set_plan(std::move(p));
	}

	void executor::tick(node_id root, timestamp t)
	{
		static_cast<detail::executor_impl*>(this)->tick(root, t);
	}

	value executor::result(const endpoint& output, timestamp t) const
	{
		return static_cast<const detail::executor_impl*>(this)->result(output, t);
	}

	void executor::stop() noexcept
	{
		static_cast<detail::executor_impl*>(this)->stop();
	}

	std::vector<executor::node_timing> executor::timings() const
	{
		return static_cast<const detail::executor_impl*>(this)->timings();
	}

	std::vector<diagnostic> executor::disabled() const
	{
		return static_cast<const detail::executor_impl*>(this)->disabled();
	}

} // namespace knurbs::graph
