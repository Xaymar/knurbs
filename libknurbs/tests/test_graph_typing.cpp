#include <string>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/graph.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* const_id    = "com.example.fake.const";
	constexpr const char* add_id      = "com.example.fake.num-add";
	constexpr const char* int_sink_id = "com.example.fake.int-sink";

	struct fixture {
		ref<core>  c;
		ref<graph> g;

		fixture() : c(core::create(core::options{"config", "cache"}))
		{
			register_fakes(*c);
			g = graph::create(c, fakes_detail::numbers_domain_id);
		}

		node_id constant(std::string_view type)
		{
			auto settings = knurbs::data::create();
			settings->set_string("type", type);
			return g->add_node(const_id, settings);
		}
		node_id add()
		{
			return g->add_node(add_id, knurbs::data::create());
		}
	};

	template<class E, class F>
	std::string thrown(F&& f)
	{
		try {
			f();
		} catch (const E& e) {
			return e.what();
		} catch (...) {
			return "<other>";
		}
		return "<none>";
	}

} // namespace

static void test_variable_binds_on_first_wire(void**)
{
	fixture f;
	auto    k   = f.constant("int");
	auto    add = f.add();
	assert_false(f.g->port_type({add, "result"}).has_value());
	assert_true(f.g->port_type({k, "out"}) == "int");
	f.g->connect({k, "out"}, {add, "operands.0"});
	assert_true(f.g->port_type({add, "result"}) == "int");
	assert_true(f.g->port_type({add, "operands.1"}) == "int");
	auto s = f.g->snapshot();
	for (auto& n : s->nodes()) {
		if (n.id == add) {
			assert_true(n.bound_types.at("t") == "int");
		}
	}
	KNURBS_ASSERT_THROWS(f.g->port_type({add, "nope"}), knurbs::error::invalid_argument);
}

static void test_same_type_only(void**)
{
	fixture f;
	auto    ki  = f.constant("int");
	auto    kf  = f.constant("float");
	auto    add = f.add();
	f.g->connect({ki, "out"}, {add, "operands.0"});
	auto rev = f.g->revision();
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({kf, "out"}, {add, "operands.1"}); })
				== "type mismatch: float vs int");
	assert_int_equal(f.g->revision(), rev);
	// The rejected wire to a new slot leaves no slot behind.
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({kf, "out"}, {add, "operands.2"}); })
				== "type mismatch: float vs int");
	assert_int_equal(f.g->slot_count(add, "operands"), 2);
}

static void test_constraint_enforced(void**)
{
	fixture f;
	auto    k   = f.constant("float2");
	auto    add = f.add();
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({k, "out"}, {add, "operands.0"}); })
				== "float2 is not numeric");
	assert_false(f.g->port_type({add, "result"}).has_value());
	assert_true(f.g->snapshot()->wires().empty());
}

static void test_variable_unbinds(void**)
{
	fixture f;
	auto    ki  = f.constant("int");
	auto    kf  = f.constant("float");
	auto    add = f.add();
	f.g->connect({ki, "out"}, {add, "operands.0"});
	f.g->disconnect({add, "operands.0"});
	assert_false(f.g->port_type({add, "result"}).has_value());
	f.g->connect({kf, "out"}, {add, "operands.1"});
	assert_true(f.g->port_type({add, "result"}) == "float");
}

static void test_chain_binds_through(void**)
{
	fixture f;
	auto    k    = f.constant("double");
	auto    add1 = f.add();
	auto    add2 = f.add();
	f.g->connect({k, "out"}, {add1, "operands.0"});
	f.g->connect({add1, "result"}, {add2, "operands.0"});
	assert_true(f.g->port_type({add2, "result"}) == "double");
	// Unbinding add1 does not unbind add2, which still has a wire on a port of `t`.
	f.g->disconnect({add1, "operands.0"});
	assert_true(f.g->port_type({add2, "result"}) == "double");
	assert_true(f.g->port_type({add1, "result"}) == "double");
}

static void test_two_unbound_variables_rejected(void**)
{
	fixture f;
	auto    add1 = f.add();
	auto    add2 = f.add();
	auto    msg  = thrown<knurbs::error::invalid_argument>([&] { f.g->connect({add1, "result"}, {add2, "operands.0"}); });
	assert_true(msg.find("connect a typed port first") != std::string::npos);
	assert_true(f.g->snapshot()->wires().empty());
}

static void test_output_bound_variable_limits_inputs(void**)
{
	fixture f;
	auto    add  = f.add();
	auto    sink = f.g->add_node(int_sink_id, knurbs::data::create());
	auto    kf   = f.constant("float");
	f.g->connect({add, "result"}, {sink, "in"});
	assert_true(f.g->port_type({add, "operands.0"}) == "int");
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({kf, "out"}, {add, "operands.0"}); })
				== "type mismatch: float vs int");
}

static void test_settings_type_change_drops_wire(void**)
{
	fixture f;
	auto    ki   = f.constant("int");
	auto    add1 = f.add();
	auto    add2 = f.add();
	f.g->connect({ki, "out"}, {add1, "operands.0"});
	f.g->connect({add1, "result"}, {add2, "operands.0"});
	auto settings = knurbs::data::create();
	settings->set_string("type", "float");
	f.g->set_settings(ki, settings);
	// The const now gives float: its wire into add1 (bound to int through add2) is dropped.
	assert_int_equal(f.g->snapshot()->wires().size(), 1);
	assert_true(f.g->port_type({ki, "out"}) == "float");
	assert_true(f.g->port_type({add1, "result"}) == "int");
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_variable_binds_on_first_wire),
		cmocka_unit_test(test_same_type_only),
		cmocka_unit_test(test_constraint_enforced),
		cmocka_unit_test(test_variable_unbinds),
		cmocka_unit_test(test_chain_binds_through),
		cmocka_unit_test(test_two_unbound_variables_rejected),
		cmocka_unit_test(test_output_bound_variable_limits_inputs),
		cmocka_unit_test(test_settings_type_change_drops_wire),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
