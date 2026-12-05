#include <algorithm>
#include <barrier>
#include <chrono>
#include <cstdint>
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

#include "graph-fakes.hpp"
#include "graph-repeat-helpers.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::data;
using knurbs::ref;
using namespace knurbs::graph;
using namespace repeat_helpers;

namespace {

	constexpr const char* source_id         = "com.example.fake.source";
	constexpr const char* add_id            = "com.example.fake.add";
	constexpr const char* mix_id            = "com.example.fake.mix";
	constexpr const char* sink_id           = "com.example.fake.sink";
	constexpr const char* throw_id          = "com.example.fake.throw";
	constexpr const char* wait_id           = "com.example.fake.wait";
	constexpr const char* previous_frame_id = "com.xaymar.knurbs.graph.previous-frame";
	constexpr const char* repeat_id         = "com.xaymar.knurbs.graph.repeat";
	constexpr const char* index_id          = "com.xaymar.knurbs.graph.index";
	constexpr const char* value_id          = "com.example.value";
	constexpr const char* gpu_record_id     = "com.example.gpu-record";
	constexpr const char* slot_reader_id    = "com.example.slot-reader";
	constexpr const char* hold_id           = "com.example.hold";

	// A video-cpu output `out` with the payload of the setting `value` (default 0) on every tick.
	class value_source final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			int value_ = 0;

			public:
			using fake_instance::fake_instance;
			void update(const data& settings) override
			{
				fake_instance::update(settings);
				value_ = static_cast<int>(fakes_detail::int_or(settings, "value", 0));
			}
			format_map output_formats(const format_map&, const data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			value_map process(process_context&) override
			{
				++stats_->process;
				return {{"out", make_value(value_, "video-cpu")}};
			}
		};

