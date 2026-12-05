#include <algorithm>
#include <atomic>
#include <chrono>
#include <latch>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/executor.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/thread.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::data;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* source_id   = "com.example.fake.source";
	constexpr const char* add_id      = "com.example.fake.add";
	constexpr const char* sink_id     = "com.example.fake.sink";
	constexpr const char* wait_id     = "com.example.fake.wait";
	constexpr const char* tracked_id  = "com.example.tracked";
	constexpr const char* reporter_id = "com.example.reporter";
	constexpr const char* gated_id    = "com.example.gated";

	// What became of the instances of `tracked`.
	struct lifetime {
		ref<knurbs::thread::task_queue> queue; // the destruction queue
		std::atomic<int>                deactivated{0};
		std::atomic<int>                deactivated_on_queue{0};
		std::atomic<int>                destroyed{0};
		std::atomic<int>                destroyed_on_queue{0};
		std::function<void()>           on_deactivate; // set before the instances run
	};

	// A source (payload 1) whose instances record deactivate() and where they were destroyed.
	class tracked final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			std::shared_ptr<lifetime> life_;

			public:
			instance(std::shared_ptr<fake_stats> s, std::shared_ptr<lifetime> l) : fake_instance(std::move(s)), life_(std::move(l)) {}
			~instance() override
			{
				// Where first: a test that sees `destroyed` then reads `destroyed_on_queue`.
				if (life_->queue->on_queue_thread()) {
					++life_->destroyed_on_queue;
				}
				++life_->destroyed;
			}
			format_map output_formats(const format_map&, const data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			void deactivate() override
			{
				if (life_->queue->on_queue_thread()) {
					++life_->deactivated_on_queue;
				}
				++life_->deactivated;
				if (life_->on_deactivate) {
					life_->on_deactivate();
				}
			}
			value_map process(process_context&) override
			{
				return {{"out", make_value(1, "video-cpu")}};
			}
		};

		public:
		std::shared_ptr<lifetime> life = std::make_shared<lifetime>();

		explicit tracked(const char* id = tracked_id) : fake_type(id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats, life);
			inst->update(settings);
			return inst;
		}
	};

	// A source whose payload is its tick number (from 1) and that reports a format change from the time `from` on.
	class reporter final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			timestamp from_;
			int       runs_ = 0;

			public:
			instance(std::shared_ptr<fake_stats> s, timestamp from) : fake_instance(std::move(s)), from_(from) {}
			format_map output_formats(const format_map&, const data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			value_map process(process_context& ctx) override
			{
				if (ctx.time() >= from_) {
					ctx.report_format_change();
				}
				return {{"out", make_value(++runs_, "video-cpu")}};
			}
		};

		public:
		timestamp from;

		explicit reporter(timestamp f) : fake_type(reporter_id, fakes_detail::pipeline_id), from(f) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats, from);
			inst->update(settings);
			return inst;
		}
	};

	// A source whose process() waits for `gate`.
	class gated final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			std::shared_ptr<std::latch> gate_;

			public:
			instance(std::shared_ptr<fake_stats> s, std::shared_ptr<std::latch> g) : fake_instance(std::move(s)), gate_(std::move(g)) {}
			format_map output_formats(const format_map&, const data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			value_map process(process_context&) override
			{
				++stats_->process;
				gate_->wait();
				return {{"out", make_value(1, "video-cpu")}};
			}
		};

		public:
		std::shared_ptr<std::latch> gate;

		explicit gated(std::shared_ptr<std::latch> g) : fake_type(gated_id, fakes_detail::pipeline_id), gate(std::move(g)) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats, gate);
			inst->update(settings);
			return inst;
		}
	};

	// in -> out (in + the setting `add`). Counts update() and process() calls that overlap; its setting is a plain member,
	// so an overlap is a data race too.
	constexpr const char* overlap_id = "com.example.overlap";
	struct overlap_seen {
		std::atomic<int> in_update{0};
		std::atomic<int> in_process{0};
		std::atomic<int> overlaps{0};
		std::atomic<int> updates{0};
	};
	class overlap final : public fakes_detail::fake_type {
		class instance final : public node_instance {
			std::shared_ptr<overlap_seen> seen_;
			std::int64_t                  add_ = 0;

			public:
			explicit instance(std::shared_ptr<overlap_seen> s) : seen_(std::move(s)) {}
			void update(const data& settings) override
			{
				++seen_->in_update;
				if (seen_->in_process.load() > 0) {
					++seen_->overlaps;
				}
				add_ = fakes_detail::int_or(settings, "add", 0);
				std::this_thread::sleep_for(std::chrono::microseconds(100));
				if (seen_->in_process.load() > 0) {
					++seen_->overlaps;
				}
				--seen_->in_update;
				++seen_->updates;
			}
			format_map output_formats(const format_map&, const data&) override
			{
				return {{"out", knurbs::make<fake_format>("video-cpu", "rgba")}};
			}
			value_map process(process_context& ctx) override
			{
				++seen_->in_process;
				if (seen_->in_update.load() > 0) {
					++seen_->overlaps;
				}
				int v = fakes_detail::payload_of(ctx.inputs(), "in") + static_cast<int>(add_);
				std::this_thread::sleep_for(std::chrono::microseconds(100));
				if (seen_->in_update.load() > 0) {
					++seen_->overlaps;
				}
				--seen_->in_process;
				return {{"out", value{knurbs::make<fake_payload>(v), knurbs::make<fake_format>("video-cpu", "rgba")}}};
			}
		};

		public:
		std::shared_ptr<overlap_seen> seen = std::make_shared<overlap_seen>();

		overlap() : fake_type(overlap_id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(seen);
			inst->update(settings);
			return inst;
		}
	};

	timestamp at(std::int64_t k)
	{
		return tick_time(rate{60, 1}, k);
	}

	struct fixture {
		ref<core>           c = core::create(core::options{"config", "cache"});
		ref<graph>          g;
		ref<instance_store> store = instance_store::create();
		ref<executor>       exec;

		explicit fixture(executor::options opts = {})
		{
			register_fakes(*c);
			auto t         = knurbs::make<tracked>();
			t->life->queue = c->destruction_queue();
			c->registry().add(t);
			c->registry().add(knurbs::make<reporter>(at(3)));
			g    = graph::create(c, fakes_detail::pipeline_id);
			exec = executor::create(c, store, std::move(opts));
		}

		node_id node(const char* type, ref<data> settings = data::create())
		{
			return g->add_node(type, std::move(settings));
		}

		static ref<data> with_int(const char* key, std::int64_t v)
		{
			auto s = data::create();
			s->set_int(key, v);
			return s;
		}

		node_id sink()
		{
			return node(sink_id, with_int("fps", 60));
		}

		ref<plan> compile_now()
		{
			auto p = compile(*g->snapshot(), c->registry(), *store);
			assert_true(p->disabled().empty());
			exec->set_plan(p);
			return p;
		}

		template<typename T>
		T& type(const char* id)
		{
			return *dynamic_cast<T*>(c->registry().find(id).get());
		}

		std::vector<std::pair<timestamp, int>> recorded()
		{
			auto&           r = *type<fake_sink>(sink_id).record;
			std::lock_guard guard(r.lock);
			return r.entries;
		}

		// Runs what is on the destruction queue, and what that posted, until `done` or 5 s passed.
		template<class F>
		bool settle(F done)
		{
			auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (!done()) {
				if (std::chrono::steady_clock::now() > until) {
					return false;
				}
				c->destruction_queue()->flush();
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			return true;
		}
	};

	template<class F>
	bool wait_for(F done, std::chrono::milliseconds limit = std::chrono::milliseconds(5000))
	{
		auto until = std::chrono::steady_clock::now() + limit;
		while (!done()) {
			if (std::chrono::steady_clock::now() > until) {
				return false;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	}

} // namespace

// A tick that started finishes on the plan it started with, with that plan's settings, also for the nodes it reaches
// after the swap; the next tick uses the new plan and its settings.
static void test_swap_at_tick_boundary(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    w   = f.node(wait_id);
	auto    add = f.node(add_id, fixture::with_int("add", 10));
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {w, "in"});
	f.g->connect({w, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {snk, "in"});
	f.compile_now();

	std::thread blocked([&] { f.exec->tick(snk, at(0)); });
	assert_true(wait_for([&] { return f.type<fake_wait>(wait_id).stats->process.load() == 1; }));

	std::atomic<bool> swapped{false};
	std::thread       editor([&] {
		f.g->set_settings(add, fixture::with_int("add", 20));
		f.compile_now();
		swapped = true;
	});
	// set_plan does not wait for the blocked tick.
	assert_true(wait_for([&] { return swapped.load(); }));
	editor.join();
	f.type<fake_wait>(wait_id).gate->count_down();
	blocked.join();

	f.exec->tick(snk, at(1));
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 2);
	assert_int_equal(rec[0].first, at(0));
	assert_int_equal(rec[0].second, 1 + 10);
	assert_int_equal(rec[1].first, at(1));
	assert_int_equal(rec[1].second, 2 + 20);
}

// update() and process() of one instance never overlap, however settings change while ticks run.
static void test_update_excludes_process(void**)
{
	fixture f;
	f.c->registry().add(knurbs::make<overlap>());
	auto src = f.node(source_id);
	auto o   = f.node(overlap_id, fixture::with_int("add", 1));
	auto snk = f.sink();
	f.g->connect({src, "out"}, {o, "in"});
	f.g->connect({o, "out"}, {snk, "in"});
	f.compile_now();

	auto&             probe = *f.type<overlap>(overlap_id).seen;
	std::atomic<bool> done{false};
	std::thread       ticker([&] {
		for (int k = 0; !done; ++k) {
			f.exec->tick(snk, at(k));
		}
	});
	for (int i = 0; i < 200; ++i) {
		f.g->set_settings(o, fixture::with_int("add", 1 + i % 5));
		f.compile_now();
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}
	done = true;
	ticker.join();
	assert_int_equal(probe.overlaps.load(), 0);
	assert_true(probe.updates.load() > 0);
}

// A node that stays in the plan keeps its instance and state across swaps.
static void test_state_carried_over(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    add = f.node(add_id, fixture::with_int("add", 0));
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {snk, "in"});
	f.compile_now();
	for (int k = 0; k < 50; ++k) {
		f.exec->tick(snk, at(k));
		f.g->set_settings(add, fixture::with_int("add", 0)); // same settings, a new revision
		auto s = data::create();
		s->set_int("swap", k);
		f.g->set_settings(src, s);
		f.compile_now();
	}
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 50);
	for (int k = 0; k < 50; ++k) {
		assert_int_equal(rec[static_cast<std::size_t>(k)].second, k + 1);
	}
}

