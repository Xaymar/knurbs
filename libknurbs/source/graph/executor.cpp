#include "knurbs/graph/executor.hpp"

#include <algorithm>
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

		std::uint64_t node_runtime::settle(std::string json, const ref<node_instance>& instance)
		{
			std::lock_guard guard(lock);
			current = instance;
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

		void node_runtime::leave_plan()
		{
			std::lock_guard guard(lock);
			current = {};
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

		node_runtime::step node_runtime::begin_process(const ref<node_instance>& instance, ref<node_instance>& old)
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
					// Another instance is activated: it goes first, after its processes.
					if (in_flight > 0) {
						life_changed.wait(guard);
						continue;
					}
					old  = life_instance;
					life = life_state::deactivating;
					return step::deactivate;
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
			if (!instance || life != life_state::active || life_instance.get() != instance.get() || in_flight > 0 || users > 0 || last_active >= limit) {
				return false;
			}
			life = life_state::deactivating;
			return true;
		}

		bool node_runtime::claim_retire(const ref<node_instance>& instance)
		{
			std::unique_lock guard(lock);
			for (;;) {
				if (life == life_state::activating || life == life_state::deactivating || (life == life_state::active && in_flight > 0)) {
					life_changed.wait(guard);
					continue;
				}
				if (life != life_state::active || life_instance.get() != instance.get()) {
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

			std::vector<cache_entry>::iterator find_entry(std::vector<cache_entry>& cache, timestamp t)
			{
				return std::ranges::find(cache, t, &cache_entry::time);
			}

		} // namespace

		executor_impl::executor_impl(ref<core> c, ref<instance_store> store, options opts)
			: core_(c), logger_(c->logger()), store_(std::move(store)), history_(std::max<std::uint32_t>(opts.history, 1))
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
			for (std::uint32_t i = 0; i < count; ++i) {
				workers_.emplace_back([this, i] { worker_main(i); });
			}
		}

		void executor_impl::destroy() noexcept
		{
			stop();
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

			auto result    = make<prepared_plan>();
			result->source = p;
			for (auto& rec : snap.nodes()) {
				if (!enabled.contains(rec.id)) {
					continue;
				}
				auto n           = make<exec_node>();
				n->id            = rec.id;
				n->type_id       = rec.type_id;
				n->record        = &rec;
				n->instance      = store_->find(rec.id);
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
				n->settings_gen  = n->state->settle(rec.settings ? rec.settings->to_json() : std::string(), n->instance);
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
			ref<prepared_plan> fresh = prepare(p);
			ref<prepared_plan> old   = fresh;
			{
				std::lock_guard lock(mutex_);
				current_.swap(old);
			}
			// `old` is the previous plan now. Its instances that `fresh` does not run any more (replaced, or the node
			// left) get deactivate() before they are released, once their running processes are done; no lock is held.
			if (!old) {
				return;
			}
			for (auto& [id, node] : old->nodes) {
				auto now = fresh->nodes.find(id);
				if (now != fresh->nodes.end() && now->second->instance.get() == node->instance.get()) {
					continue;
				}
				if (now == fresh->nodes.end()) {
					node->state->leave_plan();
				}
				if (node->state->claim_retire(node->instance)) {
					deactivate_retired(logger_, id, node->instance);
					node->state->finish_transition(true);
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
					results[i] = owner->evaluate(nodes[i], t, *local, *act);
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
				one.push_back(evaluate(nodes.front(), t, local, act));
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
			thread::set_current_name("knurbs-graph-" + std::to_string(index));
			for (;;) {
				std::shared_ptr<level_job> job;
				{
					std::unique_lock guard(pool_lock_);
					pool_wake_.wait(guard, [&] { return stopping_ || !queue_.empty(); });
					if (stopping_) {
						return;
					}
					job = std::move(queue_.front());
					queue_.pop_front();
				}
				// A job may be complete already (the others were quicker): work() then finds nothing to claim and does
				// not touch the tick's data.
				job->work();
			}
		}

		value_map executor_impl::evaluate(const ref<exec_node>& n, timestamp t, const tick_values& local, const activity_map& act)
		{
			value_map inputs;
			{
				garbage          trash;
				std::unique_lock lock(mutex_);
				auto&            cache = n->state->cache;
				auto             it    = find_entry(cache, t);
				while (it != cache.end() && it->state == entry_state::running) {
					n->state->done.wait(lock);
					it = find_entry(cache, t);
				}
				if (it != cache.end() && it->state == entry_state::done) {
					return it->outputs;
				}
				if (it == cache.end()) {
					it = cache.insert(cache.end(), cache_entry{t, entry_state::pending, {}});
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
				for (;;) {
					ref<node_instance> old;
					auto               step = n->state->begin_process(n->instance, old);
					if (step == node_runtime::step::skip) {
						break;
					}
					if (step == node_runtime::step::deactivate) {
						deactivate_retired(n->logger, n->id, old);
						n->state->finish_transition(true);
						continue;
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
							return instance.process(ctx);
						},
						true);
					if (r) {
						outputs = std::move(*r);
					}
					break;
				}
			} catch (...) {
				// Never leave the entry running: waiters would wait forever.
				garbage         trash;
				std::lock_guard lock(mutex_);
				finish(*n, t, {}, trash);
				throw;
			}
			{
				garbage         trash;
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
			auto  it    = find_entry(cache, t);
			if (it == cache.end()) {
				it = cache.insert(cache.end(), cache_entry{t, entry_state::pending, {}});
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
			std::lock_guard lock(mutex_);
			auto            s = states_.find(output.node);
			if (s == states_.end()) {
				return {};
			}
			auto& cache = s->second->cache;
			auto  it    = std::ranges::find(cache, t, &cache_entry::time);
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
			}
			pool_wake_.notify_all();
			// Ticks that are running finish on their own threads; the jthreads join here.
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