		public:
		value_source() : fake_type(value_id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats);
			inst->update(settings);
			return inst;
		}
	};

	// (repeat-iteration or -1, payload) pairs recorded by gpu_record.
	struct iteration_record {
		std::mutex                       lock;
		std::vector<std::pair<int, int>> entries;
	};

	// A 60 fps clock root with a video-gpu input `in` that records its payload and its repeat iteration.
	class gpu_record final : public fakes_detail::fake_type {
		class instance final : public node_instance {
			std::shared_ptr<iteration_record> record_;
			int                               iteration_ = -1;

			public:
			instance(std::shared_ptr<iteration_record> r, const data& settings)
				: record_(std::move(r)), iteration_(static_cast<int>(fakes_detail::int_or(settings, "repeat-iteration", -1)))
			{}
			format_map output_formats(const format_map&, const data&) override
			{
				return {};
			}
			value_map process(process_context& ctx) override
			{
				std::lock_guard guard(record_->lock);
				record_->entries.emplace_back(iteration_, fakes_detail::payload_of(ctx.inputs(), "in"));
				return {};
			}
		};

		public:
		std::shared_ptr<iteration_record> record = std::make_shared<iteration_record>();

		gpu_record() : fake_type(gpu_record_id, fakes_detail::pipeline_id) {}
		node_flags flags() const noexcept override
		{
			return node_flags::clock_root;
		}
		std::optional<rate> clock_rate(const data&) const override
		{
			return rate{60, 1};
		}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({fakes_detail::port("in", "video-gpu")}, {})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			return knurbs::make<instance>(record, settings);
		}
	};

	// A variadic group `in` of video-cpu inputs; outputs the setting `gain` of slot 1 as its payload.
	class slot_reader final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			public:
			using fake_instance::fake_instance;
			format_map output_formats(const format_map&, const data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			value_map process(process_context& ctx) override
			{
				++stats_->process;
				return {{"out", make_value(static_cast<int>(ctx.slot_settings("in", 1).get_int("gain")), "video-cpu")}};
			}
		};

		public:
		slot_reader() : fake_type(slot_reader_id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			port_group g;
			g.name   = "in";
			g.count  = arity::variadic;
			g.inputs = {fakes_detail::port("in", "video-cpu")};
			return {{g, fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats);
			inst->update(settings);
			return inst;
		}
	};

	// Breaks cycles: passes its input `in` on to `out`, which the executor makes the previous frame's.
	class hold final : public fakes_detail::fake_type {
		class instance final : public node_instance {
			public:
			format_map output_formats(const format_map& inputs, const data&) override
			{
				auto it = inputs.find("in");
				return it == inputs.end() ? format_map{} : format_map{{"out", it->second}};
			}
			value_map process(process_context& ctx) override
			{
				auto it = ctx.inputs().find("in");
				return it == ctx.inputs().end() ? value_map{} : value_map{{"out", it->second}};
			}
		};

		public:
		hold() : fake_type(hold_id, fakes_detail::pipeline_id) {}
		node_flags flags() const noexcept override
		{
			return node_flags::breaks_cycles;
		}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data&) const override
		{
			return knurbs::make<instance>();
		}
	};


	constexpr const char* reentrant_id = "com.example.reentrant";

	// Passes `in` on to `out`; its process() calls back into the executor (result, timings, disabled).
	class reentrant final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			std::shared_ptr<knurbs::weak<executor>> exec_;
			std::shared_ptr<std::atomic<int>>       calls_;

			public:
			instance(std::shared_ptr<fake_stats> s, std::shared_ptr<knurbs::weak<executor>> e, std::shared_ptr<std::atomic<int>> c)
				: fake_instance(std::move(s)), exec_(std::move(e)), calls_(std::move(c))
			{}
			format_map output_formats(const format_map&, const data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			value_map process(process_context& ctx) override
			{
				if (auto e = exec_->lock()) {
					(void)e->result({node_id(), "out"}, ctx.time());
					(void)e->timings();
					(void)e->disabled();
					++*calls_;
				}
				return {{"out", make_value(fakes_detail::payload_of(ctx.inputs(), "in"), "video-cpu")}};
			}
		};

		public:
		std::shared_ptr<knurbs::weak<executor>> exec  = std::make_shared<knurbs::weak<executor>>();
		std::shared_ptr<std::atomic<int>>       calls = std::make_shared<std::atomic<int>>(0);

		reentrant() : fake_type(reentrant_id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats, exec, calls);
			inst->update(settings);
			return inst;
		}
	};

	struct fixture {
		ref<core>           c = core::create(core::options{"config", "cache"});
		ref<graph>          g;
		ref<instance_store> store = instance_store::create();
		ref<executor>       exec;

		fixture()
		{
			register_fakes(*c);
			c->registry().add(knurbs::make<value_source>());
			c->registry().add(knurbs::make<gpu_record>());
			c->registry().add(knurbs::make<slot_reader>());
			g    = graph::create(c, fakes_detail::pipeline_id);
			exec = executor::create(c, store, {});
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

	int payload(const value& v)
	{
		auto* p = dynamic_cast<fake_payload*>(v.payload.get());
		return p ? p->value : -1;
	}

} // namespace

static void test_tick_runs_chain(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    add = f.with_int(add_id, "add", 5);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {snk, "in"});
	f.compile_now();

	f.exec->tick(snk, 0);
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 1);
	assert_int_equal(rec[0].first, 0);
	assert_int_equal(rec[0].second, 1 + 5);
}