// set_plan does not wait for a process of a node that left the plan: the destruction queue does, then deactivates it.
static void test_set_plan_does_not_block(void**)
{
	fixture f;
	auto    src  = f.node(source_id);
	auto    w    = f.node(wait_id);
	auto    snk  = f.sink();
	f.g->connect({src, "out"}, {w, "in"});
	f.g->connect({w, "out"}, {snk, "in"});
	auto snk2 = f.sink();
	auto src2 = f.node(source_id);
	f.g->connect({src2, "out"}, {snk2, "in"});
	f.compile_now();

	auto&       wait_type = f.type<fake_wait>(wait_id);
	std::thread blocked([&] { f.exec->tick(snk, at(0)); });
	assert_true(wait_for([&] { return wait_type.stats->process.load() == 1; }));

	std::atomic<bool> swapped{false};
	std::thread       editor([&] {
		f.g->remove_node(snk);
		f.g->remove_node(w);
		f.compile_now();
		swapped = true;
	});
	bool returned = wait_for([&] { return swapped.load(); }, std::chrono::milliseconds(2000));
	wait_type.gate->count_down();
	editor.join();
	blocked.join();
	assert_true(returned);

	f.exec->tick(snk2, at(1));
	assert_true(f.settle([&] { return wait_type.stats->deactivate.load() == 1; }));
}

