#include <algorithm>
#include <string>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/graph.hpp"

#include "graph-fakes.hpp"
#include "graph-repeat-helpers.hpp"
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
		ref<core>            c = core::create(core::options{"config", "cache"});
		ref<graph>           g;
		ref<instance_store>  store = instance_store::create();

		fixture()
		{
			register_fakes(*c);
			g = graph::create(c, fakes_detail::pipeline_id);
		}

		node_id node(const char* type, ref<knurbs::data> settings = knurbs::data::create())
		{
			return g->add_node(type, std::move(settings));
		}

		ref<plan> compile_now()
		{
			return compile(*g->snapshot(), c->registry(), *store);
		}
	};

	bool contains(const std::vector<node_id>& v, node_id n)
	{
		return std::ranges::find(v, n) != v.end();
	}

	const diagnostic* diag_of(const plan& p, node_id n)
	{
		for (auto& d : p.disabled()) {
			if (d.node == n) {
				return &d;
			}
		}
		return nullptr;
	}

	// The `out` payload of the instance when it is run without inputs: what fake_add's setting `add` currently is.
	int added_by(const ref<node_instance>& inst)
	{
		value_map     inputs;
		process_context ctx(0, inputs);
		auto          out = inst->process(ctx);
		return static_cast<fake_payload*>(out.at("out").payload.get())->value;
	}

	ref<knurbs::data> add_settings(int add)
	{
		auto d = knurbs::data::create();
		d->set_int("add", add);
		return d;
	}

} // namespace

static void test_compile_linear_order(void**)
{
	fixture f;
	auto    sink = f.node(sink_id);
	auto    add  = f.node(add_id);
	auto    src  = f.node(source_id);
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {sink, "in"});
	auto p = f.compile_now();
	assert_true(p->order() == std::vector<node_id>({src, add, sink}));
	assert_true(p->disabled().empty());
	assert_true(p->graph_revision() == f.g->revision());
}

static void test_cycle_rejected(void**)
{
	fixture f;
	auto    a1 = f.node(add_id);
	auto    a2 = f.node(add_id);
	f.g->connect({a1, "out"}, {a2, "in"});
	f.g->connect({a2, "out"}, {a1, "in"});
	std::string msg;
	try {
		f.compile_now();
		fail_msg("no throw");
	} catch (const knurbs::error::invalid_argument& e) {
		msg = e.what();
	}
	assert_true(msg.find(a1.to_string()) != std::string::npos);
	assert_true(msg.find(a2.to_string()) != std::string::npos);
	assert_true(msg.find(a1.to_string()) < msg.find(a2.to_string()));
}