static void test_tick_errors(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	// No plan yet.
	KNURBS_ASSERT_THROWS(f.exec->tick(snk, 0), knurbs::error::invalid_argument);
	f.compile_now();
	// Not a root.
	KNURBS_ASSERT_THROWS(f.exec->tick(src, 0), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(executor::create({}, f.store, {}), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(executor::create(f.c, {}, {}), knurbs::error::invalid_argument);
}

static void test_fan_out_runs_once(void**)
{
	fixture f;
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

	f.exec->tick(snk, 0);
	assert_int_equal(f.runs(source_id), 1);
	assert_int_equal(f.runs(add_id), 2);
	assert_int_equal(f.recorded().at(0).second, (1 + 1) + (1 + 2));
}

static void test_two_roots_same_time_once(void**)
{
	fixture f;
	auto    src  = f.node(source_id);
	auto    fast = f.sink(60);
	auto    slow = f.sink(30);
	f.g->connect({src, "out"}, {fast, "in"});
	f.g->connect({src, "out"}, {slow, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 20; ++k) {
		f.exec->tick(fast, at(60, k));
		if (k % 2 == 0) {
			assert_int_equal(at(30, k / 2), at(60, k));
			f.exec->tick(slow, at(30, k / 2));
		}
	}
	assert_int_equal(f.runs(source_id), 20);
	assert_int_equal(f.runs(sink_id), 30);
}

static void test_uneven_rates_get_own_runs(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    a   = f.sink(60);
	auto    b   = f.sink(50);
	f.g->connect({src, "out"}, {a, "in"});
	f.g->connect({src, "out"}, {b, "in"});
	f.compile_now();

	std::vector<std::pair<timestamp, node_id>> ticks;
	for (std::int64_t k = 0; k < 60; ++k) {
		ticks.emplace_back(at(60, k), a);
	}
	for (std::int64_t k = 0; k < 50; ++k) {
		ticks.emplace_back(at(50, k), b);
	}
	std::ranges::sort(ticks);
	std::set<timestamp> distinct;
	for (auto& [t, root] : ticks) {
		distinct.insert(t);
		f.exec->tick(root, t);
	}
	// 60 and 50 per second share every 10th tick: 110 - 10.
	assert_int_equal(distinct.size(), 100);
	assert_int_equal(f.runs(source_id), static_cast<int>(distinct.size()));
}

static void test_concurrent_roots_same_time(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    a   = f.sink(60);
	auto    b   = f.sink(60);
	f.g->connect({src, "out"}, {a, "in"});
	f.g->connect({src, "out"}, {b, "in"});
	f.compile_now();

	// The barrier keeps the threads on the same time, so that both ask for it at once (and neither runs further ahead
	// than the cached history).
	constexpr int count = 1000;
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
	assert_int_equal(f.runs(sink_id), 2 * count);
	// Both sinks saw the same source payload at every time.
	auto rec = f.recorded();
	std::ranges::sort(rec);
	for (std::size_t i = 0; i < rec.size(); i += 2) {
		assert_true(rec[i] == rec[i + 1]);
	}
}

static void test_previous_frame_feedback(void**)
{
	fixture f;
	auto    src = f.node(value_id); // payload 0
	auto    mix = f.node(mix_id);
	auto    add = f.with_int(add_id, "add", 1);
	auto    pfs = data::create();
	pfs->set_string("type", "video-cpu");
	auto prev = f.node(previous_frame_id, pfs);
	auto snk  = f.sink();
	f.g->connect({src, "out"}, {mix, "in.0"});
	f.g->connect({prev, "out"}, {mix, "in.1"});
	f.g->connect({mix, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {prev, "in"});
	f.g->connect({add, "out"}, {snk, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 10; ++k) {
		f.exec->tick(snk, at(60, k));
	}
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 10);
	for (int k = 0; k < 10; ++k) {
		assert_int_equal(rec[k].second, k + 1);
	}
	assert_int_equal(payload(f.exec->result({prev, "out"}, at(60, 9))), 9);
}

static void test_previous_frame_first_tick_fallback(void**)
{
	fixture f;
	auto    src = f.node(value_id);
	auto    add = f.with_int(add_id, "add", 1);
	auto    pfs = data::create();
	pfs->set_string("type", "video-cpu");
	auto prev = f.node(previous_frame_id, pfs);
	auto snk  = f.sink();
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {prev, "in"});
	f.g->connect({prev, "out"}, {snk, "in"});
	f.compile_now();

	f.exec->tick(snk, at(60, 0));
	assert_null(f.exec->result({prev, "out"}, at(60, 0)).payload.get());
	f.exec->tick(snk, at(60, 1));
	assert_int_equal(payload(f.exec->result({prev, "out"}, at(60, 1))), 1);
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 2);
	assert_int_equal(rec[0].second, 0);
	assert_int_equal(rec[1].second, 1);
}

// Any node that breaks cycles sees its inputs from the previous evaluation; a recreated instance starts over.
static void test_breaker_recreated_starts_over(void**)
{
	fixture f;
	f.c->registry().add(knurbs::make<hold>(), "test-hold");
	auto src  = f.node(source_id);
	auto held = f.node(hold_id);
	auto snk  = f.sink();
	f.g->connect({src, "out"}, {held, "in"});
	f.g->connect({held, "out"}, {snk, "in"});
	f.compile_now();
	for (std::int64_t k = 0; k < 3; ++k) {
		f.exec->tick(snk, at(60, k));
	}

	// A replaced type recreates the instance of the same node.
	f.c->registry().remove_module("test-hold");
	f.c->registry().add(knurbs::make<hold>(), "test-hold");
	f.compile_now();
	for (std::int64_t k = 3; k < 5; ++k) {
		f.exec->tick(snk, at(60, k));
	}

	auto rec = f.recorded();
	assert_int_equal(rec.size(), 5);
	std::vector<int> seen;
	for (auto& [t, v] : rec) {
		seen.push_back(v);
	}
	assert_true(seen == std::vector<int>({0, 1, 2, 0, 4}));
}

// A recompile that changes what feeds a previous-frame node (here the format of its producer) starts it over: its
// first tick on the new plan gives the fallback. An edit elsewhere keeps its trail.
static void test_previous_frame_recompile(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    pfs = data::create();
	pfs->set_string("type", "video-cpu");
	auto prev  = f.node(previous_frame_id, pfs);
	auto snk   = f.sink();
	auto other = f.node(source_id); // not connected
	f.g->connect({src, "out"}, {prev, "in"});
	f.g->connect({prev, "out"}, {snk, "in"});
	f.compile_now();
	for (std::int64_t k = 0; k < 3; ++k) {
		f.exec->tick(snk, at(60, k));
	}
	assert_int_equal(payload(f.exec->result({prev, "out"}, at(60, 2))), 2); // the source counts its runs from 1

	// An unrelated edit: the trail continues.
	auto os = data::create();
	os->set_string("format", "hdr");
	f.g->set_settings(other, os);
	f.compile_now();
	f.exec->tick(snk, at(60, 3));
	assert_int_equal(payload(f.exec->result({prev, "out"}, at(60, 3))), 3);

	// The producer's format changes: the first tick of the new plan gives the fallback.
	auto ss = data::create();
	ss->set_string("format", "hdr");
	f.g->set_settings(src, ss);
	f.compile_now();
	f.exec->tick(snk, at(60, 4));
	assert_null(f.exec->result({prev, "out"}, at(60, 4)).payload.get());
	f.exec->tick(snk, at(60, 5));
	assert_int_equal(payload(f.exec->result({prev, "out"}, at(60, 5))), 5);
}

static void test_timings(void**)
{
	fixture f;
	auto    src    = f.node(source_id);
	auto    wait   = f.node(wait_id);
	auto    snk    = f.sink();
	auto    unused = f.node(source_id);
	f.g->connect({src, "out"}, {wait, "in"});
	f.g->connect({wait, "out"}, {snk, "in"});
	f.compile_now();

	// The node itself takes at least 5 ms, so the bound below does not depend on when another thread runs.
	auto& wait_type = f.type<fake_wait>(wait_id);
	wait_type.gate->count_down();
	wait_type.delay_ms->store(5);
	auto start = std::chrono::steady_clock::now();
	f.exec->tick(snk, 0);
	auto elapsed = std::chrono::steady_clock::now() - start;
	wait_type.delay_ms->store(0);

	auto timings = f.exec->timings();
	assert_true(std::ranges::is_sorted(timings, {}, &executor::node_timing::node));
	auto it = std::ranges::find(timings, wait, &executor::node_timing::node);
	assert_true(it != timings.end());
	assert_int_equal(it->runs, 1);
	assert_true(it->last_ns >= 5'000'000);
	assert_true(it->last_ns <= std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
	assert_int_equal(it->average_ns, it->last_ns);
	assert_int_equal(it->max_ns, it->last_ns);
	assert_true(std::ranges::find(timings, src, &executor::node_timing::node) != timings.end());
	assert_true(std::ranges::find(timings, unused, &executor::node_timing::node) == timings.end());

	// The average moves by 1/16 of the difference.
	f.exec->tick(snk, at(60, 1));
	timings = f.exec->timings();
	it      = std::ranges::find(timings, wait, &executor::node_timing::node);
	assert_int_equal(it->runs, 2);
	auto first = it->max_ns;
	assert_true(it->last_ns < first);
	assert_int_equal(it->average_ns, first + (it->last_ns - first) / 16);
}

static void test_result_history(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {snk, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 5; ++k) {
		f.exec->tick(snk, at(60, k));
	}
	for (std::int64_t k = 1; k < 5; ++k) {
		assert_int_equal(payload(f.exec->result({src, "out"}, at(60, k))), k + 1);
	}
	assert_null(f.exec->result({src, "out"}, at(60, 0)).payload.get());
	assert_null(f.exec->result({src, "out"}, at(60, 5)).payload.get());
	assert_null(f.exec->result({src, "missing"}, at(60, 4)).payload.get());
	assert_null(f.exec->result({snk, "out"}, at(60, 4)).payload.get());
}

static void test_throwing_node_keeps_ticking(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    thr = f.with_int(throw_id, "add", 0);
	auto    snk = f.sink();
	auto    s   = data::create();
	s->set_bool("throw", true);
	f.g->set_settings(thr, s);
	f.g->connect({src, "out"}, {thr, "in"});
	f.g->connect({thr, "out"}, {snk, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 3; ++k) {
		f.exec->tick(snk, at(60, k));
	}
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 3);
	for (auto& [t, v] : rec) {
		assert_int_equal(v, 0); // the fallback value
	}
	// Disabled after the first throw.
	assert_int_equal(f.runs(throw_id), 1);
	assert_null(f.exec->result({thr, "out"}, at(60, 0)).payload.get());
}

static void test_slot_settings_from_plan(void**)
{
	fixture f;
	auto    src    = f.node(source_id);
	auto    reader = f.node(slot_reader_id);
	auto    snk    = f.sink();
	f.g->connect({src, "out"}, {reader, "in.0"});
	f.g->connect({src, "out"}, {reader, "in.1"});
	auto gain = data::create();
	gain->set_int("gain", 7);
	f.g->set_slot_settings(reader, "in", 1, gain);
	f.g->connect({reader, "out"}, {snk, "in"});
	f.compile_now();

	f.exec->tick(snk, 0);
	assert_int_equal(f.recorded().at(0).second, 7);
}

// --- repeat groups, by value ---

static void test_repeat_carried_chain_value(void**)
{
	fixture f;
	auto    add_settings = data::create();
	add_settings->set_int("add", 1);
	auto add = pass_node(add_id, add_settings);
	auto src = f.with_int(value_id, "value", 10);
	auto rep = f.node(repeat_id, carried_chain(add, 4).settings());
	auto snk = f.sink();
	f.g->connect({src, "out"}, {rep, "v"});
	f.g->connect({rep, "v"}, {snk, "in"});
	f.compile_now();

	f.exec->tick(snk, 0);
	assert_int_equal(f.recorded().at(0).second, 14);
	assert_int_equal(f.runs(add_id), 4);
}

static void test_repeat_collect_and_index_values(void**)
{
	fixture f;
	auto    add_settings = data::create();
	add_settings->set_int("add", 1);
	auto add    = pass_node(add_id, add_settings);
	auto def    = carried_chain(add, 4);
	def.collect = {{"levels", add.out().id, "video-cpu"}};

	auto idx_settings = data::create();
	idx_settings->set_string("mode", "absolute");
	idx_settings->set_int("index", 0);
	// The items are video-cpu frames: so is the index node's output, into a video-cpu sink.
	auto src = f.with_int(value_id, "value", 10);
	auto rep = f.node(repeat_id, def.settings());
	auto idx = f.node(index_id, idx_settings);
	auto rec = f.sink();
	f.g->connect({src, "out"}, {rep, "v"});
	f.g->connect({rep, "levels"}, {idx, "list"});
	f.g->connect({idx, "out"}, {rec, "in"});
	f.compile_now();

	f.exec->tick(rec, 0);
	// The collected list holds the carried value after every iteration.
	auto  collect = uuid::derive(rep, "collect/" + add.out().id.to_string());
	auto  list    = f.exec->result({collect, "out"}, 0);
	auto* items   = dynamic_cast<value_list*>(list.payload.get());
	assert_non_null(items);
	assert_int_equal(items->size(), 4);
	for (std::size_t i = 0; i < 4; ++i) {
		assert_int_equal(payload(items->at(i)), 11 + static_cast<int>(i));
	}
	auto r = f.recorded();
	assert_int_equal(r.size(), 1);
	assert_int_equal(r[0].second, 11);
}

// The bloom pattern: the second repeat group picks the collected levels back in reverse.
static void test_repeat_reverse_iteration_values(void**)
{
	fixture f;
	auto    add_settings = data::create();
	add_settings->set_int("add", 1);
	auto add     = pass_node(add_id, add_settings);
	auto down    = carried_chain(add, 4);
	down.collect = {{"levels", add.out().id, "video-cpu"}};

	auto idx_settings = data::create();
	idx_settings->set_string("mode", "reverse-iteration");
	inner_node idx{uuid::generate(), index_id, idx_settings, {{uuid::generate(), "list", false}, {uuid::generate(), "out", true}}};
	inner_node rec{uuid::generate(), gpu_record_id, data::create(), {{uuid::generate(), "in", false}}};
	repeat_def up;
	up.count  = 4;
	up.graph  = graph_data({idx, rec}, {{idx.out().id, rec.in().id}});
	up.inputs = {{"list", idx.in("list").id, "video-list"}};

	auto src    = f.with_int(value_id, "value", 10);
	auto first  = f.node(repeat_id, down.settings());
	auto second = f.node(repeat_id, up.settings());
	f.g->connect({src, "out"}, {first, "v"});
	f.g->connect({first, "levels"}, {second, "list"});
	auto p = f.compile_now();
	assert_int_equal(p->roots().size(), 4);

	for (int i = 0; i < 4; ++i) {
		f.exec->tick(expanded(second, i, rec.id), 0);
	}
	auto& r = *f.type<gpu_record>(gpu_record_id).record;
	assert_int_equal(r.entries.size(), 4);
	for (int i = 0; i < 4; ++i) {
		assert_int_equal(r.entries[i].first, i);
		assert_int_equal(r.entries[i].second, 14 - i);
	}
	// The first group ran once for the four roots.
	assert_int_equal(f.runs(add_id), 4);
}

// A node may ask the executor about results, timings and failures from its process() (it holds no executor lock
// while plugin code runs).
static void test_process_calls_back_into_executor(void**)
{
	fixture f;
	auto    type = knurbs::make<reentrant>();
	f.c->registry().add(type);
	*type->exec = knurbs::weak<executor>(f.exec);
	auto src    = f.node(source_id);
	auto a      = f.node(reentrant_id);
	auto b      = f.node(reentrant_id);
	auto mix    = f.node(mix_id);
	auto snk    = f.sink();
	f.g->connect({src, "out"}, {a, "in"});
	f.g->connect({src, "out"}, {b, "in"});
	f.g->connect({a, "out"}, {mix, "in.0"});
	f.g->connect({b, "out"}, {mix, "in.1"});
	f.g->connect({mix, "out"}, {snk, "in"});
	f.compile_now();
	for (std::int64_t k = 0; k < 20; ++k) {
		f.exec->tick(snk, at(60, k));
	}
	assert_int_equal(type->calls->load(), 40);
	assert_int_equal(f.recorded().size(), 20);
}

// What set_plan logs (a keep-active that is not a bool) is logged after its locks are gone: here the log sink sets a
// plan itself.
static void test_set_plan_logs_outside_locks(void**)
{
	struct shared {
		std::atomic<bool>  armed{false};
		std::atomic<bool>  nested{false};
		ref<executor>      exec;
		ref<plan>          p;
	};
	auto            state = std::make_shared<shared>();
	core::options   o{"config", "cache"};
	o.sink = [state](knurbs::log::level, std::string_view text) noexcept {
		if (state->armed.load() && text.find("keep-active") != std::string_view::npos && !state->nested.exchange(true)) {
			try {
				state->exec->set_plan(state->p);
			} catch (...) {
			}
		}
	};
	auto c = core::create(std::move(o));
	register_fakes(*c);
	auto store = instance_store::create();
	auto g     = graph::create(c, fakes_detail::pipeline_id);
	auto s     = data::create();
	s->set_int("keep-active", 1);
	auto src = g->add_node(source_id, s);
	auto snk = g->add_node(sink_id, data::create());
	g->connect({src, "out"}, {snk, "in"});
	state->exec = executor::create(c, store, {});
	state->p    = compile(*g->snapshot(), c->registry(), *store);
	state->armed.store(true);

	auto done = std::make_shared<std::atomic<bool>>(false);
	std::thread([state, done] {
		state->exec->set_plan(state->p);
		done->store(true);
	}).detach();
	auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!done->load() && std::chrono::steady_clock::now() < limit) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	if (!done->load()) {
		fail_msg("set_plan hung: it logged with a lock held");
	}
	assert_true(state->nested.load());
	state->exec->stop();
	state->exec = {};
	state->p    = {};
}

// A collect node gathers the items of the slots it has, whatever its setting `count` says.
static void test_collect_uses_its_slots(void**)
{
	fixture f;
	auto    cs = data::create();
	cs->set_int("count", 5);
	cs->set_string("type", "video-cpu");
	auto a   = f.with_int(value_id, "value", 1);
	auto b   = f.with_int(value_id, "value", 2);
	auto col = f.node("com.xaymar.knurbs.graph.collect", cs);
	auto idx = f.node(index_id);
	auto rec = f.sink();
	f.g->connect({a, "out"}, {col, "items.0"});
	f.g->connect({b, "out"}, {col, "items.1"});
	f.g->connect({col, "out"}, {idx, "list"});
	f.g->connect({idx, "out"}, {rec, "in"});
	f.compile_now();

	f.exec->tick(rec, 0);
	auto* items = dynamic_cast<value_list*>(f.exec->result({col, "out"}, 0).payload.get());
	assert_non_null(items);
	assert_int_equal(items->size(), 2);
	assert_int_equal(payload(items->at(0)), 1);
	assert_int_equal(payload(items->at(1)), 2);
}

// A chain of 100 000 nodes is prepared and run without recursing once per node. The chain is a repeat group's
// expansion: building it edit by edit would take long.
static void test_long_chain_runs(void**)
{
	fixture f;
	auto    add_settings = data::create();
	add_settings->set_int("add", 1);
	auto add = pass_node(add_id, add_settings);
	auto src = f.with_int(value_id, "value", 0);
	auto rep = f.node(repeat_id, carried_chain(add, 100'000).settings());
	auto snk = f.sink();
	f.g->connect({src, "out"}, {rep, "v"});
	f.g->connect({rep, "v"}, {snk, "in"});
	compile_options o;
	o.max_repeat_count = 100'000;
	o.max_steps        = 100'003;
	auto p             = compile(*f.g->snapshot(), f.c->registry(), *f.store, o);
	assert_true(p->disabled().empty());
	f.exec->set_plan(p);
	f.exec->tick(snk, 0);
	assert_int_equal(f.recorded().at(0).second, 100'000);
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_tick_runs_chain),
		cmocka_unit_test(test_process_calls_back_into_executor),
		cmocka_unit_test(test_set_plan_logs_outside_locks),
		cmocka_unit_test(test_tick_errors),
		cmocka_unit_test(test_fan_out_runs_once),
		cmocka_unit_test(test_two_roots_same_time_once),
		cmocka_unit_test(test_uneven_rates_get_own_runs),
		cmocka_unit_test(test_concurrent_roots_same_time),
		cmocka_unit_test(test_previous_frame_feedback),
		cmocka_unit_test(test_previous_frame_first_tick_fallback),
		cmocka_unit_test(test_previous_frame_recompile),
		cmocka_unit_test(test_breaker_recreated_starts_over),
		cmocka_unit_test(test_timings),
		cmocka_unit_test(test_result_history),
		cmocka_unit_test(test_throwing_node_keeps_ticking),
		cmocka_unit_test(test_slot_settings_from_plan),
		cmocka_unit_test(test_repeat_carried_chain_value),
		cmocka_unit_test(test_repeat_collect_and_index_values),
		cmocka_unit_test(test_collect_uses_its_slots),
		cmocka_unit_test(test_long_chain_runs),
		cmocka_unit_test(test_repeat_reverse_iteration_values),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
