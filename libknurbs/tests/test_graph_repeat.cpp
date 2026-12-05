#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/uuid.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::data;
using knurbs::data_array;
using knurbs::ref;
using knurbs::uuid;
using namespace knurbs::graph;

namespace {

	constexpr const char* source_id   = "com.example.fake.source";
	constexpr const char* add_id      = "com.example.fake.add";
	constexpr const char* sink_id     = "com.example.fake.sink";
	constexpr const char* gpu_sink_id = "com.example.fake.gpu-sink";
	constexpr const char* repeat_id   = "com.xaymar.knurbs.graph.repeat";
	constexpr const char* index_id    = "com.xaymar.knurbs.graph.index";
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
		format_map output_formats(const format_map&) override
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

	// The graph file shape of a node with an `in` and an `out` pin, or other pins.
	struct pin {
		uuid        id = uuid::generate();
		std::string key;
		bool        output;
	};

	struct inner_node {
		uuid                 id = uuid::generate();
		std::string          type;
		ref<data>            settings = data::create();
		std::vector<pin>     pins;

		const pin& in(const std::string& key = "in") const
		{
			return *std::ranges::find_if(pins, [&](const pin& p) { return !p.output && p.key == key; });
		}
		const pin& out(const std::string& key = "out") const
		{
			return *std::ranges::find_if(pins, [&](const pin& p) { return p.output && p.key == key; });
		}
	};

	inner_node pass_node(const char* type, ref<data> settings = data::create())
	{
		return {uuid::generate(), type, std::move(settings), {{uuid::generate(), "in", false}, {uuid::generate(), "out", true}}};
	}

	ref<data> graph_data(const std::vector<inner_node>& nodes, const std::vector<std::pair<uuid, uuid>>& wires = {})
	{
		auto result     = data::create();
		auto node_array = data_array::create();
		for (auto& n : nodes) {
			auto d = data::create();
			d->set_string("id", n.id.to_string());
			d->set_string("type", n.type);
			d->set_object("settings", n.settings);
			auto pins = data_array::create();
			for (auto& p : n.pins) {
				auto pd = data::create();
				pd->set_string("id", p.id.to_string());
				pd->set_string("key", p.key);
				pd->set_bool("output", p.output);
				pins->push_back(pd);
			}
			d->set_array("pins", pins);
			node_array->push_back(d);
		}
		auto wire_array = data_array::create();
		for (auto& [from, to] : wires) {
			auto d = data::create();
			d->set_string("from", from.to_string());
			d->set_string("to", to.to_string());
			wire_array->push_back(d);
		}
		result->set_array("nodes", node_array);
		result->set_array("wires", wire_array);
		return result;
	}

	struct entry {
		std::string name;
		uuid        pin;
		std::string type;
	};

	struct carried {
		std::string name;
		uuid        input_pin;
		uuid        output_pin;
		std::string type;
	};

	struct repeat_def {
		std::int64_t         count = 4;
		ref<data>            graph = graph_data({});
		std::vector<entry>   inputs;
		std::vector<entry>   outputs;
		std::vector<carried> carry;
		std::vector<entry>   collect;

		ref<data> settings() const
		{
			auto d = data::create();
			d->set_int("count", count);
			d->set_object("graph", graph);
			auto list = [&](const char* key, const std::vector<entry>& entries) {
				auto a = data_array::create();
				for (auto& e : entries) {
					auto x = data::create();
					x->set_string("name", e.name);
					x->set_string("pin", e.pin.to_string());
					x->set_string("type", e.type);
					a->push_back(x);
				}
				d->set_array(key, a);
			};
			list("inputs", inputs);
			list("outputs", outputs);
			list("collect", collect);
			auto a = data_array::create();
			for (auto& c : carry) {
				auto x = data::create();
				x->set_string("name", c.name);
				x->set_string("input-pin", c.input_pin.to_string());
				x->set_string("output-pin", c.output_pin.to_string());
				x->set_string("type", c.type);
				a->push_back(x);
			}
			d->set_array("carried", a);
			return d;
		}
	};

