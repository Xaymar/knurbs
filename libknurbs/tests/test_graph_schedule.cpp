#include <algorithm>
#include <string>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/graph.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* source_id         = "com.example.fake.source";
	constexpr const char* add_id            = "com.example.fake.add";
	constexpr const char* mix_id            = "com.example.fake.mix";
	constexpr const char* sink_id           = "com.example.fake.sink";
	constexpr const char* previous_frame_id = "com.xaymar.knurbs.graph.previous-frame";

	struct fixture {
		ref<core>           c = core::create(core::options{"config", "cache"});
		ref<graph>          g;
		ref<instance_store> store = instance_store::create();

		fixture()
		{
			register_fakes(*c);
			g = graph::create(c, fakes_detail::pipeline_id);
		}

		node_id node(const char* type, ref<knurbs::data> settings = knurbs::data::create())
		{
			return g->add_node(type, std::move(settings));
		}

		node_id sink(std::int64_t fps)
		{
			auto s = knurbs::data::create();
			s->set_int("fps", fps);
			return node(sink_id, s);
		}

		node_id prev()
		{
			auto s = knurbs::data::create();
			s->set_string("type", "video-cpu");
			return node(previous_frame_id, s);
		}

		ref<plan> compile_now()
		{
			return compile(*g->snapshot(), c->registry(), *store);
		}
	};

	using ids = std::vector<node_id>;

	bool contains(const ids& v, node_id n)
	{
		return std::ranges::find(v, n) != v.end();
	}

	std::size_t pos(const ids& v, node_id n)
	{
		return static_cast<std::size_t>(std::ranges::find(v, n) - v.begin());
	}

	ids sorted(ids v)
	{
		std::ranges::sort(v);
		return v;
	}

} // namespace

static void test_roots_listed_with_rates(void**)
{
	fixture f;
	auto    src = f.node(source_id);
	auto    a   = f.sink(60);
	auto    b   = f.sink(50);
	f.g->connect({src, "out"}, {a, "in"});
	f.g->connect({src, "out"}, {b, "in"});
	auto roots = f.compile_now()->roots();
	assert_int_equal(roots.size(), 2);
	assert_true(roots[0].node < roots[1].node);
	for (auto& r : roots) {
		assert_true(r.node == a || r.node == b);
		assert_int_equal(r.r.num, r.node == a ? 60 : 50);
		assert_int_equal(r.r.den, 1);
	}
}

static void test_disabled_root_not_listed(void**)
{
	fixture f;
	f.sink(60); // unconnected required input
	auto p = f.compile_now();
	assert_int_equal(p->roots().size(), 0);
}

static void test_schedule_only_upstream(void**)
{
	fixture f;
	auto    src_a = f.node(source_id);
	auto    src_b = f.node(source_id);
	auto    add_b = f.node(add_id);
	auto    a     = f.sink(60);
	auto    b     = f.sink(50);
	f.g->connect({src_a, "out"}, {a, "in"});
	f.g->connect({src_b, "out"}, {add_b, "in"});
	f.g->connect({add_b, "out"}, {b, "in"});
	auto p = f.compile_now();

	auto sa = p->schedule(a);
	assert_true((sa == ids{src_a, a}));
	assert_int_equal(p->deferred_start(a), 2);
	auto sb = p->schedule(b);
	assert_true((sb == ids{src_b, add_b, b}));
	assert_false(contains(sb, src_a));
}

static void test_deferred_section(void**)
{
	fixture f;
	auto    src   = f.node(source_id);
	auto    src2  = f.node(source_id);
	auto    add2  = f.node(add_id);
	auto    prev  = f.prev();
	auto    mix   = f.node(mix_id);
	auto    sink  = f.sink(60);
	f.g->connect({src, "out"}, {mix, "in.0"});
	f.g->connect({prev, "out"}, {mix, "in.1"});
	f.g->connect({src2, "out"}, {add2, "in"});
	f.g->connect({add2, "out"}, {prev, "in"});
	f.g->connect({mix, "out"}, {sink, "in"});
	auto p = f.compile_now();
	assert_true(p->disabled().empty());

	auto s = p->schedule(sink);
	assert_int_equal(s.size(), 6);
	assert_int_equal(p->deferred_start(sink), 4);
	assert_true((sorted(ids(s.begin(), s.begin() + 4)) == sorted(ids{src, prev, mix, sink})));
	assert_true(s[3] == sink);
	assert_true(pos(s, src) < pos(s, mix));
	assert_true(pos(s, prev) < pos(s, mix));
	assert_true((ids(s.begin() + 4, s.end()) == ids{src2, add2}));
}

