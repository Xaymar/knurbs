#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/executor.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/uuid.hpp"

#include "graph-fakes.hpp"
#include "graph-repeat-helpers.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::data;
using knurbs::data_array;
using knurbs::ref;
using knurbs::uuid;
using namespace knurbs::graph;
using namespace repeat_helpers;

namespace {

	constexpr const char* source_id   = "com.example.fake.source";
	constexpr const char* add_id      = "com.example.fake.add";
	constexpr const char* sink_id     = "com.example.fake.sink";
	constexpr const char* gpu_sink_id = "com.example.fake.gpu-sink";
	constexpr const char* repeat_id   = "com.xaymar.knurbs.graph.repeat";
	constexpr const char* index_id    = "com.xaymar.knurbs.graph.get";
	constexpr const char* probe_id    = "com.example.probe";

	// A video-cpu `in` and `out` that remembers the repeat keys of its settings.
	class probe_instance final : public node_instance {
		public:
		std::int64_t iteration = -1;
		std::int64_t count     = -1;

		void update(const data& settings) override
		{
			iteration = settings.has("repeat-iteration") ? settings.get_int("repeat-iteration") : -1;
			count     = settings.has("repeat-count") ? settings.get_int("repeat-count") : -1;
		}
		format_map output_formats(const format_map&, const data&) override
		{
			return {};
		}
		value_map process(process_context&) override
		{
			return {};
		}
	};

	class probe final : public fakes_detail::fake_type {
		public:
		probe() : fake_type(probe_id, fakes_detail::pipeline_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<probe_instance>();
			inst->update(settings);
			return inst;
		}
	};

	struct fixture {
		ref<core>           c = core::create(core::options{"config", "cache"});
		ref<graph>          g;
		ref<instance_store> store = instance_store::create();

		fixture()
		{
			register_fakes(*c);
			c->registry().add(knurbs::make<probe>());
			g = graph::create(c, fakes_detail::pipeline_id);
		}

		node_id node(const char* type, ref<data> settings = data::create())
		{
			return g->add_node(type, std::move(settings));
		}

		ref<plan> compile_now(const compile_options& options = {})
		{
			return compile(*g->snapshot(), c->registry(), *store, options);
		}

		template<typename T>
		T* instance_of(const uuid& id)
		{
			return dynamic_cast<T*>(store->find(id).get());
		}
	};

	bool has_wire(const plan& p, const node_id& from, const char* out, const node_id& to, const char* in)
	{
		return std::ranges::any_of(p.wires(), [&](const wire_info& w) {
			return w.from.node == from && w.from.port == out && w.to.node == to && w.to.port == in;
		});
	}

	bool contains(const std::vector<node_id>& v, const node_id& n)
	{
		return std::ranges::find(v, n) != v.end();
	}

	// The diagnostic of `n` in `p`; empty when it is enabled.
	std::string diag_of(const plan& p, const node_id& n)
	{
		for (auto& d : p.disabled()) {
			if (d.node == n) {
				return d.message;
			}
		}
		return {};
	}

	// src -> repeat -> sink, the repeat being a carried chain of `n`.
	node_id chain_in_graph(fixture& f, const repeat_def& r, node_id& src, node_id& sink)
	{
		src      = f.node(source_id);
		sink     = f.node(sink_id);
		auto rep = f.node(repeat_id, r.settings());
		f.g->connect({src, "out"}, {rep, "v"});
		f.g->connect({rep, "v"}, {sink, "in"});
		return rep;
	}

} // namespace

static void test_repeat_carried_chain(void**)
{
	fixture    f;
	auto       add = pass_node(add_id);
	node_id    src, sink;
	auto       rep = chain_in_graph(f, carried_chain(add, 4), src, sink);
	auto       p   = f.compile_now();

	std::vector<node_id> e;
	for (int i = 0; i < 4; ++i) {
		e.push_back(expanded(rep, i, add.id));
	}
	assert_true(p->disabled().empty());
	// The repeat node is gone; its iterations sit between the source and the sink, in order.
	assert_true(p->order() == std::vector<node_id>({src, e[0], e[1], e[2], e[3], sink}));
	assert_true(p->wires().size() == 5);
	assert_true(has_wire(*p, src, "out", e[0], "in"));
	assert_true(has_wire(*p, e[0], "out", e[1], "in"));
	assert_true(has_wire(*p, e[1], "out", e[2], "in"));
	assert_true(has_wire(*p, e[2], "out", e[3], "in"));
	assert_true(has_wire(*p, e[3], "out", sink, "in"));
	for (auto& id : e) {
		assert_non_null(f.store->find(id).get());
	}
	assert_null(f.store->find(rep).get());
}

