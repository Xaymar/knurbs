#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <mutex>
#include <latch>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/executor.hpp"
#include "knurbs/graph/graph.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

#if defined(__linux__)
#include <sys/resource.h>
#endif

using knurbs::core;
using knurbs::data;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* source_id  = "com.example.fake.source";
	constexpr const char* add_id     = "com.example.fake.add";
	constexpr const char* mix_id     = "com.example.fake.mix";
	constexpr const char* sink_id    = "com.example.fake.sink";
	constexpr const char* throw_id   = "com.example.fake.throw";
	constexpr const char* overlap_id = "com.example.overlap";

	// What the overlap sources share: both count down, then wait for the other (up to 5 s).
	struct overlap_state {
		std::latch        gate{2};
		std::atomic<int>  timed_out{0};
		std::atomic<int>  ran{0};
	};

	// A source that only finishes in time when another instance of it runs at the same time.
	class overlap final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			std::shared_ptr<overlap_state> shared_;

			public:
			instance(std::shared_ptr<fake_stats> s, std::shared_ptr<overlap_state> o) : fake_instance(std::move(s)), shared_(std::move(o)) {}
			format_map output_formats(const format_map&, const data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			value_map process(process_context&) override
			{
				++stats_->process;
				++shared_->ran;
				shared_->gate.count_down();
				auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				while (!shared_->gate.try_wait()) {
					if (std::chrono::steady_clock::now() > limit) {
						++shared_->timed_out;
						break;
					}
					std::this_thread::yield();
				}
				return {{"out", make_value(1, "video-cpu")}};
			}
		};

		public:
		std::shared_ptr<overlap_state> shared = std::make_shared<overlap_state>();

		overlap() : fake_type(overlap_id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats, shared);
			inst->update(settings);
			return inst;
		}
	};


	constexpr const char* hook_id = "com.example.hook";

	// What hook nodes share: process() reports a format change on its first call, and the destructor of an instance
	// calls `on_destroy`.
	struct hook_state {
		std::atomic<bool>       reported{false};
		std::mutex              lock;
		std::function<void()>   on_destroy;
	};

	// Passes `in` on to `out`.
	class hook final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			std::shared_ptr<hook_state> shared_;

			public:
			instance(std::shared_ptr<fake_stats> s, std::shared_ptr<hook_state> h) : fake_instance(std::move(s)), shared_(std::move(h)) {}
			~instance() override
			{
				std::function<void()> f;
				{
					std::lock_guard guard(shared_->lock);
					f = shared_->on_destroy;
				}
				if (f) {
					f();
				}
			}
			format_map output_formats(const format_map&, const data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			value_map process(process_context& ctx) override
			{
				++stats_->process;
				if (!shared_->reported.exchange(true)) {
					ctx.report_format_change();
				}
				return {{"out", make_value(fakes_detail::payload_of(ctx.inputs(), "in"), "video-cpu")}};
			}
		};

		public:
		std::shared_ptr<hook_state> shared = std::make_shared<hook_state>();

		hook() : fake_type(hook_id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats, shared);
			inst->update(settings);
			return inst;
		}
	};


	constexpr const char* exclusive_id = "com.example.exclusive";

	// What exclusive instances share: how many process() or update() calls are in one instance right now, and how often
	// a call found another one in there.
	struct exclusive_state {
		std::atomic<int> overlaps{0};
		std::atomic<int> calls{0};
	};

	// Passes `in` on to `out`; checks that its process() and update() calls never overlap. The instance's own state
	// is in plain members, so that a thread sanitizer sees an overlap too.
	class exclusive final : public fakes_detail::fake_type {
		class instance final : public node_instance {
			std::shared_ptr<exclusive_state> shared_;
			std::atomic<int>                 busy_{0};
			std::int64_t                     setting_ = 0;
			std::int64_t                     runs_    = 0;

			void enter()
			{
				if (busy_.fetch_add(1) != 0) {
					++shared_->overlaps;
				}
				++shared_->calls;
			}
			void leave()
			{
				std::this_thread::sleep_for(std::chrono::microseconds(200));
				busy_.fetch_sub(1);
			}

			public:
			explicit instance(std::shared_ptr<exclusive_state> s) : shared_(std::move(s)) {}
			void update(const data& settings) override
			{
				enter();
				setting_ = fakes_detail::int_or(settings, "v", 0);
				leave();
			}
			format_map output_formats(const format_map& inputs, const data&) override
			{
				auto it = inputs.find("in");
				return it == inputs.end() ? format_map{} : format_map{{"out", it->second}};
			}
			value_map process(process_context& ctx) override
			{
				enter();
				++runs_;
				auto it  = ctx.inputs().find("in");
				auto out = it == ctx.inputs().end() ? value_map{} : value_map{{"out", it->second}};
				leave();
				return out;
			}
		};

		public:
		std::shared_ptr<exclusive_state> shared = std::make_shared<exclusive_state>();

		exclusive() : fake_type(exclusive_id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data&) const override
		{
			return knurbs::make<instance>(shared);
		}
	};

	struct fixture {
		ref<core>           c = core::create(core::options{"config", "cache"});
		ref<graph>          g;
		ref<instance_store> store = instance_store::create();
		ref<executor>       exec;

		explicit fixture(std::uint32_t workers)
		{
			register_fakes(*c);
			c->registry().add(knurbs::make<overlap>());
			g = graph::create(c, fakes_detail::pipeline_id);
			executor::options o;
			o.workers = workers;
			exec      = executor::create(c, store, std::move(o));
		}

		node_id node(const char* type, ref<data> settings = data::create())
		{
			return g->add_node(type, std::move(settings));
		}

		node_id with_int(const char* type, const char* key, std::int64_t v)
		{
			auto s = data::create();
			s->set_int(key, v);
			return node(type, s);
		}

		node_id sink(std::int64_t fps = 60)
		{
			return with_int(sink_id, "fps", fps);
		}

		void compile_now()
		{
			auto p = compile(*g->snapshot(), c->registry(), *store);
			assert_true(p->disabled().empty());
			exec->set_plan(p);
		}

		template<typename T>
		T& type(const char* id)
		{
			return *dynamic_cast<T*>(c->registry().find(id).get());
		}

		int runs(const char* id)
		{
			return dynamic_cast<fakes_detail::fake_type&>(*c->registry().find(id)).stats->process.load();
		}

		std::vector<std::pair<timestamp, int>> recorded()
		{
			auto&           r = *type<fake_sink>(sink_id).record;
			std::lock_guard guard(r.lock);
			return r.entries;
		}
	};

	timestamp at(std::int64_t fps, std::int64_t k)
	{
		return tick_time(rate{fps, 1}, k);
	}

} // namespace