static void test_deferred_input_shared_with_main(void**)
{
	// source -> add -> sink and add -> previous-frame -> mix -> sink: add is needed by the sink, so it is main.
	fixture f;
	auto    src  = f.node(source_id);
	auto    add  = f.node(add_id);
	auto    prev = f.prev();
	auto    mix  = f.node(mix_id);
	auto    sink = f.sink(60);
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {prev, "in"});
	f.g->connect({add, "out"}, {mix, "in.0"});
	f.g->connect({prev, "out"}, {mix, "in.1"});
	f.g->connect({mix, "out"}, {sink, "in"});
	auto p = f.compile_now();
	auto s = p->schedule(sink);
	assert_int_equal(s.size(), 5);
	assert_int_equal(p->deferred_start(sink), 5);
	assert_true(s.back() == sink);
	assert_true(pos(s, src) < pos(s, add));
	assert_true(pos(s, add) < pos(s, prev));
	assert_true(pos(s, add) < pos(s, mix));
}

static void test_independent_levels(void**)
{
	fixture f;
	auto    src1 = f.node(source_id);
	auto    src2 = f.node(source_id);
	auto    add1 = f.node(add_id);
	auto    add2 = f.node(add_id);
	auto    mix  = f.node(mix_id);
	auto    sink = f.sink(60);
	f.g->connect({src1, "out"}, {add1, "in"});
	f.g->connect({src2, "out"}, {add2, "in"});
	f.g->connect({add1, "out"}, {mix, "in.0"});
	f.g->connect({add2, "out"}, {mix, "in.1"});
	f.g->connect({mix, "out"}, {sink, "in"});
	auto levels = f.compile_now()->independent_groups(sink);
	assert_int_equal(levels.size(), 4);
	assert_true((levels[0] == sorted(ids{src1, src2})));
	assert_true((levels[1] == sorted(ids{add1, add2})));
	assert_true((levels[2] == ids{mix}));
	assert_true((levels[3] == ids{sink}));
}

static void test_deferred_levels_separate(void**)
{
	fixture f;
	auto    src  = f.node(source_id);
	auto    src2 = f.node(source_id);
	auto    add2 = f.node(add_id);
	auto    prev = f.prev();
	auto    mix  = f.node(mix_id);
	auto    sink = f.sink(60);
	f.g->connect({src, "out"}, {mix, "in.0"});
	f.g->connect({prev, "out"}, {mix, "in.1"});
	f.g->connect({src2, "out"}, {add2, "in"});
	f.g->connect({add2, "out"}, {prev, "in"});
	f.g->connect({mix, "out"}, {sink, "in"});
	auto p      = f.compile_now();
	auto levels = p->independent_groups(sink);
	// main: {src, prev}, {mix}, {sink}; deferred: {src2}, {add2}
	assert_int_equal(levels.size(), 5);
	assert_true((levels[0] == sorted(ids{src, prev})));
	assert_true((levels[1] == ids{mix}));
	assert_true((levels[2] == ids{sink}));
	assert_true((levels[3] == ids{src2}));
	assert_true((levels[4] == ids{add2}));

	ids flat;
	for (auto& l : levels) {
		flat.insert(flat.end(), l.begin(), l.end());
	}
	assert_int_equal(flat.size(), p->schedule(sink).size());
}

static void test_not_a_root_throws(void**)
{
	fixture f;
	auto    src  = f.node(source_id);
	auto    sink = f.sink(60);
	f.g->connect({src, "out"}, {sink, "in"});
	auto p = f.compile_now();
	KNURBS_ASSERT_THROWS(p->schedule(src), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(p->deferred_start(src), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(p->independent_groups(src), knurbs::error::invalid_argument);
}

// A clock root's rate is checked like tick_time() checks it: an invalid one disables the root, a valid one with a
// large denominator (which `den * 1'000'000'000` would overflow) does not.
static void test_root_rate_checked(void**)
{
	auto root_with = [](std::int64_t num, std::int64_t den) {
		fixture f;
		auto    src = f.node(source_id);
		auto    s   = knurbs::data::create();
		s->set_int("fps", num);
		s->set_int("den", den);
		auto snk = f.node(sink_id, s);
		f.g->connect({src, "out"}, {snk, "in"});
		auto p = f.compile_now();
		for (auto& d : p->disabled()) {
			if (d.node == snk) {
				return d.message;
			}
		}
		return std::string();
	};
	assert_string_equal(root_with(0, 1).c_str(), "node type com.example.fake.sink failed: clock root without a valid rate");
	assert_string_equal(root_with(30, 0).c_str(), "node type com.example.fake.sink failed: clock root without a valid rate");
	assert_string_equal(root_with(2'000'000'000, 1).c_str(), "node type com.example.fake.sink failed: clock root without a valid rate");
	assert_string_equal(root_with(1'000'000'000, 1).c_str(), "");
	assert_string_equal(root_with(30, 10'000'000'000).c_str(), "");
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_roots_listed_with_rates),
		cmocka_unit_test(test_root_rate_checked),
		cmocka_unit_test(test_disabled_root_not_listed),
		cmocka_unit_test(test_schedule_only_upstream),
		cmocka_unit_test(test_deferred_section),
		cmocka_unit_test(test_deferred_input_shared_with_main),
		cmocka_unit_test(test_independent_levels),
		cmocka_unit_test(test_deferred_levels_separate),
		cmocka_unit_test(test_not_a_root_throws),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
