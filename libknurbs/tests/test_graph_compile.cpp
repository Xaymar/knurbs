#include <algorithm>
#include <string>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/graph.hpp"

#include "instance-store.hpp"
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
	fixture f;
	auto    add = f.node(add_id, add_settings(1));
	auto    src = f.node(source_id);
	f.g->connect({src, "out"}, {add, "in"});
	f.compile_now();
	auto first = f.store->find(add);
	assert_non_null(first.get());
	assert_int_equal(added_by(first), 1);

	// Unrelated edit: same instance, still the old settings.
	f.node(source_id);
	f.compile_now();
	assert_true(f.store->find(add).get() == first.get());
	assert_int_equal(added_by(first), 1);

	// Changed settings: same instance, updated.
	f.g->set_settings(add, add_settings(7));
	f.compile_now();
	assert_true(f.store->find(add).get() == first.get());
	assert_int_equal(added_by(first), 7);
}

static void test_type_change_recreates_instance(void**)
{
	// A node's type cannot change through the graph, so the store is driven directly.
	fixture            f;
	auto               store = knurbs::make<detail::instance_store_impl>();
	fake_add           add_type;
	fake_source        source_type;
	auto               settings = add_settings(3);
	auto               id       = knurbs::uuid::generate();
	auto               first    = store->acquire(id, "com.example.fake.add", add_type, *settings);
	assert_true(store->acquire(id, "com.example.fake.add", add_type, *settings).get() == first.get());
	auto second = store->acquire(id, "com.example.fake.source", source_type, *settings);
	assert_true(second.get() != first.get());
	assert_true(store->find(id).get() == second.get());
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_compile_linear_order),
		cmocka_unit_test(test_cycle_rejected),
		cmocka_unit_test(test_self_loop_rejected),
		cmocka_unit_test(test_cycle_through_previous_frame_ok),
		cmocka_unit_test(test_missing_type_disables_downstream),
		cmocka_unit_test(test_unconnected_required_input_disables),
		cmocka_unit_test(test_instances_survive_recompile),
		cmocka_unit_test(test_type_change_recreates_instance),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