static void test_independent_branches_overlap(void**)
{
	fixture f(2);
	auto    a   = f.node(overlap_id);
	auto    b   = f.node(overlap_id);
	auto    mix = f.node(mix_id);
	auto    snk = f.sink();
	f.g->connect({a, "out"}, {mix, "in.0"});
	f.g->connect({b, "out"}, {mix, "in.1"});
	f.g->connect({mix, "out"}, {snk, "in"});
	f.compile_now();

	f.exec->tick(snk, 0);
	auto& shared = *f.type<overlap>(overlap_id).shared;
	assert_int_equal(shared.ran.load(), 2);
	assert_int_equal(shared.timed_out.load(), 0);
	assert_int_equal(f.recorded().at(0).second, 2);
}

static void test_dependent_nodes_ordered(void**)
{
	fixture f(4);
	auto    src = f.node(source_id);
	auto    mix = f.node(mix_id);
	auto    snk = f.sink();
	// Four branches of two adds each; every one needs the source of the same tick.
	for (int i = 0; i < 4; ++i) {
		auto first  = f.with_int(add_id, "add", 10);
		auto second = f.with_int(add_id, "add", 100);
		f.g->connect({src, "out"}, {first, "in"});
		f.g->connect({first, "out"}, {second, "in"});
		f.g->connect({second, "out"}, {mix, "in." + std::to_string(i)});
	}
	f.g->connect({mix, "out"}, {snk, "in"});
	f.compile_now();

	constexpr int count = 1000;
	for (int k = 0; k < count; ++k) {
		f.exec->tick(snk, at(60, k));
	}
	auto rec = f.recorded();
	assert_int_equal(rec.size(), count);
	for (int k = 0; k < count; ++k) {
		// The source counts its runs: the payload of tick k is k + 1, never the fallback 0.
		assert_int_equal(rec[k].second, 4 * (k + 1 + 110));
	}
	assert_int_equal(f.runs(source_id), count);
	assert_int_equal(f.runs(add_id), 8 * count);
}