static void test_repeat_collect_and_index(void**)
{
	fixture f;
	auto    add = pass_node(add_id);
	auto    def = carried_chain(add, 4);
	def.collect = {{"levels", add.out().id, "video-cpu"}};

	// The items are video-cpu frames, so the get node's output is too (its type variable is bound by the list).
	auto src  = f.node(source_id);
	auto rep  = f.node(repeat_id, def.settings());
	auto idx  = f.node(index_id);
	auto sink = f.node(sink_id);
	f.g->connect({src, "out"}, {rep, "v"});
	f.g->connect({rep, "levels"}, {idx, "list"});
	f.g->connect({idx, "out"}, {sink, "in"});
	auto p = f.compile_now();

	auto collect = uuid::derive(rep, "collect/" + add.out().id.to_string());
	assert_true(p->disabled().empty());
	assert_true(contains(p->order(), collect));
	assert_true(!contains(p->order(), rep));
	// The collect node gathers the output of every iteration, in iteration order.
	for (int i = 0; i < 4; ++i) {
		assert_true(has_wire(*p, expanded(rep, i, add.id), "out", collect, ("items." + std::to_string(i)).c_str()));
	}
	assert_true(has_wire(*p, collect, "out", idx, "list"));
	assert_true(has_wire(*p, idx, "out", sink, "in"));
}

static void test_get_modes(void**)
{
	fixture f;
	auto    t = dynamic_cast<node_type*>(f.c->registry().find(index_id).get());
	assert_non_null(t);
	assert_true(t->domain().empty());
	// get replaced index.
	assert_null(f.c->registry().find("com.xaymar.knurbs.graph.index").get());

	std::vector<value> items;
	for (int v = 11; v <= 14; ++v) {
		items.push_back(value{knurbs::make<fake_payload>(v), {}});
	}
	value_map inputs;
	inputs["list"] = value{value_list::create(items), {}};
	auto picked    = [&](const char* mode, int index, int iteration, int count) {
        auto s = data::create();
        s->set_string("mode", mode);
        s->set_int("index", index);
        s->set_int("repeat-iteration", iteration);
        s->set_int("repeat-count", count);
        auto            inst = t->create(*s);
        process_context ctx(0, inputs);
        auto            out = inst->process(ctx);
        return out.at("out").payload ? static_cast<fake_payload*>(out.at("out").payload.get())->value : -1;
	};
	assert_int_equal(picked("absolute", 0, 7, 9), 11);
	assert_int_equal(picked("absolute", 3, 0, 1), 14);
	assert_int_equal(picked("iteration", 1, 2, 4), 14);
	assert_int_equal(picked("reverse-iteration", 0, 0, 4), 14);
	assert_int_equal(picked("reverse-iteration", 0, 3, 4), 11);
	assert_int_equal(picked("absolute", 4, 0, 1), -1);
	assert_int_equal(picked("absolute", -1, 0, 1), -1);
}

// The bloom pattern: a repeat group collects every level, a second one picks them back in reverse.
static void test_repeat_reverse_iteration_index(void**)
{
	fixture f;
	auto    add = pass_node(add_id);
	auto    down = carried_chain(add, 4);
	down.collect = {{"levels", add.out().id, "video-cpu"}};

	auto      idx_settings = data::create();
	idx_settings->set_string("mode", "reverse-iteration");
	inner_node idx{uuid::generate(), index_id, idx_settings, {{uuid::generate(), "list", false}, {uuid::generate(), "out", true}}};
	inner_node gpu{uuid::generate(), gpu_sink_id, data::create(), {{uuid::generate(), "in", false}}};
	repeat_def up;
	up.count  = 4;
	up.graph  = graph_data({idx, gpu}, {{idx.out().id, gpu.in().id}});
	up.inputs = {{"list", idx.in("list").id, "list.video-cpu"}};

	auto src     = f.node(source_id);
	auto first   = f.node(repeat_id, down.settings());
	auto second  = f.node(repeat_id, up.settings());
	f.g->connect({src, "out"}, {first, "v"});
	f.g->connect({first, "levels"}, {second, "list"});
	auto p = f.compile_now();

	auto collect = uuid::derive(first, "collect/" + add.out().id.to_string());
	assert_true(p->disabled().empty());
	for (int i = 0; i < 4; ++i) {
		auto index = expanded(second, i, idx.id);
		auto sink  = expanded(second, i, gpu.id);
		assert_true(has_wire(*p, collect, "out", index, "list"));
		assert_true(has_wire(*p, index, "out", sink, "in"));

		// The index node of iteration i counts back from the end: 3 - i of the collected list.
		std::vector<value> items;
		for (int v = 11; v <= 14; ++v) {
			items.push_back(value{knurbs::make<fake_payload>(v), {}});
		}
		value_map inputs;
		inputs["list"] = value{value_list::create(items), {}};
		process_context ctx(0, inputs);
		auto            out = f.store->find(index)->process(ctx);
		assert_int_equal(static_cast<fake_payload*>(out.at("out").payload.get())->value, 14 - i);
	}
}