	// One node wired carried in to out, repeated `count` times.
	repeat_def carried_chain(const inner_node& n, std::int64_t count)
	{
		repeat_def r;
		r.count = count;
		r.graph = graph_data({n});
		r.carry = {{"v", n.in().id, n.out().id, "video-cpu"}};
		return r;
	}

	// The node of iteration `i` of the repeat node `rep` that is `inner` in its graph.
	uuid expanded(const uuid& rep, int i, const uuid& inner)
	{
		return uuid::derive(rep, std::to_string(i) + "/" + inner.to_string());
	}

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

	auto src  = f.node(source_id);
	auto rep  = f.node(repeat_id, def.settings());
	auto idx  = f.node(index_id);
	auto sink = f.node(gpu_sink_id);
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

static void test_index_modes(void**)
{
	fixture f;
	auto    t = dynamic_cast<node_type*>(f.c->registry().find(index_id).get());
	assert_non_null(t);
	assert_true(t->domain() == fakes_detail::pipeline_id);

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
	up.inputs = {{"list", idx.in("list").id, "video-list"}};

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
	for (std::int64_t count : {0, -1, 65}) {
		fixture f;
		auto    add = pass_node(add_id);
		auto    rep = f.node(repeat_id, carried_chain(add, count).settings());
		std::string msg;
		try {
			f.compile_now();
			fail_msg("count %lld did not throw", static_cast<long long>(count));
		} catch (const knurbs::error::invalid_argument& e) {
			msg = e.what();
		}
		assert_true(msg.find(rep.to_string()) != std::string::npos);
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
		KNURBS_ASSERT_THROWS(f.compile_now(options), knurbs::error::invalid_argument);
		options.max_repeat_count = 4;
		options.max_steps        = 3;
		std::string msg;
		try {
			f.compile_now(options);
			fail_msg("no throw");
		} catch (const knurbs::error::invalid_argument& e) {
			msg = e.what();
		}
		assert_true(msg.find(rep.to_string()) != std::string::npos);
		options.max_steps = 4;
		assert_non_null(f.compile_now(options).get());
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
	f.node(repeat_id, outer.settings());
	KNURBS_ASSERT_THROWS(f.compile_now(), knurbs::error::invalid_argument);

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

static void test_repeat_malformed_settings(void**)
{
	fixture f;
	auto    add = pass_node(add_id);
	auto    def = carried_chain(add, 2);
	// A carried output that is not a pin of the graph.
	def.carry[0].output_pin = uuid::generate();
	auto rep                = f.node(repeat_id, def.settings());
	std::string msg;
	try {
		f.compile_now();
		fail_msg("no throw");
	} catch (const knurbs::error::invalid_argument& e) {
		msg = e.what();
	}
	assert_true(msg.find(rep.to_string()) != std::string::npos);

	// A graph without `nodes` is as malformed as a missing count.
	fixture g;
	auto    settings = carried_chain(add, 2).settings();
	settings->set_object("graph", data::create());
	settings->set_array("carried", data_array::create());
	g.node(repeat_id, settings);
	assert_non_null(g.compile_now().get());
	settings->erase("count");
	g.node(repeat_id, settings);
	KNURBS_ASSERT_THROWS(g.compile_now(), knurbs::error::invalid_argument);
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_repeat_carried_chain),
		cmocka_unit_test(test_repeat_collect_and_index),
		cmocka_unit_test(test_index_modes),
		cmocka_unit_test(test_repeat_reverse_iteration_index),
		cmocka_unit_test(test_repeat_count_limits),
		cmocka_unit_test(test_repeat_nested_steps_multiply),
		cmocka_unit_test(test_repeat_ids_stable),
		cmocka_unit_test(test_repeat_settings_keys),
		cmocka_unit_test(test_repeat_nested_keys_and_chain),
		cmocka_unit_test(test_repeat_malformed_settings),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