static void test_concurrent_roots_same_time(void**)
{
	fixture f(8);
	auto    src = f.node(source_id);
	auto    a   = f.sink(60);
	auto    b   = f.sink(60);
	auto    add = f.with_int(add_id, "add", 1);
	auto    sub = f.with_int(add_id, "add", 2);
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({src, "out"}, {sub, "in"});
	f.g->connect({add, "out"}, {a, "in"});
	f.g->connect({sub, "out"}, {b, "in"});
	f.compile_now();

	constexpr int count = 10000;
	std::barrier  sync(2);
	auto          run = [&](node_id root) {
		for (int i = 0; i < count; ++i) {
			sync.arrive_and_wait();
			f.exec->tick(root, at(60, i));
		}
	};
	std::thread first(run, a);
	std::thread second(run, b);
	first.join();
	second.join();
	assert_int_equal(f.runs(source_id), count);
	assert_int_equal(f.runs(add_id), 2 * count);
	assert_int_equal(f.runs(sink_id), 2 * count);
}

static void test_throwing_branch_completes_tick(void**)
{
	fixture f(4);
	auto    src   = f.node(source_id);
	auto    bad   = f.node(throw_id);
	auto    good  = f.with_int(add_id, "add", 5);
	auto    mix   = f.node(mix_id);
	auto    snk   = f.sink();
	auto    ts    = data::create();
	ts->set_bool("throw", true);
	f.g->set_settings(bad, ts);
	f.g->connect({src, "out"}, {bad, "in"});
	f.g->connect({src, "out"}, {good, "in"});
	f.g->connect({bad, "out"}, {mix, "in.0"});
	f.g->connect({good, "out"}, {mix, "in.1"});
	f.g->connect({mix, "out"}, {snk, "in"});
	f.compile_now();

	for (int k = 0; k < 20; ++k) {
		f.exec->tick(snk, at(60, k));
	}
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 20);
	// The throwing node gives the fallback (0); the other branch is unaffected.
	assert_int_equal(rec[0].second, 1 + 5);
	assert_int_equal(rec[19].second, 20 + 5);
	// Disabled after the first throw.
	assert_int_equal(f.runs(throw_id), 1);
}

static void test_tick_after_stop_runs_serially(void**)
{
	fixture f(3);
	auto    src = f.node(source_id);
	auto    a   = f.with_int(add_id, "add", 1);
	auto    b   = f.with_int(add_id, "add", 2);
	auto    mix = f.node(mix_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {a, "in"});
	f.g->connect({src, "out"}, {b, "in"});
	f.g->connect({a, "out"}, {mix, "in.0"});
	f.g->connect({b, "out"}, {mix, "in.1"});
	f.g->connect({mix, "out"}, {snk, "in"});
	f.compile_now();

	f.exec->tick(snk, at(60, 0));
	f.exec->stop();
	f.exec->stop(); // idempotent
	// Documented: a tick after stop() does not hang, it runs on the calling thread alone.
	f.exec->tick(snk, at(60, 1));
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 2);
	assert_int_equal(rec[1].second, (2 + 1) + (2 + 2));
}

