#include <string>

#include "knurbs/core.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/node.hpp"
#include "knurbs/registry.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::ref;
using namespace knurbs::graph;

static void test_node_type_registers_as_node(void**)
{
	auto c = core::create(core::options{"config", "cache"});
	register_fakes(*c);
	bool found = false;
	for (auto& t : c->registry().list(knurbs::type_kind::node)) {
		if (t->id() == "com.example.fake.add") {
			found = true;
		}
	}
	assert_true(found);
	assert_true(c->registry().find("com.example.fake.add")->kind() == knurbs::type_kind::node);
	assert_true(c->registry().list(knurbs::type_kind::service).empty());
}

static void test_default_active_inputs_empty(void**)
{
	auto type     = knurbs::make<fake_add>();
	auto settings = knurbs::data::create();
	auto inst     = type->create(*settings);
	assert_true(inst->active_inputs(tick_info{0, {60, 1}}).empty());

	auto sw = knurbs::make<fake_switch>();
	settings->set_string("pick", "b");
	auto sw_inst = sw->create(*settings);
	auto active  = sw_inst->active_inputs(tick_info{0, {60, 1}});
	assert_int_equal(active.size(), 1);
	assert_true(active[0] == "b");
}

static void test_default_cost_not_expensive(void**)
{
	auto type = knurbs::make<fake_add>();
	auto cost = type->cost(*knurbs::data::create());
	assert_false(cost.expensive);
	assert_true(cost.reason.empty());
	assert_true(type->flags() == node_flags::none);
	assert_false(type->clock_rate(*knurbs::data::create()).has_value());
}

static void test_fake_num_add_ports(void**)
{
	auto type  = knurbs::make<fake_num_add>();
	auto ports = type->ports(*knurbs::data::create());
	assert_int_equal(ports.groups.size(), 2);
	auto& g = ports.groups[0];
	assert_true(g.name == "operands");
	assert_true(g.count == arity::variadic);
	assert_int_equal(g.min, 2);
	assert_true(g.auto_shrink);
	assert_int_equal(g.inputs.size(), 1);
	assert_true(g.inputs[0].name == "operands");
	assert_true(g.inputs[0].type.variable == "t");
	assert_true(g.inputs[0].type.constraint == "numeric");
	assert_true(g.outputs.empty());
	auto& r = ports.groups[1];
	assert_true(r.count == arity::single);
	assert_int_equal(r.outputs.size(), 1);
	assert_true(r.outputs[0].name == "result");
	assert_true(r.outputs[0].type.variable == "t");
}

static void test_numbers_domain(void**)
{
	auto c = core::create(core::options{"config", "cache"});
	auto d = register_numbers_domain(*c);
	assert_true(d->in_class("half", "numeric"));
	assert_true(d->in_class("float2", "vector"));
	assert_false(d->in_class("float2", "numeric"));
}

static void test_fake_clock_root_and_process(void**)
{
	auto sink     = knurbs::make<fake_sink>();
	auto settings = knurbs::data::create();
	assert_true((sink->flags() & node_flags::clock_root) == node_flags::clock_root);
	assert_int_equal(sink->clock_rate(*settings)->num, 60);
	settings->set_int("fps", 30);
	assert_int_equal(sink->clock_rate(*settings)->num, 30);

	auto src  = knurbs::make<fake_source>();
	auto inst = src->create(*settings);
	value_map none;
	process_context ctx(5, none);
	auto out = inst->process(ctx);
	assert_int_equal(src->stats->process.load(), 1);
	assert_int_equal(static_cast<fake_payload&>(*out.at("out").payload).value, 1);
	KNURBS_ASSERT_THROWS(ctx.slot_settings("layer", 0), knurbs::error::not_found);
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_node_type_registers_as_node),
		cmocka_unit_test(test_default_active_inputs_empty),
		cmocka_unit_test(test_default_cost_not_expensive),
		cmocka_unit_test(test_fake_num_add_ports),
		cmocka_unit_test(test_numbers_domain),
		cmocka_unit_test(test_fake_clock_root_and_process),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
