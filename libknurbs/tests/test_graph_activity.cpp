#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/executor.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/log.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::data;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* source_id  = "com.example.fake.source";
	constexpr const char* add_id     = "com.example.fake.add";
	constexpr const char* switch_id  = "com.example.fake.switch";
	constexpr const char* sink_id    = "com.example.fake.sink";
	constexpr const char* throw_id   = "com.example.fake.throw";
	constexpr const char* probe_a_id = "com.example.probe-a";
	constexpr const char* probe_b_id = "com.example.probe-b";
	constexpr const char* fragile_id = "com.example.fragile";
	constexpr const char* probe_c_id = "com.example.probe-c";
	constexpr const char* spy_id     = "com.example.spy-switch";

	// The calls a probe saw, in order, as "<name>:<call>".
	struct event_log {
		std::mutex               lock;
		std::vector<std::string> entries;

		void add(std::string e)
		{
			std::lock_guard guard(lock);
			entries.push_back(std::move(e));
		}
		std::vector<std::string> all()
		{
			std::lock_guard guard(lock);
			return entries;
		}
		int count(const std::string& e)
		{
			std::lock_guard guard(lock);
			return static_cast<int>(std::ranges::count(entries, e));
		}
	};

	// Watches the order of the calls into a probe: activate() and deactivate() are slow (so that other threads get
	// in between) and nothing may overlap them or process(), and process() only runs between the two.
	struct checker {
		std::atomic<int>  in_activate{0};
		std::atomic<int>  in_deactivate{0};
		std::atomic<int>  in_process{0};
		std::atomic<bool> active{false};
		std::atomic<int>  violations{0};
		int               sleep_ms = 30;
		std::atomic<int>  process_ms{1};

		void sleep() const
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
		}
		void activate()
		{
			if (in_activate || in_deactivate || in_process || active) {
				++violations;
			}
			++in_activate;
			sleep();
			active = true;
			--in_activate;
		}
		void deactivate()
		{
			if (in_activate || in_deactivate || in_process || !active) {
				++violations;
			}
			++in_deactivate;
			sleep();
			active = false;
			--in_deactivate;
		}
		void process_begin()
		{
			if (in_activate || in_deactivate || !active) {
				++violations;
			}
			++in_process;
		}
		void process_end()
		{
			--in_process;
		}
	};

	// A source with its own ID (so that two of them can be counted apart) that records activate, process and
	// deactivate in `events`; its payload is the number of its runs. With a `checker` it also checks the order.
	class probe final : public fakes_detail::fake_type {
		class instance final : public node_instance {
			std::string                 name_;
			std::shared_ptr<event_log>  events_;
			std::shared_ptr<checker>    check_;
			std::atomic<int>            runs_{0};

			public:
			instance(std::string name, std::shared_ptr<event_log> events, std::shared_ptr<checker> check)
				: name_(std::move(name)), events_(std::move(events)), check_(std::move(check))
			{}
			format_map output_formats(const format_map&, const data&) override
			{
				return {{"out", knurbs::make<fake_format>("video-cpu", "rgba")}};
			}
			void activate() override
			{
				events_->add(name_ + ":activate");
				if (check_) {
					check_->activate();
				}
			}
			void deactivate() override
			{
				events_->add(name_ + ":deactivate");
				if (check_) {
					check_->deactivate();
				}
			}
			value_map process(process_context&) override
			{
				if (check_) {
					check_->process_begin();
				}
				events_->add(name_ + ":process");
				int n = ++runs_;
				if (check_) {
					std::this_thread::sleep_for(std::chrono::milliseconds(check_->process_ms.load()));
					check_->process_end();
				}
				return {{"out", value{knurbs::make<fake_payload>(n), knurbs::make<fake_format>("video-cpu", "rgba")}}};
			}
		};

		std::string                name_;
		std::shared_ptr<event_log> events_;
		std::shared_ptr<checker>   check_;

		public:
		probe(const char* id, std::string name, std::shared_ptr<event_log> events, std::shared_ptr<checker> check = {})
			: fake_type(id, fakes_detail::pipeline_id), name_(std::move(name)), events_(std::move(events)), check_(std::move(check))
		{}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data&) const override
		{
			return knurbs::make<instance>(name_, events_, check_);
		}
	};

	// in -> out; throws from update() when the setting `bad-update` is set, from active_inputs() when `bad-active` is,
	// and from output_formats() when `bad-formats` is. Creating it with `bad-update` set throws too.
	class fragile final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			bool bad_active_ = false;

			public:
			using fake_instance::fake_instance;
			void update(const data& settings) override
			{
				fake_instance::update(settings);
				bad_active_ = fakes_detail::bool_or(settings, "bad-active", false);
				if (fakes_detail::bool_or(settings, "bad-update", false)) {
					throw std::runtime_error("bad update");
				}
			}
			format_map output_formats(const format_map&, const data& settings) override
			{
				if (fakes_detail::bool_or(settings, "bad-formats", false)) {
					throw std::runtime_error("bad formats");
				}
				return {{"out", fmt("video-cpu", settings)}};
			}
			std::vector<std::string> active_inputs(const tick_info&) const override
			{
				if (bad_active_) {
					throw std::runtime_error("bad active inputs");
				}
				return {};
			}
			value_map process(process_context& ctx) override
			{
				++stats_->process;
				return {{"out", make_value(fakes_detail::payload_of(ctx.inputs(), "in") + 100, "video-cpu")}};
			}
		};

		public:
		fragile() : fake_type(fragile_id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats);
			inst->update(settings);
			return inst;
		}
	};

	// A switch that records the keys of the inputs it was given.
	class spy_switch final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			std::shared_ptr<std::atomic<int>> leaked_;

			public:
			instance(std::shared_ptr<fake_stats> s, std::shared_ptr<std::atomic<int>> leaked) : fake_instance(std::move(s)), leaked_(std::move(leaked)) {}
			format_map output_formats(const format_map&, const data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			std::vector<std::string> active_inputs(const tick_info&) const override
			{
				return {pick_};
			}
			value_map process(process_context& ctx) override
			{
				++stats_->process;
				// Every input but the picked one must be absent.
				for (auto& [key, v] : ctx.inputs()) {
					if (key != pick_) {
						++*leaked_;
					}
				}
				return {{"out", make_value(fakes_detail::payload_of(ctx.inputs(), pick_), "video-cpu")}};
			}
		};

		public:
		std::shared_ptr<std::atomic<int>> leaked = std::make_shared<std::atomic<int>>(0);

		spy_switch() : fake_type("com.example.spy-switch", fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single(
				{fakes_detail::port("a", "video-cpu"), fakes_detail::port("b", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats, leaked);
			inst->update(settings);
			return inst;
		}
	};

	struct fixture {
		std::vector<std::pair<knurbs::log::level, std::string>> logged;
		std::mutex                                              log_lock;
		std::shared_ptr<event_log>                              events = std::make_shared<event_log>();
		std::shared_ptr<checker>                                check  = std::make_shared<checker>();
		ref<core>                                               c;
		ref<graph>                                              g;
		ref<instance_store>                                     store = instance_store::create();
		ref<executor>                                           exec;

		fixture()
		{
			core::options o{"config", "cache"};
			o.sink = [this](knurbs::log::level l, std::string_view text) noexcept {
				std::lock_guard guard(log_lock);
				logged.emplace_back(l, std::string(text));
			};
			c = core::create(std::move(o));
			register_fakes(*c);
			c->registry().add(knurbs::make<probe>(probe_a_id, "a", events));
			c->registry().add(knurbs::make<probe>(probe_b_id, "b", events));
			c->registry().add(knurbs::make<probe>(probe_c_id, "c", events, check));
			c->registry().add(knurbs::make<spy_switch>());
			c->registry().add(knurbs::make<fragile>());
			g    = graph::create(c, fakes_detail::pipeline_id);
			exec = executor::create(c, store, {});
		}

		node_id node(const char* type, ref<data> settings = data::create())
		{
			return g->add_node(type, std::move(settings));
		}

		static ref<data> with_string(const char* key, const char* v)
		{
			auto s = data::create();
			s->set_string(key, v);
			return s;
		}

		static ref<data> with_bool(const char* key, bool v)
		{
			auto s = data::create();
			s->set_bool(key, v);
			return s;
		}

		node_id sink()
		{
			auto s = data::create();
			s->set_int("fps", 60);
			return node(sink_id, s);
		}

		ref<plan> compile_now(bool expect_clean = true)
		{
			auto p = compile(*g->snapshot(), c->registry(), *store);
			if (expect_clean) {
				assert_true(p->disabled().empty());
			}
			exec->set_plan(p);
			return p;
		}

		int runs(const char* id)
		{
			return dynamic_cast<fakes_detail::fake_type&>(*c->registry().find(id)).stats->process.load();
		}

		int stat(const char* id, std::atomic<int> fake_stats::*which)
		{
			return (dynamic_cast<fakes_detail::fake_type&>(*c->registry().find(id)).stats.get()->*which).load();
		}

		std::vector<std::pair<timestamp, int>> recorded()
		{
			auto&           r = *dynamic_cast<fake_sink&>(*c->registry().find(sink_id)).record;
			std::lock_guard guard(r.lock);
			return r.entries;
		}

		std::vector<std::string> errors()
		{
			std::lock_guard          guard(log_lock);
			std::vector<std::string> out;
			for (auto& [l, text] : logged) {
				if (l == knurbs::log::level::error) {
					out.push_back(text);
				}
			}
			return out;
		}
	};

	// The calls recorded with the prefix `prefix`, in order.
	std::vector<std::string> calls_of(event_log& log, std::string_view prefix)
	{
		std::vector<std::string> out;
		for (auto& e : log.all()) {
			if (e.starts_with(prefix)) {
				out.push_back(e);
			}
		}
		return out;
	}

	timestamp at(std::int64_t k)
	{
		return tick_time(rate{60, 1}, k);
	}

} // namespace