// Starting a worker thread fails (the address space is limited to what the process uses now, plus room for a few
// thread stacks): create() throws, after the workers it did start have left, instead of hanging on them.
static void test_worker_spawn_failure_throws(void**)
{
#if defined(__linux__) && !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
	fixture f(1);
	std::uint64_t vm_kb = 0;
	{
		std::ifstream status("/proc/self/status");
		std::string   line;
		while (std::getline(status, line)) {
			if (line.starts_with("VmSize:")) {
				vm_kb = std::stoull(line.substr(7));
			}
		}
	}
	assert_true(vm_kb > 0);

	auto        outcome = std::make_shared<std::atomic<int>>(0); // 1: threw, 2: returned
	std::latch  limited{1};
	std::thread creator([&limited, outcome, c = f.c, store = f.store] {
		limited.wait();
		try {
			executor::options o;
			o.workers = 512;
			auto e    = executor::create(c, store, std::move(o));
			outcome->store(2);
		} catch (...) {
			outcome->store(1);
		}
	});

	rlimit old{};
	assert_int_equal(getrlimit(RLIMIT_AS, &old), 0);
	rlimit low = old;
	low.rlim_cur = static_cast<rlim_t>(vm_kb * 1024 + 96 * 1024 * 1024);
	assert_int_equal(setrlimit(RLIMIT_AS, &low), 0);
	limited.count_down();
	auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (outcome->load() == 0 && std::chrono::steady_clock::now() < limit) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	setrlimit(RLIMIT_AS, &old);
	if (outcome->load() == 0) {
		creator.detach();
		fail_msg("executor::create hung after a worker failed to start");
	}
	creator.join();
	assert_int_equal(outcome->load(), 1);
#endif
}

// stop() drops the level jobs nobody took. The last one may hold the last reference to a plan, whose nodes' instances
// are then released right there (the destruction queue is stopped): plugin code, which must not run under an
// executor lock. Here the destructor of such an instance ticks the executor, with a level of two nodes.
static void test_stop_releases_queued_jobs_outside_locks(void**)
{
	auto c     = core::create(core::options{"config", "cache"});
	auto store = instance_store::create();
	register_fakes(*c);
	auto type = knurbs::make<hook>();
	c->registry().add(type);
	auto g = graph::create(c, fakes_detail::pipeline_id);

	// The worker is kept busy in recompile_needed, so level jobs stay queued.
	auto              entered = std::make_shared<std::atomic<bool>>(false);
	auto              release = std::make_shared<std::latch>(1);
	executor::options o;
	o.workers          = 1;
	o.recompile_needed = [entered, release] {
		entered->store(true);
		release->wait();
	};
	auto exec = executor::create(c, store, std::move(o));

	auto src = g->add_node(source_id, data::create());
	auto a   = g->add_node(hook_id, data::create());
	auto s1  = data::create();
	s1->set_int("add", 1);
	auto b  = g->add_node(add_id, s1);
	auto s2 = data::create();
	s2->set_int("add", 2);
	auto cc  = g->add_node(add_id, s2);
	auto mix = g->add_node(mix_id, data::create());
	auto snk = g->add_node(sink_id, data::create());
	g->connect({src, "out"}, {a, "in"});
	g->connect({src, "out"}, {b, "in"});
	g->connect({src, "out"}, {cc, "in"});
	g->connect({a, "out"}, {mix, "in.0"});
	g->connect({b, "out"}, {mix, "in.1"});
	g->connect({cc, "out"}, {mix, "in.2"});
	g->connect({mix, "out"}, {snk, "in"});
	exec->set_plan(compile(*g->snapshot(), c->registry(), *store));
	exec->tick(snk, at(60, 0));
	auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!entered->load() && std::chrono::steady_clock::now() < limit) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	assert_true(entered->load());
	// The worker is busy: this tick's job for the level {a, b, cc} stays queued, holding the plan.
	exec->tick(snk, at(60, 1));

	// Instances are released inline from now on.
	c->destruction_queue()->flush();
	c->destruction_queue()->stop();
	g->remove_node(a);
	exec->set_plan(compile(*g->snapshot(), c->registry(), *store));
	{
		std::lock_guard guard(type->shared->lock);
		type->shared->on_destroy = [exec, snk] {
			try {
				exec->tick(snk, at(60, 2));
			} catch (...) {
			}
		};
	}

	auto stopped = std::make_shared<std::atomic<bool>>(false);
	std::thread([exec, stopped] {
		exec->stop();
		stopped->store(true);
	}).detach();
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	release->count_down();
	limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!stopped->load() && std::chrono::steady_clock::now() < limit) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	if (!stopped->load()) {
		fail_msg("stop() hung releasing a queued level job");
	}
	// The instance was released by stop(), and its tick ran.
	auto& rec = *dynamic_cast<fake_sink&>(*c->registry().find(sink_id)).record;
	{
		std::lock_guard guard(rec.lock);
		assert_int_equal(rec.entries.size(), 3);
		assert_int_equal(rec.entries.back().first, at(60, 2));
	}
	{
		std::lock_guard guard(type->shared->lock);
		type->shared->on_destroy = nullptr;
	}
}