// The instance of a node that left the plan is deactivated and destroyed on the destruction queue.
static void test_removed_node_released_off_tick(void**)
{
	fixture f;
	auto    src  = f.node(source_id);
	auto    snk  = f.sink();
	auto    gone = f.node(tracked_id);
	auto    snk2 = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.g->connect({gone, "out"}, {snk2, "in"});
	f.compile_now();
	f.exec->tick(snk, at(0));
	f.exec->tick(snk2, at(0));

	f.g->remove_node(snk2);
	f.g->remove_node(gone);
	f.compile_now();
	f.exec->tick(snk, at(1));

	auto& life = *f.type<tracked>(tracked_id).life;
	assert_true(f.settle([&] { return life.destroyed.load() == 1; }));
	assert_int_equal(life.deactivated.load(), 1);
	assert_int_equal(life.destroyed_on_queue.load(), 1);
}

// Retiring an instance that was never activated does not wait for the processes of the instance that replaced it.
static void test_retire_does_not_wait_for_new_instance(void**)
{
	fixture f;
	auto    gate = std::make_shared<std::latch>(1);
	auto    old  = knurbs::make<gated>(gate);
	f.c->registry().add(old, "m1");
	auto src = f.node(gated_id);
	auto snk = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.compile_now(); // never ticked: its instance is not activated

	f.c->registry().remove_module("m1");
	auto replacement = knurbs::make<gated>(gate);
	f.c->registry().add(replacement, "m2");
	// Hold the destruction queue, so that the retiring runs while the new instance is busy.
	auto hold = std::make_shared<std::latch>(1);
	f.c->destruction_queue()->post([hold] { hold->wait(); });
	f.compile_now();

	std::thread ticking([&] { f.exec->tick(snk, at(0)); });
	assert_true(wait_for([&] { return replacement->stats->process.load() == 1; }));
	hold->count_down();
	std::atomic<bool> flushed{false};
	std::thread       flushing([&] {
		f.c->destruction_queue()->flush();
		flushed = true;
	});
	bool done = wait_for([&] { return flushed.load(); }, std::chrono::milliseconds(2000));
	gate->count_down();
	ticking.join();
	flushing.join();
	assert_true(done);
	assert_int_equal(old->stats->deactivate.load(), 0);
}