static void test_inactive_branch_not_run(void**)
{
	fixture f;
	auto    a   = f.node(probe_a_id);
	auto    b   = f.node(probe_b_id);
	auto    sw  = f.node(switch_id, fixture::with_string("pick", "a"));
	auto    snk = f.sink();
	f.g->connect({a, "out"}, {sw, "a"});
	f.g->connect({b, "out"}, {sw, "b"});
	f.g->connect({sw, "out"}, {snk, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 10; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_int_equal(f.events->count("a:process"), 10);
	assert_int_equal(f.events->count("b:process"), 0);
	assert_int_equal(f.events->count("b:activate"), 0);
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 10);
	assert_int_equal(rec[9].second, 10);
}

static void test_switch_activates_and_deactivates(void**)
{
	fixture f;
	auto    a   = f.node(probe_a_id);
	auto    b   = f.node(probe_b_id);
	auto    sw  = f.node(switch_id, fixture::with_string("pick", "a"));
	auto    snk = f.sink();
	f.g->connect({a, "out"}, {sw, "a"});
	f.g->connect({b, "out"}, {sw, "b"});
	f.g->connect({sw, "out"}, {snk, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 5; ++k) {
		f.exec->tick(snk, at(k));
	}
	// A activates before its first process, once.
	assert_int_equal(f.events->count("a:activate"), 1);
	assert_true(f.events->all().front() == "a:activate");

	// Switch to b with a new plan.
	f.g->set_settings(sw, fixture::with_string("pick", "b"));
	f.compile_now();
	f.exec->tick(snk, at(5));
	assert_int_equal(f.events->count("b:activate"), 1);
	auto all   = f.events->all();
	auto first = std::ranges::find(all, "b:activate");
	assert_true(first != all.end() && first + 1 != all.end() && *(first + 1) == "b:process");
	// One period without use is not enough yet.
	assert_int_equal(f.events->count("a:deactivate"), 0);

	for (std::int64_t k = 6; k < 12; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_int_equal(f.events->count("a:deactivate"), 1);
	assert_int_equal(f.events->count("b:deactivate"), 0);
	assert_int_equal(f.events->count("a:process"), 5);
	assert_int_equal(f.events->count("b:process"), 7);

	// Back to a: it activates again before it runs.
	f.g->set_settings(sw, fixture::with_string("pick", "a"));
	f.compile_now();
	f.exec->tick(snk, at(12));
	assert_int_equal(f.events->count("a:activate"), 2);
	assert_int_equal(f.events->count("a:process"), 6);
	all = f.events->all();
	std::vector<std::string> a_calls;
	for (auto& e : all) {
		if (e.starts_with("a:")) {
			a_calls.push_back(e);
		}
	}
	assert_true(a_calls.back() == "a:process");
	assert_true(a_calls[a_calls.size() - 2] == "a:activate");
	assert_true(a_calls[a_calls.size() - 3] == "a:deactivate");
}

static void test_keep_active_runs_when_hidden(void**)
{
	fixture f;
	auto    a      = f.node(probe_a_id);
	auto    b      = f.node(probe_b_id, fixture::with_bool("keep-active", true));
	auto    sw     = f.node(switch_id, fixture::with_string("pick", "a"));
	auto    snk    = f.sink();
	f.g->connect({a, "out"}, {sw, "a"});
	f.g->connect({b, "out"}, {sw, "b"});
	f.g->connect({sw, "out"}, {snk, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 10; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_int_equal(f.events->count("b:process"), 10);
	assert_int_equal(f.events->count("b:activate"), 1);
	// Its result is not passed to the switch (pick = a): the sink sees a's runs.
	auto rec = f.recorded();
	assert_int_equal(rec[9].second, 10);
	assert_int_equal(f.events->count("b:deactivate"), 0);
}

// A keep-active node's own producers run too, though nothing shows them.
static void test_keep_active_runs_its_inputs(void**)
{
	fixture f;
	auto    a      = f.node(probe_a_id);
	auto    b      = f.node(probe_b_id);
	auto    keep   = f.node(add_id, fixture::with_bool("keep-active", true));
	auto    sw     = f.node(switch_id, fixture::with_string("pick", "a"));
	auto    snk    = f.sink();
	f.g->connect({a, "out"}, {sw, "a"});
	f.g->connect({b, "out"}, {keep, "in"});
	f.g->connect({keep, "out"}, {sw, "b"});
	f.g->connect({sw, "out"}, {snk, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 4; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_int_equal(f.events->count("b:process"), 4);
	assert_int_equal(f.runs(add_id), 4);
}

static void test_throwing_node_disabled_once(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    thr = f.node(throw_id, fixture::with_bool("throw", true));
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {thr, "in"});
	f.g->connect({thr, "out"}, {snk, "in"});
	f.compile_now();
	assert_true(f.exec->disabled().empty());

	for (std::int64_t k = 0; k < 100; ++k) {
		f.exec->tick(snk, at(k));
	}
	auto rec = f.recorded();
	assert_int_equal(rec.size(), 100);
	for (auto& [t, v] : rec) {
		assert_int_equal(v, 0); // the fallback value
	}
	auto errors = f.errors();
	assert_int_equal(errors.size(), 1);
	assert_true(errors[0] == "graph: node " + thr.to_string() + " (com.example.fake.throw) disabled: fake_throw");
	auto list = f.exec->disabled();
	assert_int_equal(list.size(), 1);
	assert_true(list[0].node == thr);
	assert_true(list[0].message.find("fake_throw") != std::string::npos);
	assert_int_equal(f.runs(throw_id), 1);
}

static void test_reenable_on_settings_change(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    thr = f.node(throw_id, fixture::with_bool("throw", true));
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {thr, "in"});
	f.g->connect({thr, "out"}, {snk, "in"});
	f.compile_now();
	for (std::int64_t k = 0; k < 3; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_int_equal(f.exec->disabled().size(), 1);
	assert_int_equal(f.stat(throw_id, &fake_stats::activate), 1);

	// The same settings in a new plan: still disabled, and still logged once.
	f.compile_now();
	f.exec->tick(snk, at(3));
	assert_int_equal(f.exec->disabled().size(), 1);
	assert_int_equal(f.runs(throw_id), 1);
	assert_int_equal(f.errors().size(), 1);

	// Changed settings: it runs again, after a new activate.
	f.g->set_settings(thr, fixture::with_bool("throw", false));
	f.compile_now();
	f.exec->tick(snk, at(4));
	assert_true(f.exec->disabled().empty());
	assert_int_equal(f.runs(throw_id), 2);
	assert_int_equal(f.stat(throw_id, &fake_stats::activate), 2);
	auto rec = f.recorded();
	assert_int_equal(rec.back().second, 5); // the source ran on every tick: 5th run
	assert_int_equal(f.errors().size(), 1);
}

static void test_failing_active_inputs_disables(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    fr  = f.node(fragile_id, fixture::with_bool("bad-active", true));
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {fr, "in"});
	f.g->connect({fr, "out"}, {snk, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 5; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_int_equal(f.runs(fragile_id), 0);
	assert_int_equal(f.errors().size(), 1);
	assert_true(f.errors()[0].find("bad active inputs") != std::string::npos);
	auto list = f.exec->disabled();
	assert_int_equal(list.size(), 1);
	assert_true(list[0].node == fr);
	for (auto& [t, v] : f.recorded()) {
		assert_int_equal(v, 0);
	}
}

// A throw from output_formats() shows up as a plan diagnostic; executor::disabled() lists it too.
static void test_plan_level_failures_listed(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    fr  = f.node(fragile_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {fr, "in"});
	f.g->connect({fr, "out"}, {snk, "in"});
	f.compile_now();
	assert_true(f.exec->disabled().empty());

	// output_formats() throws for the new settings.
	f.g->set_settings(fr, fixture::with_bool("bad-formats", true));
	auto p = f.compile_now(false);
	assert_true(!p->disabled().empty());
	// The sink needs the failed node, so the plan has no root to tick.
	KNURBS_ASSERT_THROWS(f.exec->tick(snk, at(0)), knurbs::error::invalid_argument);
	auto list = f.exec->disabled();
	assert_true(!list.empty());
	assert_true(std::ranges::any_of(list, [&](const diagnostic& d) { return d.node == fr; }));
	assert_int_equal(f.runs(fragile_id), 0);

	// Fixed settings: enabled again.
	f.g->set_settings(fr, data::create());
	f.compile_now();
	f.exec->tick(snk, at(3));
	assert_true(f.exec->disabled().empty());
	assert_int_equal(f.runs(fragile_id), 1);
}

// The executor update()s an instance when a plan with other settings reaches it: a throw there disables the node like a
// throw from process(), until the settings change again.
static void test_update_failure_disables(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    fr  = f.node(fragile_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {fr, "in"});
	f.g->connect({fr, "out"}, {snk, "in"});
	f.compile_now();
	f.exec->tick(snk, at(0));
	assert_int_equal(f.runs(fragile_id), 1);

	f.g->set_settings(fr, fixture::with_bool("bad-update", true));
	f.compile_now(); // compiling does not call update()
	f.exec->tick(snk, at(1));
	f.exec->tick(snk, at(2));
	assert_int_equal(f.runs(fragile_id), 1);
	auto errors = f.errors();
	assert_int_equal(errors.size(), 1);
	assert_true(errors[0].find("bad update") != std::string::npos);
	auto list = f.exec->disabled();
	assert_int_equal(list.size(), 1);
	assert_true(list[0].node == fr);
	assert_int_equal(f.recorded().back().second, 0);

	f.g->set_settings(fr, data::create());
	f.compile_now();
	f.exec->tick(snk, at(3));
	assert_true(f.exec->disabled().empty());
	assert_int_equal(f.runs(fragile_id), 2);
	assert_int_equal(f.recorded().back().second, 4 + 100);
}


// keep-active: the node's result must not reach inputs the consumer did not ask for.
static void test_keep_active_result_not_passed(void**)
{
	fixture f;
	auto    a   = f.node(probe_a_id);
	auto    b   = f.node(probe_b_id, fixture::with_bool("keep-active", true));
	auto    sw  = f.node(spy_id, fixture::with_string("pick", "a"));
	auto    snk = f.sink();
	f.g->connect({a, "out"}, {sw, "a"});
	f.g->connect({b, "out"}, {sw, "b"});
	f.g->connect({sw, "out"}, {snk, "in"});
	f.compile_now();

	for (std::int64_t k = 0; k < 10; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_int_equal(f.events->count("b:process"), 10); // it did run (and was kept)
	assert_int_equal(f.runs(spy_id), 10);
	assert_int_equal(dynamic_cast<spy_switch&>(*f.c->registry().find(spy_id)).leaked->load(), 0);
	// The spy does see the input when it asks for it.
	f.g->set_settings(sw, fixture::with_string("pick", "b"));
	f.compile_now();
	f.exec->tick(snk, at(10));
	assert_int_equal(f.recorded().back().second, 11);
	assert_int_equal(dynamic_cast<spy_switch&>(*f.c->registry().find(spy_id)).leaked->load(), 0);
}

// A non-bool keep-active is treated as false and reported, not thrown from set_plan.
static void test_keep_active_non_bool(void**)
{
	fixture f;
	auto    a   = f.node(probe_a_id);
	auto    b   = f.node(probe_b_id, fixture::with_string("keep-active", "yes"));
	auto    sw  = f.node(switch_id, fixture::with_string("pick", "a"));
	auto    snk = f.sink();
	f.g->connect({a, "out"}, {sw, "a"});
	f.g->connect({b, "out"}, {sw, "b"});
	f.g->connect({sw, "out"}, {snk, "in"});
	f.compile_now();
	for (std::int64_t k = 0; k < 3; ++k) {
		f.exec->tick(snk, at(k));
	}
	assert_int_equal(f.events->count("b:process"), 0);
	assert_int_equal(f.events->count("a:process"), 3);
	assert_int_equal(f.exec->disabled().size(), 0);
	std::lock_guard guard(f.log_lock);
	assert_int_equal(std::ranges::count_if(f.logged, [&](auto& l) { return l.first == knurbs::log::level::warning && l.second.find("keep-active") != std::string::npos; }), 1);
}

// Another thread's process must not start while activate() is still running.
static void test_process_waits_for_activate(void**)
{
	fixture f;
	auto    c   = f.node(probe_c_id);
	auto    snk = f.sink();
	f.g->connect({c, "out"}, {snk, "in"});
	f.compile_now();

	std::thread first([&] { f.exec->tick(snk, at(0)); });
	while (f.check->in_activate.load() == 0) {
		std::this_thread::yield();
	}
	f.exec->tick(snk, at(1));
	first.join();
	assert_int_equal(f.check->violations.load(), 0);
	assert_int_equal(f.events->count("c:activate"), 1);
	assert_int_equal(f.events->count("c:process"), 2);
}

// Two clock roots over one probe: root 1 (via a switch) does not use it, root 2 does.
struct two_roots {
	node_id probe_node, snk1, snk2;
};
static two_roots build_two_roots(fixture& f)
{
	two_roots r;
	auto      a  = f.node(probe_a_id);
	r.probe_node = f.node(probe_c_id);
	auto sw      = f.node(switch_id, fixture::with_string("pick", "a"));
	r.snk1       = f.sink();
	r.snk2       = f.sink();
	f.g->connect({a, "out"}, {sw, "a"});
	f.g->connect({r.probe_node, "out"}, {sw, "b"});
	f.g->connect({sw, "out"}, {r.snk1, "in"});
	f.g->connect({r.probe_node, "out"}, {r.snk2, "in"});
	f.compile_now();
	return r;
}

// An idle scan from a far-ahead root must not deactivate a node while another root starts using it.
static void test_deactivate_excludes_activate_and_process(void**)
{
	fixture f;
	auto    r = build_two_roots(f);
	f.exec->tick(r.snk2, at(0)); // activates the probe
	assert_int_equal(f.events->count("c:activate"), 1);

	std::thread scanner([&] { f.exec->tick(r.snk1, 10'000'000'000); }); // the probe is long idle at that time
	while (f.check->in_deactivate.load() == 0) {
		std::this_thread::yield();
	}
	f.exec->tick(r.snk2, at(1)); // uses it while deactivate() runs
	scanner.join();
	assert_int_equal(f.check->violations.load(), 0);
	assert_true((calls_of(*f.events, "c:") == std::vector<std::string>{"c:activate", "c:process", "c:deactivate", "c:activate", "c:process"}));
}

// A node whose process is still running is not deactivated by another root's idle scan.
static void test_no_deactivate_during_process(void**)
{
	fixture f;
	auto    r = build_two_roots(f);
	f.exec->tick(r.snk2, at(0));
	f.check->process_ms = 100;

	std::thread user([&] { f.exec->tick(r.snk2, at(1)); });
	while (f.check->in_process.load() == 0) {
		std::this_thread::yield();
	}
	f.exec->tick(r.snk1, 10'000'000'000);
	user.join();
	assert_int_equal(f.check->violations.load(), 0);
}

// Calls into an instance are paired across a settings change, an instance replacement and a node removal.
static void test_activation_paired(void**)
{
	fixture f;
	auto    a   = f.node(probe_a_id, fixture::with_string("x", "1"));
	auto    b   = f.node(probe_b_id);
	auto    sw  = f.node(switch_id, fixture::with_string("pick", "a"));
	auto    snk = f.sink();
	f.g->connect({a, "out"}, {sw, "a"});
	f.g->connect({b, "out"}, {sw, "b"});
	f.g->connect({sw, "out"}, {snk, "in"});
	f.compile_now();
	f.exec->tick(snk, at(0));
	f.exec->tick(snk, at(1));

	// Changed settings of an activated node: no second activate().
	f.g->set_settings(a, fixture::with_string("x", "2"));
	f.compile_now();
	f.exec->tick(snk, at(2));
	assert_true((f.events->all() == std::vector<std::string>{"a:activate", "a:process", "a:process", "a:process"}));

	assert_true((calls_of(*f.events, "a:") == std::vector<std::string>{"a:activate", "a:process", "a:process", "a:process"}));
}

// A node that leaves the plan while activated gets deactivate() on its instance.
static void test_removed_node_deactivated(void**)
{
	fixture f;
	auto    a    = f.node(probe_a_id);
	auto    b    = f.node(probe_b_id);
	auto    snk1 = f.sink();
	auto    snk2 = f.sink();
	f.g->connect({a, "out"}, {snk1, "in"});
	f.g->connect({b, "out"}, {snk2, "in"});
	f.compile_now();
	f.exec->tick(snk1, at(0));
	f.exec->tick(snk2, at(0));

	f.g->remove_node(snk1);
	f.g->remove_node(a);
	f.compile_now();
	// The destruction queue deactivates instances that left the plan.
	f.c->destruction_queue()->flush();
	assert_true((calls_of(*f.events, "a:") == std::vector<std::string>{"a:activate", "a:process", "a:deactivate"}));
	f.exec->tick(snk2, at(1));
	assert_true((calls_of(*f.events, "b:") == std::vector<std::string>{"b:activate", "b:process", "b:process"}));
	assert_int_equal(f.events->count("a:deactivate"), 1);
}

// A replaced instance gets deactivate() (on the destruction queue); the new instance gets activate() before its first
// process, without waiting for that.
static void test_replaced_instance_deactivated(void**)
{
	fixture f;
	constexpr const char* id = "com.example.probe-r";
	f.c->registry().add(knurbs::make<probe>(id, "r", f.events), "m1");
	auto r   = f.node(id);
	auto snk = f.sink();
	f.g->connect({r, "out"}, {snk, "in"});
	f.compile_now();
	f.exec->tick(snk, at(0));
	f.exec->tick(snk, at(1));

	f.c->registry().remove_module("m1");
	f.c->registry().add(knurbs::make<probe>(id, "s", f.events), "m2");
	f.compile_now();
	f.exec->tick(snk, at(2));
	f.c->destruction_queue()->flush();
	assert_true((calls_of(*f.events, "r:") == std::vector<std::string>{"r:activate", "r:process", "r:process", "r:deactivate"}));
	assert_true((calls_of(*f.events, "s:") == std::vector<std::string>{"s:activate", "s:process"}));
}

// A node that fails while activated gets deactivate() once its calls in flight are done (on the destruction queue),
// so activate and deactivate stay paired; re-enabled, it activates afresh.
static void test_failed_node_deactivated(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    thr = f.node(throw_id, fixture::with_bool("throw", false));
	auto    fr  = f.node(fragile_id);
	auto    snk = f.sink();
	f.g->connect({src, "out"}, {thr, "in"});
	f.g->connect({thr, "out"}, {fr, "in"});
	f.g->connect({fr, "out"}, {snk, "in"});
	f.compile_now();
	f.exec->tick(snk, at(0));
	assert_int_equal(f.stat(throw_id, &fake_stats::activate), 1);
	assert_int_equal(f.stat(fragile_id, &fake_stats::activate), 1);

	// process() throws, update() throws: both nodes fail while activated.
	f.g->set_settings(thr, fixture::with_bool("throw", true));
	f.g->set_settings(fr, fixture::with_bool("bad-update", true));
	f.compile_now();
	f.exec->tick(snk, at(1));
	f.exec->tick(snk, at(2));
	f.c->destruction_queue()->flush();
	assert_int_equal(f.exec->disabled().size(), 2);
	assert_int_equal(f.stat(throw_id, &fake_stats::deactivate), 1);
	assert_int_equal(f.stat(fragile_id, &fake_stats::deactivate), 1);

	// Re-enabled: activated again before they run.
	f.g->set_settings(thr, fixture::with_bool("throw", false));
	f.g->set_settings(fr, data::create());
	f.compile_now();
	f.exec->tick(snk, at(3));
	f.c->destruction_queue()->flush();
	assert_true(f.exec->disabled().empty());
	assert_int_equal(f.stat(throw_id, &fake_stats::activate), 2);
	assert_int_equal(f.stat(fragile_id, &fake_stats::activate), 2);
	assert_int_equal(f.stat(throw_id, &fake_stats::deactivate), 1);
	assert_int_equal(f.stat(fragile_id, &fake_stats::deactivate), 1);
	assert_int_equal(f.errors().size(), 2);
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_inactive_branch_not_run),
		cmocka_unit_test(test_switch_activates_and_deactivates),
		cmocka_unit_test(test_keep_active_runs_when_hidden),
		cmocka_unit_test(test_keep_active_runs_its_inputs),
		cmocka_unit_test(test_throwing_node_disabled_once),
		cmocka_unit_test(test_reenable_on_settings_change),
		cmocka_unit_test(test_failing_active_inputs_disables),
		cmocka_unit_test(test_plan_level_failures_listed),
		cmocka_unit_test(test_update_failure_disables),
		cmocka_unit_test(test_failed_node_deactivated),
		cmocka_unit_test(test_keep_active_result_not_passed),
		cmocka_unit_test(test_keep_active_non_bool),
		cmocka_unit_test(test_process_waits_for_activate),
		cmocka_unit_test(test_deactivate_excludes_activate_and_process),
		cmocka_unit_test(test_no_deactivate_during_process),
		cmocka_unit_test(test_activation_paired),
		cmocka_unit_test(test_replaced_instance_deactivated),
		cmocka_unit_test(test_removed_node_deactivated),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