// stop() on a worker (from recompile_needed) while another thread is in stop(), joining that worker: neither waits
// for the other.
static void test_stop_on_worker_during_stop(void**)
{
	auto c     = core::create(core::options{"config", "cache"});
	auto store = instance_store::create();
	register_fakes(*c);
	auto type = knurbs::make<hook>();
	c->registry().add(type);
	auto g = graph::create(c, fakes_detail::pipeline_id);

	struct shared {
		std::atomic<bool>       entered{false};
		std::atomic<bool>       stopping{false};
		knurbs::weak<executor>  exec;
	};
	auto              state = std::make_shared<shared>();
	executor::options o;
	o.workers          = 2;
	o.recompile_needed = [state] {
		state->entered.store(true);
		while (!state->stopping.load()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		// The other thread is in stop() by now.
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		if (auto e = state->exec.lock()) {
			e->stop();
		}
	};
	auto exec   = executor::create(c, store, std::move(o));
	state->exec = knurbs::weak<executor>(exec);

	auto src = g->add_node(source_id, data::create());
	auto h   = g->add_node(hook_id, data::create());
	auto snk = g->add_node(sink_id, data::create());
	g->connect({src, "out"}, {h, "in"});
	g->connect({h, "out"}, {snk, "in"});
	exec->set_plan(compile(*g->snapshot(), c->registry(), *store));
	exec->tick(snk, at(60, 0)); // reports a format change: recompile_needed runs on a worker
	auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!state->entered.load() && std::chrono::steady_clock::now() < limit) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	assert_true(state->entered.load());

	auto stopped = std::make_shared<std::atomic<bool>>(false);
	std::thread([exec, stopped, state] {
		state->stopping.store(true);
		exec->stop();
		stopped->store(true);
	}).detach();
	limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!stopped->load() && std::chrono::steady_clock::now() < limit) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	if (!stopped->load()) {
		fail_msg("stop() and a worker's stop() waited for each other");
	}
}

// Calls into one instance never overlap: two threads tick roots of uneven rates (60 and 50 per second) that share a
// node, so it runs for different timestamps on both, while plans with other settings make it update().
static void test_process_calls_serialized(void**)
{
	fixture f(3);
	auto    type = knurbs::make<exclusive>();
	f.c->registry().add(type);
	auto src = f.node(source_id);
	auto ex  = f.node(exclusive_id);
	auto s60 = f.sink(60);
	auto s50 = f.sink(50);
	f.g->connect({src, "out"}, {ex, "in"});
	f.g->connect({ex, "out"}, {s60, "in"});
	f.g->connect({ex, "out"}, {s50, "in"});
	f.compile_now();

	std::atomic<bool> done{false};
	std::thread       a([&] {
		for (std::int64_t k = 0; k < 120; ++k) {
			f.exec->tick(s60, at(60, k));
		}
	});
	std::thread b([&] {
		for (std::int64_t k = 0; k < 100; ++k) {
			f.exec->tick(s50, at(50, k));
		}
	});
	std::thread edits([&] {
		for (std::int64_t v = 1; !done.load(); ++v) {
			auto s = data::create();
			s->set_int("v", v);
			f.g->set_settings(ex, s);
			f.compile_now();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	});
	a.join();
	b.join();
	done.store(true);
	edits.join();
	assert_true(type->shared->calls.load() > 0);
	assert_int_equal(type->shared->overlaps.load(), 0);
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_independent_branches_overlap),
		cmocka_unit_test(test_dependent_nodes_ordered),
		cmocka_unit_test(test_concurrent_roots_same_time),
		cmocka_unit_test(test_throwing_branch_completes_tick),
		cmocka_unit_test(test_tick_after_stop_runs_serially),
		cmocka_unit_test(test_worker_spawn_failure_throws),
		cmocka_unit_test(test_stop_releases_queued_jobs_outside_locks),
		cmocka_unit_test(test_stop_on_worker_during_stop),
		cmocka_unit_test(test_process_calls_serialized),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