// A result cached under one plan is not served to a plan with other settings for that node or upstream of it; nodes
// whose settings and inputs did not change keep theirs.
static void test_cached_result_follows_settings(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    add = f.node(add_id, fixture::with_int("add", 1));
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {snk, "in"});
	f.compile_now();
	f.exec->tick(snk, at(0));

	f.g->set_settings(add, fixture::with_int("add", 5));
	f.compile_now();
	f.exec->tick(snk, at(0));
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 2);
	assert_int_equal(rec[0].second, 1 + 1);
	assert_int_equal(rec[1].second, 1 + 5);
	assert_int_equal(f.type<fake_source>(source_id).stats->process.load(), 1);
	auto* v = dynamic_cast<fake_payload*>(f.exec->result({add, "out"}, at(0)).payload.get());
	assert_non_null(v);
	assert_int_equal(v->value, 1 + 5);
}

// The executor forgets the state of a node that left the plan once nothing uses it any more.
static void test_node_state_pruned(void**)
{
	fixture f;
	auto    src  = f.node(source_id);
	auto    snk  = f.sink();
	auto    gone = f.node(tracked_id);
	auto    snk2 = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.g->connect({gone, "out"}, {snk2, "in"});
	f.compile_now();
	f.exec->tick(snk, at(0));
	f.exec->tick(snk2, at(0));
	auto known = [&](node_id n) {
		auto list = f.exec->timings();
		return std::ranges::any_of(list, [&](const executor::node_timing& t) { return t.node == n; });
	};
	assert_true(known(gone));

	f.g->remove_node(snk2);
	f.g->remove_node(gone);
	f.compile_now();
	f.exec->tick(snk, at(1));
	assert_true(f.settle([&] { return !known(gone) && !known(snk2); }));
	assert_true(known(src));
	assert_true(known(snk));
}

