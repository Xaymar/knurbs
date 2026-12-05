#include <string>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/domain.hpp"
#include "knurbs/graph/graph.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::data;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* const_id  = "com.example.fake.const";
	constexpr const char* pack_id   = "com.example.lists.pack";
	constexpr const char* unpack_id = "com.example.lists.unpack";
	constexpr const char* wrap_id   = "com.example.lists.wrap";
	constexpr const char* upload_id = "com.example.fake.upload";

	// numbers domain: items of t (numeric, a variadic group) into `out`, a list of t. Reports the list format of its
	// items' formats.
	class fake_pack final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			public:
			using fake_instance::fake_instance;
			format_map output_formats(const format_map& inputs, const data&) override
			{
				std::vector<ref<format>> items;
				for (auto& [key, f] : inputs) {
					items.push_back(f);
				}
				if (items.empty()) {
					return {};
				}
				auto type = list_type(items.front()->type());
				return {{"out", list_format::create(std::move(type), std::move(items))}};
			}
			value_map process(process_context&) override
			{
				return {};
			}
		};

		public:
		fake_pack() : fake_type(pack_id, fakes_detail::numbers_domain_id) {}
		port_set ports(const data&) const override
		{
			port_group g;
			g.name         = "items";
			g.count        = arity::variadic;
			g.auto_shrink  = true;
			g.inputs       = {port_decl{"items", type_expr{{}, "t", "numeric"}, true}};
			port_group out = fakes_detail::single({}, {port_decl{"out", type_expr{{}, "t", "numeric", true}, true}});
			return {{g, out}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats);
			inst->update(settings);
			return inst;
		}
	};

	// Any domain: `in`, a list of t, to `out` of t.
	class fake_unpack final : public fakes_detail::ports_only_type {
		public:
		fake_unpack() : ports_only_type(unpack_id, "") {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({port_decl{"in", type_expr{{}, "t", {}, true}, true}}, {port_decl{"out", type_expr{{}, "t", {}}, true}})}};
		}
	};

	// Any domain: `in` of t to `out`, a list of t.
	class fake_wrap final : public fakes_detail::ports_only_type {
		public:
		fake_wrap() : ports_only_type(wrap_id, "") {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({port_decl{"in", type_expr{{}, "t", {}}, true}}, {port_decl{"out", type_expr{{}, "t", {}, true}, true}})}};
		}
	};

	struct fixture {
		ref<core>           c = core::create(core::options{"config", "cache"});
		ref<graph>          g;
		ref<instance_store> store = instance_store::create();

		explicit fixture(const char* domain_id = fakes_detail::numbers_domain_id)
		{
			register_fakes(*c);
			c->registry().add(knurbs::make<fake_pack>());
			c->registry().add(knurbs::make<fake_unpack>());
			c->registry().add(knurbs::make<fake_wrap>());
			g = graph::create(c, domain_id);
		}

		node_id constant(std::string_view type)
		{
			auto settings = data::create();
			settings->set_string("type", type);
			return g->add_node(const_id, settings);
		}
		node_id node(const char* type)
		{
			return g->add_node(type, data::create());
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

// --- list types ---

static void test_list_type_names(void**)
{
	assert_true(list_type("video-gpu") == "list.video-gpu");
	assert_true(list_element("list.video-gpu") == "video-gpu");
	assert_false(list_element("video-gpu").has_value());
	assert_false(list_element("list.").has_value());
	assert_true(list_element("list.list.int") == "list.int");
}

static void test_pipeline_has_list_types(void**)
{
	auto c = core::create(core::options{"config", "cache"});
	auto d = pipeline_domain(*c);
	for (auto t : {"video-gpu", "video-cpu", "audio", "packets", "control"}) {
		auto l = list_type(t);
		assert_true(d->has_type(l));
		assert_true(d->in_class(l, "list"));
		assert_true(d->in_class(l, "any"));
		assert_false(d->in_class(t, "list"));
	}
	// A list belongs to the class list only, whatever its element is in.
	assert_false(d->in_class("list.video-gpu", "video"));
	assert_false(d->has_type("video-list"));
	assert_false(d->has_type("list.list.video-gpu"));
}

// Types added later get their list too, in any domain.
static void test_added_types_get_lists(void**)
{
	auto d = domain::create("com.example.lists");
	d->add_type("int", {"numeric"});
	assert_true(d->has_type("list.int"));
	assert_true(d->in_class("int", "numeric"));
	assert_false(d->in_class("list.int", "numeric"));
	assert_true(d->in_class("list.int", "list"));
	assert_false(d->has_type("list.list.int"));
	// List types are the domain's to make, and the class list is theirs alone.
	KNURBS_ASSERT_THROWS(d->add_type("list.float"), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(d->add_type("float", {"list"}), knurbs::error::invalid_argument);
	assert_false(d->has_type("float"));
	KNURBS_ASSERT_THROWS(d->add_type("list.int"), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(d->add_type("list"), knurbs::error::invalid_argument);
	// No bridges between lists (element-wise conversion is the user's).
	d->add_type("float", {"numeric"});
	KNURBS_ASSERT_THROWS(d->set_bridge("list.int", "list.float", "com.example.convert"), knurbs::error::invalid_argument);
	d->set_bridge("int", "float", "com.example.convert");
}

// --- type variables ---

// A fixed list output binds the variable of a list-of-t input to its element.
static void test_list_binds_element(void**)
{
	fixture f;
	auto    k  = f.constant("list.int");
	auto    up = f.node(unpack_id);
	assert_false(f.g->port_type({up, "in"}).has_value());
	f.g->connect({k, "out"}, {up, "in"});
	assert_true(f.g->port_type({up, "in"}) == "list.int");
	assert_true(f.g->port_type({up, "out"}) == "int");
	for (auto& n : f.g->snapshot()->nodes()) {
		if (n.id == up) {
			assert_true(n.bound_types.at("t") == "int");
		}
	}
}

// An element wired into a list-of-t node binds t too, and its list output then has the list type.
static void test_element_binds_list(void**)
{
	fixture f;
	auto    k    = f.constant("float");
	auto    pack = f.node(pack_id);
	auto    up   = f.node(unpack_id);
	f.g->connect({k, "out"}, {pack, "items.0"});
	assert_true(f.g->port_type({pack, "out"}) == "list.float");
	f.g->connect({pack, "out"}, {up, "in"});
	assert_true(f.g->port_type({up, "out"}) == "float");
}

// From the list side: an unbound list output takes its element type from the list input it feeds.
static void test_list_input_binds_list_output(void**)
{
	fixture f;
	auto    up   = f.node(unpack_id);
	auto    sink = f.g->add_node("com.example.fake.int-sink", data::create());
	f.g->connect({up, "out"}, {sink, "in"});
	assert_true(f.g->port_type({up, "in"}) == "list.int");
	auto pack = f.node(pack_id);
	f.g->connect({pack, "out"}, {up, "in"});
	assert_true(f.g->port_type({pack, "out"}) == "list.int");
	assert_true(f.g->port_type({pack, "items.0"}) == "int");
	// Two unbound ends still can't be connected.
	auto pack2 = f.node(pack_id);
	auto up2   = f.node(unpack_id);
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({pack2, "out"}, {up2, "in"}); })
				== "both ports have an unbound type variable: connect a typed port first");
}

// The constraint on t is on the element; a non-list into a list port is a mismatch; a list of lists is no type.
static void test_list_variable_checks(void**)
{
	fixture f;
	auto    pack = f.node(pack_id);
	auto    up   = f.node(unpack_id);
	auto    v    = f.constant("float2");
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({v, "out"}, {pack, "items.0"}); })
				== "float2 is not numeric");
	auto i = f.constant("int");
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({i, "out"}, {up, "in"}); })
				== "type mismatch: int vs a list");
	// A list is not numeric, so it is no item of a numeric list.
	auto l = f.constant("list.int");
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({l, "out"}, {pack, "items.0"}); })
				== "list.int is not numeric");
	// A declared list of lists is not a type of the domain.
	auto ll = f.constant("list.list.int");
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({ll, "out"}, {up, "in"}); })
				== "not a type: list.list.int");
	assert_true(f.g->snapshot()->wires().empty());
}