static void test_repeat_count_limits(void**)
{
	// A count out of range disables the repeat node (and what it feeds), it does not fail the compile.
	for (std::int64_t count : {0, -1, 65}) {
		fixture f;
		node_id src, sink;
		auto    rep = chain_in_graph(f, carried_chain(pass_node(add_id), count), src, sink);
		auto    p   = f.compile_now();
		assert_string_equal(diag_of(*p, rep).c_str(), ("repeat: count " + std::to_string(count) + " is not within 1 to 64").c_str());
		assert_false(diag_of(*p, sink).empty());
		assert_true(contains(p->order(), src));
	}

	{
		fixture f;
		f.node(repeat_id, carried_chain(pass_node(add_id), 64).settings());
		assert_non_null(f.compile_now().get());
	}

	// The options move both limits.
	{
		fixture f;
		auto    rep = f.node(repeat_id, carried_chain(pass_node(add_id), 4).settings());
		compile_options options;
		options.max_repeat_count = 3;
		assert_false(diag_of(*f.compile_now(options), rep).empty());
		options.max_repeat_count = 4;
		options.max_steps        = 3;
		assert_string_equal(diag_of(*f.compile_now(options), rep).c_str(), "repeat: expands to 4 nodes, more than 3");
		options.max_steps = 4;
		// Expanded: what it reports now comes from its inner nodes (their input is not wired).
		assert_true(diag_of(*f.compile_now(options), rep).starts_with("inner node "));
	}
}

static void test_repeat_nested_steps_multiply(void**)
{
	fixture f;
	// 64 x 64 inner nodes, plus one node beside the inner repeat group in every outer iteration.
	auto      inner_def = carried_chain(pass_node(add_id), 64);
	inner_node inner{uuid::generate(), repeat_id, inner_def.settings(), {{uuid::generate(), "v", false}, {uuid::generate(), "v", true}}};
	inner_node beside = pass_node(add_id);
	repeat_def outer;
	outer.count = 64;
	outer.graph = graph_data({inner, beside});
	auto too_many = f.node(repeat_id, outer.settings());
	auto p        = f.compile_now();
	// The outer group expands (128 nodes); each inner one then finds the limit reached at some point, and stays. The
	// outer node reports it.
	assert_false(contains(p->order(), too_many));
	assert_true(std::ranges::any_of(p->disabled(), [&](const diagnostic& d) { return d.node == too_many && d.message.contains("repeat: expands to "); }));

	// Without the extra nodes it is exactly 4096.
	fixture    g;
	repeat_def exact;
	exact.count = 64;
	exact.graph = graph_data({inner});
	g.node(repeat_id, exact.settings());
	assert_non_null(g.compile_now().get());
}

static void test_repeat_ids_stable(void**)
{
	fixture f;
	auto    add = pass_node(add_id);
	node_id src, sink;
	auto    rep = chain_in_graph(f, carried_chain(add, 4), src, sink);
	auto    first = f.compile_now();

	std::vector<ref<node_instance>> instances;
	for (int i = 0; i < 4; ++i) {
		instances.push_back(f.store->find(expanded(rep, i, add.id)));
		assert_non_null(instances.back().get());
	}

	// An unrelated edit and a recompile: same IDs, same instances.
	f.node(source_id);
	auto second = f.compile_now();
	for (int i = 0; i < 4; ++i) {
		assert_true(f.store->find(expanded(rep, i, add.id)).get() == instances[i].get());
	}
	assert_true(second->order().size() == first->order().size() + 1);
	for (auto& id : first->order()) {
		assert_true(contains(second->order(), id));
	}
}

static void test_repeat_settings_keys(void**)
{
	fixture f;
	auto    p = pass_node(probe_id);
	node_id src, sink;
	auto    rep = chain_in_graph(f, carried_chain(p, 4), src, sink);
	f.compile_now();
	for (int i = 0; i < 4; ++i) {
		auto* inst = f.instance_of<probe_instance>(expanded(rep, i, p.id));
		assert_non_null(inst);
		assert_int_equal(inst->iteration, i);
		assert_int_equal(inst->count, 4);
	}
	// A node outside every repeat group has neither key.
	auto outside = f.node(probe_id);
	f.compile_now();
	assert_int_equal(f.instance_of<probe_instance>(outside)->iteration, -1);
}