// One thread ticks while another edits and swaps: every value is the source's count plus one of the settings.
static void test_swap_stress(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    add = f.node(add_id, fixture::with_int("add", 1));
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {snk, "in"});
	f.compile_now();

	constexpr int ticks = 5000;
	constexpr int swaps = 500;
	std::thread   ticker([&] {
		for (int k = 0; k < ticks; ++k) {
			f.exec->tick(snk, at(k));
		}
	});
	std::thread editor([&] {
		for (int i = 0; i < swaps; ++i) {
			f.g->set_settings(add, fixture::with_int("add", 1 + i % 7));
			f.compile_now();
		}
	});
	ticker.join();
	editor.join();

	auto rec = f.recorded();
	assert_int_equal(rec.size(), ticks);
	int bad = 0;
	for (int k = 0; k < ticks; ++k) {
		int added = rec[static_cast<std::size_t>(k)].second - (k + 1);
		if (added < 1 || added > 7) {
			++bad;
		}
	}
	assert_int_equal(bad, 0);
}

// A format change asks for a recompile once, on a worker thread, and the plan keeps running meanwhile.
static void test_format_change_requests_recompile(void**)
{
	std::atomic<int>         calls{0};
	std::atomic<bool>        on_caller{false};
	const std::thread::id    caller = std::this_thread::get_id();
	executor::options        opts;
	opts.recompile_needed = [&] {
		++calls;
		if (std::this_thread::get_id() == caller) {
			on_caller = true;
		}
	};
	fixture f(std::move(opts));
	auto    src = f.node(reporter_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.compile_now();
	for (int k = 0; k <= 10; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_true(wait_for([&] { return calls.load() >= 1; }));
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	assert_int_equal(calls.load(), 1);
	assert_false(on_caller.load());
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 11);
	for (int k = 0; k <= 10; ++k) {
		assert_int_equal(rec[static_cast<std::size_t>(k)].second, k + 1);
	}

	// A new plan that still reports asks again, once.
	f.compile_now();
	f.exec->tick(snk, at(11));
	f.exec->tick(snk, at(12));
	assert_true(wait_for([&] { return calls.load() >= 2; }));
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	assert_int_equal(calls.load(), 2);
}

// A throw from recompile_needed is caught (and logged); the executor keeps working.
static void test_recompile_needed_throw_caught(void**)
{
	std::atomic<int>  calls{0};
	executor::options opts;
	opts.recompile_needed = [&] {
		++calls;
		throw std::runtime_error("frontend failed");
	};
	fixture f(std::move(opts));
	auto    src = f.node(reporter_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.compile_now();
	for (int k = 0; k <= 4; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_true(wait_for([&] { return calls.load() >= 1; }));
	f.compile_now();
	f.exec->tick(snk, at(5));
	assert_true(wait_for([&] { return calls.load() >= 2; }));
	assert_int_equal(f.recorded().size(), 6);
}

// After stop() there are no workers: a format change is not reported (and nothing hangs).
static void test_format_change_after_stop(void**)
{
	std::atomic<int>  calls{0};
	executor::options opts;
	opts.recompile_needed = [&] { ++calls; };
	fixture f(std::move(opts));
	auto    src = f.node(reporter_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.compile_now();
	f.exec->stop();
	for (int k = 0; k <= 4; ++k) {
		f.exec->tick(snk, at(k));
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	assert_int_equal(calls.load(), 0);
	assert_int_equal(f.recorded().size(), 5);
}

// Two threads set plans at once while a third ticks: the plan and the nodes' instances stay consistent.
static void test_concurrent_set_plan(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    add = f.node(add_id, fixture::with_int("add", 1));
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {snk, "in"});
	auto p1 = compile(*f.g->snapshot(), f.c->registry(), *f.store);
	f.g->set_settings(add, fixture::with_int("add", 2));
	auto p2 = compile(*f.g->snapshot(), f.c->registry(), *f.store);
	f.exec->set_plan(p1);

	std::atomic<bool> done{false};
	std::thread       ticker([&] {
		for (int k = 0; !done; ++k) {
			f.exec->tick(snk, at(k));
		}
	});
	std::thread a([&] {
		for (int i = 0; i < 300; ++i) {
			f.exec->set_plan(p1);
		}
	});
	std::thread b([&] {
		for (int i = 0; i < 300; ++i) {
			f.exec->set_plan(p2);
		}
	});
	a.join();
	b.join();
	done = true;
	ticker.join();

	auto rec = f.recorded();
	assert_true(!rec.empty());
	int bad = 0;
	for (std::size_t k = 0; k < rec.size(); ++k) {
		int added = rec[k].second - (static_cast<int>(k) + 1);
		if (added != 1 && added != 2) {
			++bad;
		}
	}
	assert_int_equal(bad, 0);

	// Each plan's ticks run with that plan's settings, whichever plan was compiled last.
	auto next = static_cast<int>(rec.size());
	for (auto [p, added] : {std::pair{p1, 1}, std::pair{p2, 2}, std::pair{p1, 1}}) {
		f.exec->set_plan(p);
		f.exec->tick(snk, at(next));
		++next;
		assert_int_equal(f.recorded().back().second, next + added);
	}
}

// The last reference to the executor may go away on one of its own workers (here in recompile_needed): that worker
// deletes it once it is back from the call.
static void test_last_release_on_worker(void**)
{
	auto              holder   = std::make_shared<ref<executor>>();
	auto              go       = std::make_shared<std::latch>(1);
	auto              released = std::make_shared<std::atomic<bool>>(false);
	// Freed with the executor's options, so when the executor is deleted; records the thread that did it.
	auto                 deleted_on = std::make_shared<std::atomic<std::thread::id>>();
	std::shared_ptr<int> token(new int(0), [deleted_on](int* p) {
		*deleted_on = std::this_thread::get_id();
		delete p;
	});
	std::weak_ptr<int> alive = token;
	executor::options  opts;
	opts.recompile_needed = [holder, go, released, token = std::move(token)] {
		go->wait();
		ref<executor> last = std::move(*holder);
		last               = {};
		*released          = true;
	};
	fixture f(std::move(opts));
	auto    src = f.node(reporter_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.compile_now();
	for (int k = 0; k <= 4; ++k) {
		f.exec->tick(snk, at(k));
	}
	*holder = f.exec;
	knurbs::weak<executor> watch(f.exec);
	f.exec = {};
	assert_false(watch.expired());
	assert_false(alive.expired());
	go->count_down();
	assert_true(wait_for([&] { return released->load(); }));
	assert_true(watch.expired());
	assert_true(wait_for([&] { return alive.expired(); }));
	assert_true(deleted_on->load() != std::thread::id());
	assert_true(deleted_on->load() != std::this_thread::get_id());
	f.c->destruction_queue()->flush();
}

// stop() called on a worker does not join that worker.
static void test_stop_on_worker(void**)
{
	auto              holder  = std::make_shared<knurbs::weak<executor>>();
	auto              stopped = std::make_shared<std::atomic<bool>>(false);
	executor::options opts;
	opts.recompile_needed = [holder, stopped] {
		if (auto e = holder->lock()) {
			e->stop();
		}
		*stopped = true;
	};
	fixture f(std::move(opts));
	*holder  = knurbs::weak<executor>(f.exec);
	auto src = f.node(reporter_id);
	auto snk = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.compile_now();
	for (int k = 0; k <= 4; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_true(wait_for([&] { return stopped->load(); }));
	// Ticks still work, on the calling thread.
	f.exec->tick(snk, at(5));
	assert_int_equal(f.recorded().size(), 6);
	f.exec = {};
}

// Once the core's destruction queue is stopped, set_plan retires instances on the calling thread, but not while it holds
// its own lock: the deactivate() it calls may set a plan from another thread.
static void test_retire_inline_outside_plan_lock(void**)
{
	fixture f;
	auto    src  = f.node(source_id);
	auto    snk  = f.sink();
	auto    gone = f.node(tracked_id);
	auto    snk2 = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.g->connect({gone, "out"}, {snk2, "in"});
	f.compile_now();
	f.exec->tick(snk, at(0));
	f.exec->tick(snk2, at(0));

	f.g->remove_node(snk2);
	f.g->remove_node(gone);
	auto next = compile(*f.g->snapshot(), f.c->registry(), *f.store);

	auto&             life = *f.type<tracked>(tracked_id).life;
	std::atomic<bool> other_done{false};
	std::atomic<bool> other_in_time{false};
	std::thread       other;
	life.on_deactivate = [&] {
		other = std::thread([&] {
			f.exec->set_plan(next);
			other_done = true;
		});
		other_in_time = wait_for([&] { return other_done.load(); }, std::chrono::milliseconds(2000));
	};
	f.c->destruction_queue()->stop();
	f.exec->set_plan(next);
	if (other.joinable()) {
		other.join();
	}
	assert_int_equal(life.deactivated.load(), 1);
	assert_true(other_in_time.load());
	f.exec->tick(snk, at(1));
}

// A tick does not wait for the destruction queue: the instance that replaced an activated one activates and runs while
// the queue is busy; the replaced one is deactivated once the queue gets to it.
static void test_tick_does_not_wait_for_queue(void**)
{
	fixture               f;
	constexpr const char* id  = "com.example.tracked-r";
	auto                  old = knurbs::make<tracked>(id);
	old->life->queue          = f.c->destruction_queue();
	f.c->registry().add(old, "m1");
	auto src = f.node(id);
	auto snk = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.compile_now();
	f.exec->tick(snk, at(0));

	f.c->registry().remove_module("m1");
	auto fresh         = knurbs::make<tracked>(id);
	fresh->life->queue = f.c->destruction_queue();
	f.c->registry().add(fresh, "m2");
	auto hold = std::make_shared<std::latch>(1);
	f.c->destruction_queue()->post([hold] { hold->wait(); });
	f.compile_now();

	std::atomic<bool> ticked{false};
	std::thread       ticking([&] {
		f.exec->tick(snk, at(1));
		ticked = true;
	});
	bool in_time = wait_for([&] { return ticked.load(); }, std::chrono::milliseconds(2000));
	hold->count_down();
	ticking.join();
	assert_true(in_time);
	assert_int_equal(fresh->stats->activate.load(), 1);
	assert_true(f.settle([&] { return old->life->deactivated.load() == 1; }));
	assert_int_equal(fresh->life->deactivated.load(), 0);
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 2);
	assert_int_equal(rec[1].second, 1);
}

// The destruction queue does not wait for a process of a retired instance: the process that ends last deactivates it
// (on the queue).
static void test_retire_does_not_block_queue(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    w   = f.node(wait_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {w, "in"});
	f.g->connect({w, "out"}, {snk, "in"});
	auto snk2 = f.sink();
	auto src2 = f.node(source_id);
	f.g->connect({src2, "out"}, {snk2, "in"});
	f.compile_now();

	auto&       wait_type = f.type<fake_wait>(wait_id);
	std::thread blocked([&] { f.exec->tick(snk, at(0)); });
	assert_true(wait_for([&] { return wait_type.stats->process.load() == 1; }));
	f.g->remove_node(snk);
	f.g->remove_node(w);
	f.compile_now();

	std::atomic<bool> flushed{false};
	std::thread       flushing([&] {
		f.c->destruction_queue()->flush();
		flushed = true;
	});
	bool in_time = wait_for([&] { return flushed.load(); }, std::chrono::milliseconds(2000));
	assert_int_equal(wait_type.stats->deactivate.load(), 0);
	wait_type.gate->count_down();
	blocked.join();
	flushing.join();
	assert_true(in_time);
	assert_true(f.settle([&] { return wait_type.stats->deactivate.load() == 1; }));
}

// The last reference to a plan may be dropped anywhere (here by the test): its instances are still released on the
// destruction queue.
static void test_plan_released_on_queue(void**)
{
	fixture f;
	auto    gone = f.node(tracked_id);
	auto    snk  = f.sink();
	f.g->connect({gone, "out"}, {snk, "in"});
	auto first = compile(*f.g->snapshot(), f.c->registry(), *f.store);
	f.g->remove_node(snk);
	f.g->remove_node(gone);
	auto second = compile(*f.g->snapshot(), f.c->registry(), *f.store); // the store forgets the instance

	auto& life = *f.type<tracked>(tracked_id).life;
	first      = {};
	assert_true(f.settle([&] { return life.destroyed.load() == 1; }));
	assert_int_equal(life.destroyed_on_queue.load(), 1);
	assert_int_equal(life.deactivated.load(), 0); // it was never activated
}

// An instance that is still activated when its last holder lets go (here the executor went away first) gets
// deactivate(), on the destruction queue, before it is released there.
static void test_active_instance_released_on_queue(void**)
{
	fixture f;
	auto    gone = f.node(tracked_id);
	auto    snk  = f.sink();
	f.g->connect({gone, "out"}, {snk, "in"});
	auto first = f.compile_now();
	f.exec->tick(snk, at(0));
	f.exec = {};
	f.g->remove_node(snk);
	f.g->remove_node(gone);
	compile(*f.g->snapshot(), f.c->registry(), *f.store);
	f.c->destruction_queue()->flush(); // the executor's plan

	auto& life = *f.type<tracked>(tracked_id).life;
	assert_int_equal(life.destroyed.load(), 0);
	first = {};
	assert_true(f.settle([&] { return life.destroyed.load() == 1; }));
	assert_int_equal(life.destroyed_on_queue.load(), 1);
	assert_int_equal(life.deactivated.load(), 1);
	assert_int_equal(life.deactivated_on_queue.load(), 1);
}

// A node's state is also forgotten when the last plan that ran it is released later than its swap (here by a tick that
// was still running it).
static void test_node_state_pruned_after_tick(void**)
{
	fixture f;
	auto    src  = f.node(source_id);
	auto    w    = f.node(wait_id);
	auto    snk  = f.sink();
	auto    gone = f.node(tracked_id);
	auto    snk2 = f.sink();
	f.g->connect({src, "out"}, {w, "in"});
	f.g->connect({w, "out"}, {snk, "in"});
	f.g->connect({gone, "out"}, {snk2, "in"});
	f.compile_now();
	f.exec->tick(snk2, at(0));
	auto known = [&](node_id n) {
		auto list = f.exec->timings();
		return std::ranges::any_of(list, [&](const executor::node_timing& t) { return t.node == n; });
	};
	assert_true(known(gone));

	auto&       wait_type = f.type<fake_wait>(wait_id);
	std::thread blocked([&] { f.exec->tick(snk, at(0)); }); // holds the first plan
	assert_true(wait_for([&] { return wait_type.stats->process.load() == 1; }));
	f.g->remove_node(snk2);
	f.g->remove_node(gone);
	f.compile_now();
	f.c->destruction_queue()->flush();
	assert_true(known(gone)); // the running tick's plan still has it

	wait_type.gate->count_down();
	blocked.join();
	assert_true(f.settle([&] { return !known(gone) && !known(snk2); }));
	assert_true(known(src));
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_swap_at_tick_boundary),
		cmocka_unit_test(test_update_excludes_process),
		cmocka_unit_test(test_state_carried_over),
		cmocka_unit_test(test_removed_node_released_off_tick),
		cmocka_unit_test(test_set_plan_does_not_block),
		cmocka_unit_test(test_retire_does_not_wait_for_new_instance),
		cmocka_unit_test(test_cached_result_follows_settings),
		cmocka_unit_test(test_node_state_pruned),
		cmocka_unit_test(test_node_state_pruned_after_tick),
		cmocka_unit_test(test_swap_stress),
		cmocka_unit_test(test_format_change_requests_recompile),
		cmocka_unit_test(test_recompile_needed_throw_caught),
		cmocka_unit_test(test_format_change_after_stop),
		cmocka_unit_test(test_concurrent_set_plan),
		cmocka_unit_test(test_last_release_on_worker),
		cmocka_unit_test(test_stop_on_worker),
		cmocka_unit_test(test_retire_inline_outside_plan_lock),
		cmocka_unit_test(test_tick_does_not_wait_for_queue),
		cmocka_unit_test(test_retire_does_not_block_queue),
		cmocka_unit_test(test_plan_released_on_queue),
		cmocka_unit_test(test_active_instance_released_on_queue),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