// An unconstrained t can hold a list, but not on a node that also has a list-of-t port.
static void test_no_list_of_lists_through_variable(void**)
{
	fixture f;
	auto    inner = f.node(unpack_id);
	auto    sink  = f.g->add_node("com.example.fake.int-sink", data::create());
	f.g->connect({inner, "out"}, {sink, "in"}); // inner.in is a list.int input now
	auto outer = f.node(unpack_id);
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({outer, "out"}, {inner, "in"}); })
				== "a list of lists: list.int");
	assert_false(f.g->port_type({outer, "out"}).has_value());
}

// Lists are never bridged: a list of video-cpu into a list of video-gpu is a mismatch even though video-cpu has a
// bridge to video-gpu.
static void test_no_list_bridge(void**)
{
	fixture f(fakes_detail::pipeline_id);
	pipeline_domain(*f.c)->set_bridge("video-cpu", "video-gpu", upload_id);
	auto src  = f.g->add_node("com.example.fake.source", data::create());
	auto wrap = f.node(wrap_id);
	f.g->connect({src, "out"}, {wrap, "in"});
	assert_true(f.g->port_type({wrap, "out"}) == "list.video-cpu");
	auto up  = f.node(unpack_id);
	auto gpu = f.g->add_node("com.example.fake.gpu-sink", data::create());
	f.g->connect({up, "out"}, {gpu, "in"});
	assert_true(f.g->port_type({up, "in"}) == "list.video-gpu");
	auto before = f.g->snapshot()->nodes().size();
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({wrap, "out"}, {up, "in"}); })
				== "type mismatch: list.video-cpu vs list.video-gpu");
	assert_int_equal(f.g->snapshot()->nodes().size(), before);
}

// The compiler gives a list-of-t output the list type of t: a list format reported there is of the right type.
static void test_compiler_resolves_list_outputs(void**)
{
	fixture f;
	auto    k    = f.constant("int");
	auto    pack = f.node(pack_id);
	auto    up   = f.node(unpack_id);
	auto    sink = f.g->add_node("com.example.fake.int-sink", data::create());
	f.g->connect({k, "out"}, {pack, "items.0"});
	f.g->connect({pack, "out"}, {up, "in"});
	f.g->connect({up, "out"}, {sink, "in"});
	auto p = compile(*f.g->snapshot(), f.c->registry(), *f.store);
	for (auto& d : p->disabled()) {
		print_message("disabled: %s\n", d.message.c_str());
	}
	assert_true(p->disabled().empty());
	auto fmt = p->output_format({pack, "out"});
	assert_non_null(fmt.get());
	assert_string_equal(fmt->describe().c_str(), "list.int[int:rgba]");
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_list_type_names),
		cmocka_unit_test(test_pipeline_has_list_types),
		cmocka_unit_test(test_added_types_get_lists),
		cmocka_unit_test(test_list_binds_element),
		cmocka_unit_test(test_element_binds_list),
		cmocka_unit_test(test_list_input_binds_list_output),
		cmocka_unit_test(test_list_variable_checks),
		cmocka_unit_test(test_no_list_of_lists_through_variable),
		cmocka_unit_test(test_no_list_bridge),
		cmocka_unit_test(test_compiler_resolves_list_outputs),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