// Nested groups: the innermost group's keys win, and the carried chain runs through all 2 x 3 copies.
static void test_repeat_nested_keys_and_chain(void**)
{
	fixture f;
	auto    p     = pass_node(probe_id);
	auto    inner = carried_chain(p, 3);
	inner_node inner_node_{uuid::generate(), repeat_id, inner.settings(), {{uuid::generate(), "v", false}, {uuid::generate(), "v", true}}};
	repeat_def outer;
	outer.count = 2;
	outer.graph = graph_data({inner_node_});
	outer.carry = {{"v", inner_node_.in("v").id, inner_node_.out("v").id, "video-cpu"}};

	node_id src, sink;
	auto    rep = chain_in_graph(f, outer, src, sink);
	auto    plan_ = f.compile_now();

	std::vector<node_id> probes;
	for (int i = 0; i < 2; ++i) {
		auto copy = expanded(rep, i, inner_node_.id);
		for (int j = 0; j < 3; ++j) {
			auto id = expanded(copy, j, p.id);
			probes.push_back(id);
			auto* inst = f.instance_of<probe_instance>(id);
			assert_non_null(inst);
			assert_int_equal(inst->iteration, j);
			assert_int_equal(inst->count, 3);
		}
	}
	std::vector<node_id> expected{src};
	expected.insert(expected.end(), probes.begin(), probes.end());
	expected.push_back(sink);
	assert_true(plan_->order() == expected);
	assert_true(plan_->wires().size() == 7);
	for (std::size_t i = 0; i + 1 < expected.size(); ++i) {
		assert_true(has_wire(*plan_, expected[i], "out", expected[i + 1], "in"));
	}
}

// result() and output_format() take a repeat node's carried output: the one of its last iteration.
static void test_repeat_carried_output_result(void**)
{
	fixture f;
	auto    one = data::create();
	one->set_int("add", 1);
	auto    add = pass_node(add_id, one);
	node_id src, sink;
	auto    rep  = chain_in_graph(f, carried_chain(add, 3), src, sink);
	auto    p    = f.compile_now();
	auto    exec = executor::create(f.c, f.store, {});
	assert_non_null(p->output_format({rep, "v"}).get());
	exec->set_plan(p);
	auto payload = [](const value& v) {
		auto* p = dynamic_cast<fake_payload*>(v.payload.get());
		return p ? p->value : -1;
	};
	for (int t = 0; t < 3; ++t) {
		exec->tick(sink, t);
		// The source counts its runs from 1.
		assert_int_equal(payload(exec->result({rep, "v"}, t)), t + 1 + 3);
	}
	exec->stop();
}

static void test_repeat_malformed_settings(void**)
{
	fixture f;
	auto    add = pass_node(add_id);
	auto    def = carried_chain(add, 2);
	// A carried output that is not a pin of the graph.
	def.carry[0].output_pin = uuid::generate();
	auto rep                = f.node(repeat_id, def.settings());
	auto msg                = diag_of(*f.compile_now(), rep);
	assert_true(msg.starts_with("repeat: v refers to "));

	// A graph without `nodes` is as malformed as a missing count.
	fixture g;
	auto    settings = carried_chain(add, 2).settings();
	settings->set_object("graph", data::create());
	settings->set_array("carried", data_array::create());
	g.node(repeat_id, settings);
	assert_non_null(g.compile_now().get());
	settings->erase("count");
	auto no_count = g.node(repeat_id, settings);
	assert_string_equal(diag_of(*g.compile_now(), no_count).c_str(), "repeat: missing count");
}

// The settings an expansion copies are bounded too (a nested repeat group's settings hold its whole inner graph, and
// every copy has them): past compile_options::max_expanded_bytes the expanding node is disabled.
static void test_repeat_expanded_bytes_limit(void**)
{
	auto big = data::create();
	big->set_string("blob", std::string(100'000, 'x'));
	auto def = carried_chain(pass_node(probe_id, big), 64);

	fixture f;
	node_id src, sink;
	auto    rep = chain_in_graph(f, def, src, sink);
	compile_options options;
	options.max_expanded_bytes = 1'000'000;
	auto msg                   = diag_of(*f.compile_now(options), rep);
	assert_true(msg.starts_with("repeat: expands to "));
	assert_true(msg.ends_with(" bytes of settings, more than 1000000"));

	// The default (64 MiB) takes it.
	assert_true(diag_of(*f.compile_now(), rep).empty());
	assert_int_equal(compile_options{}.max_expanded_bytes, 64 * 1024 * 1024);
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_repeat_carried_chain),
		cmocka_unit_test(test_repeat_collect_and_index),
		cmocka_unit_test(test_get_modes),
		cmocka_unit_test(test_repeat_reverse_iteration_index),
		cmocka_unit_test(test_repeat_count_limits),
		cmocka_unit_test(test_repeat_nested_steps_multiply),
		cmocka_unit_test(test_repeat_expanded_bytes_limit),
		cmocka_unit_test(test_repeat_ids_stable),
		cmocka_unit_test(test_repeat_settings_keys),
		cmocka_unit_test(test_repeat_nested_keys_and_chain),
		cmocka_unit_test(test_repeat_malformed_settings),
		cmocka_unit_test(test_repeat_carried_output_result),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