// A cycle of 100 000 nodes is found and named without recursing once per node (which would overflow the stack). The
// chain is a repeat group's expansion: building it edit by edit would take long.
static void test_long_cycle_rejected(void**)
{
	fixture f;
	auto    add = repeat_helpers::pass_node(add_id);
	auto    rep = f.node("com.xaymar.knurbs.graph.repeat", repeat_helpers::carried_chain(add, 100'000).settings());
	f.g->connect({rep, "v"}, {rep, "v"});
	compile_options o;
	o.max_repeat_count = 100'000;
	o.max_steps        = 100'000;
	std::string msg;
	try {
		compile(*f.g->snapshot(), f.c->registry(), *f.store, o);
		fail_msg("no throw");
	} catch (const knurbs::error::invalid_argument& e) {
		msg = e.what();
	}
	assert_true(msg.find(knurbs::uuid::derive(rep, "0/" + add.id.to_string()).to_string()) != std::string::npos);
	assert_true(msg.find(knurbs::uuid::derive(rep, "99999/" + add.id.to_string()).to_string()) != std::string::npos);
}

static void test_self_loop_rejected(void**)
{
	fixture f;
	auto    a = f.node(add_id);
	f.g->connect({a, "out"}, {a, "in"});
	KNURBS_ASSERT_THROWS(f.compile_now(), knurbs::error::invalid_argument);
}

static void test_cycle_through_previous_frame_ok(void**)
{
	fixture f;
	auto    settings = knurbs::data::create();
	settings->set_string("type", "video-cpu");
	auto prev = f.node(previous_frame_id, settings);
	auto add  = f.node(add_id);
	auto mix  = f.node(mix_id);
	auto src  = f.node(source_id);
	f.g->connect({src, "out"}, {mix, "in.0"});
	f.g->connect({prev, "out"}, {mix, "in.1"});
	f.g->connect({mix, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {prev, "in"});
	auto p = f.compile_now();
	assert_true(p->disabled().empty());
	auto order = p->order();
	assert_int_equal(order.size(), 4);
	auto pos = [&](node_id n) { return std::ranges::find(order, n) - order.begin(); };
	assert_true(pos(src) < pos(mix));
	assert_true(pos(mix) < pos(add));
	assert_true(pos(add) < pos(prev)); // only the edges out of previous-frame are dropped
}

static void test_missing_type_disables_downstream(void**)
{
	fixture f;
	auto    missing = f.node("com.example.not.registered");
	auto    add     = f.node(add_id);
	auto    sink    = f.node(sink_id);
	f.g->connect({missing, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {sink, "in"});
	auto p = f.compile_now();
	assert_int_equal(p->disabled().size(), 3);
	auto* d = diag_of(*p, missing);
	assert_non_null(d);
	assert_true(d->message == "missing node type com.example.not.registered");
	for (auto n : {add, sink}) {
		d = diag_of(*p, n);
		assert_non_null(d);
		assert_true(d->message == "required input in fed by a disabled node");
	}
	assert_true(p->order().empty());
}

static void test_unconnected_required_input_disables(void**)
{
	fixture f;
	auto    add  = f.node(add_id);
	auto    sink = f.node(sink_id);
	auto    src  = f.node(source_id);
	f.g->connect({add, "out"}, {sink, "in"});
	auto p = f.compile_now();
	assert_int_equal(p->disabled().size(), 2);
	auto* d = diag_of(*p, add);
	assert_non_null(d);
	assert_true(d->message == "required input in unconnected");
	d = diag_of(*p, sink);
	assert_non_null(d);
	assert_true(d->message == "required input in fed by a disabled node");
	assert_true(p->order() == std::vector<node_id>({src}));
}

static void test_instances_survive_recompile(void**)
{
	auto c        = core::create(core::options{"config", "cache"});
	auto add_type = knurbs::make<fake_add>();
	c->registry().add(add_type);
	c->registry().add(knurbs::make<fake_source>());
	auto g     = graph::create(c, fakes_detail::pipeline_id);
	auto store = instance_store::create();
	auto add   = g->add_node(add_id, add_settings(1));
	auto src   = g->add_node(source_id, knurbs::data::create());
	g->connect({src, "out"}, {add, "in"});
	compile(*g->snapshot(), c->registry(), *store);
	auto first = store->find(add);
	assert_non_null(first.get());
	assert_int_equal(added_by(first), 1);
	int updates = add_type->stats->update; // create() applies the settings once

	// Unrelated edit: same instance, no update().
	g->add_node(source_id, knurbs::data::create());
	compile(*g->snapshot(), c->registry(), *store);
	assert_true(store->find(add).get() == first.get());
	assert_int_equal(add_type->stats->update, updates);

	// Changed settings: same instance, and compiling does not update() it (a plan may still be running it; the
	// executor applies the settings when a plan with them reaches the node).
	g->set_settings(add, add_settings(7));
	auto p = compile(*g->snapshot(), c->registry(), *store);
	assert_true(p->disabled().empty());
	assert_true(store->find(add).get() == first.get());
	assert_int_equal(add_type->stats->update, updates);
	assert_int_equal(added_by(first), 1);
}

static void test_type_change_recreates_instance(void**)
{
	// The registered type behind a node's type ID is replaced (as when its module is reloaded): the instance of the old
	// type must not be kept.
	auto c = core::create(core::options{"config", "cache"});
	c->registry().add(knurbs::make<fake_add>(), "m");
	auto g     = graph::create(c, fakes_detail::pipeline_id);
	auto store = instance_store::create();
	auto node  = g->add_node(add_id, add_settings(3));
	compile(*g->snapshot(), c->registry(), *store);
	auto first = store->find(node);
	assert_non_null(first.get());

	compile(*g->snapshot(), c->registry(), *store);
	assert_true(store->find(node).get() == first.get());

	c->registry().remove_module("m");
	c->registry().add(knurbs::make<fake_add>(), "m");
	compile(*g->snapshot(), c->registry(), *store);
	auto second = store->find(node);
	assert_non_null(second.get());
	assert_true(second.get() != first.get());
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_compile_linear_order),
		cmocka_unit_test(test_cycle_rejected),
		cmocka_unit_test(test_long_cycle_rejected),
		cmocka_unit_test(test_self_loop_rejected),
		cmocka_unit_test(test_cycle_through_previous_frame_ok),
		cmocka_unit_test(test_missing_type_disables_downstream),
		cmocka_unit_test(test_unconnected_required_input_disables),
		cmocka_unit_test(test_instances_survive_recompile),
		cmocka_unit_test(test_type_change_recreates_instance),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
