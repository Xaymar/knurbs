#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/domain.hpp"
#include "knurbs/graph/types.hpp"

#include "test.hpp"

using knurbs::core;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	core::options test_options()
	{
		return core::options{"config", "cache"};
	}

	class fake_format final : public format {
		std::string type_;
		int         id_;

		public:
		fake_format(std::string type, int id) : type_(std::move(type)), id_(id) {}
		std::string_view type() const noexcept override
		{
			return type_;
		}
		bool equals(const format& other) const noexcept override
		{
			auto* o = dynamic_cast<const fake_format*>(&other);
			return o && o->id_ == id_;
		}
		std::string describe() const override
		{
			return type_ + "#" + std::to_string(id_);
		}
	};

	class fake_converter final : public converter {
		public:
		std::string node_type_id() const override
		{
			return "com.example.convert";
		}
		ref<knurbs::data> settings(const format& from, const format& to) const override
		{
			if (!from.equals(to)) {
				return knurbs::data::create();
			}
			return {};
		}
	};

} // namespace

static void test_pipeline_domain_types(void**)
{
	auto c = core::create(test_options());
	auto d = pipeline_domain(*c);
	assert_true(d->id() == "com.xaymar.knurbs.graph.pipeline");
	for (auto t : {"video-gpu", "video-cpu", "audio", "packets", "control"}) {
		assert_true(d->has_type(t));
		assert_true(d->in_class(t, "any"));
	}
	assert_false(d->has_type("numeric"));
	assert_true(d->in_class("video-gpu", "video"));
	assert_true(d->in_class("video-cpu", "video"));
	assert_false(d->in_class("audio", "video"));
	assert_false(d->has_type("video-list"));
	assert_false(d->in_class("list.video-gpu", "video"));
	assert_ptr_equal(pipeline_domain(*c).get(), d.get());
	assert_ptr_equal(c->graph_domains().find("com.xaymar.knurbs.graph.pipeline").get(), d.get());
}

static void test_domain_classes(void**)
{
	auto d = domain::create("com.example.test");
	d->add_type("int", {"numeric"});
	d->add_type("float", {"numeric"});
	d->add_type("float2", {"vector"});
	assert_true(d->in_class("int", "numeric"));
	assert_true(d->in_class("float", "numeric"));
	assert_false(d->in_class("float2", "numeric"));
	assert_true(d->in_class("float2", "vector"));
	assert_true(d->in_class("float2", "any"));
	assert_false(d->in_class("nope", "any"));
	KNURBS_ASSERT_THROWS(d->add_type("Bad Type"), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(d->add_type("ok", {"Bad Class"}), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(d->add_type("int"), knurbs::error::already_exists);
	KNURBS_ASSERT_THROWS(domain::create("nodots"), knurbs::error::invalid_argument);
}

static void test_domain_frozen(void**)
{
	auto d = domain::create("com.example.test");
	d->add_type("a");
	d->add_type("b");
	detail::freeze(*d);
	KNURBS_ASSERT_THROWS(d->add_type("c"), knurbs::error::unsupported);
	assert_false(d->has_type("c"));
	// Bridges and converters may still be set.
	d->set_bridge("a", "b", "com.example.bridge");
	d->set_converter("a", knurbs::make<fake_converter>());
	assert_true(d->bridge("a", "b").value() == "com.example.bridge");
}

static void test_domain_duplicate_id(void**)
{
	auto c = core::create(test_options());
	c->graph_domains().add(domain::create("com.example.test"));
	KNURBS_ASSERT_THROWS(c->graph_domains().add(domain::create("com.example.test")), knurbs::error::already_exists);
	KNURBS_ASSERT_THROWS(c->graph_domains().add(domain::create("com.xaymar.knurbs.graph.pipeline")), knurbs::error::already_exists);
	KNURBS_ASSERT_THROWS(c->graph_domains().add({}), knurbs::error::invalid_argument);
	assert_true(static_cast<bool>(c->graph_domains().find("com.example.test")));
	assert_false(static_cast<bool>(c->graph_domains().find("com.example.other")));
}

static void test_domain_bridges_and_converters(void**)
{
	auto d = domain::create("com.example.test");
	d->add_type("cpu");
	d->add_type("gpu");
	assert_false(d->bridge("cpu", "gpu").has_value());
	d->set_bridge("cpu", "gpu", "com.example.upload");
	d->set_bridge("gpu", "cpu", "com.example.download");
	assert_true(d->bridge("cpu", "gpu").value() == "com.example.upload");
	assert_true(d->bridge("gpu", "cpu").value() == "com.example.download");
	assert_false(d->bridge("cpu", "cpu").has_value());
	KNURBS_ASSERT_THROWS(d->set_bridge("cpu", "nope", "com.example.x"), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(d->set_bridge("cpu", "gpu", "x"), knurbs::error::invalid_argument);

	assert_false(static_cast<bool>(d->converter_for("cpu")));
	auto conv = knurbs::make<fake_converter>();
	d->set_converter("cpu", conv);
	assert_ptr_equal(d->converter_for("cpu").get(), conv.get());
	assert_false(static_cast<bool>(d->converter_for("gpu")));
	KNURBS_ASSERT_THROWS(d->set_converter("nope", conv), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(d->set_converter("cpu", {}), knurbs::error::invalid_argument);

	fake_format a("cpu", 1), b("cpu", 2);
	assert_true(static_cast<bool>(conv->settings(a, b)));
	assert_false(static_cast<bool>(conv->settings(a, a)));
}

static port_set make_ports()
{
	port_set ports;
	port_group single;
	single.name    = "main";
	single.inputs  = {{"in", {"video-gpu", "", ""}}};
	single.outputs = {{"out", {"video-gpu", "", ""}}};
	ports.groups.push_back(single);
	port_group layer;
	layer.name    = "layer";
	layer.count   = arity::variadic;
	layer.inputs  = {{"video", {"video-gpu", "", ""}}, {"audio", {"audio", "", ""}}};
	ports.groups.push_back(layer);
	port_group operands;
	operands.name   = "operands";
	operands.count  = arity::variadic;
	operands.inputs = {{"operands", {"", "t", ""}}};
	ports.groups.push_back(operands);
	return ports;
}

static void test_port_keys(void**)
{
	assert_true(port_key("in", {}, "in") == "in");
	assert_true(port_key("layer", 3, "video") == "layer.3.video");
	assert_true(port_key("operands", 2, "operands") == "operands.2");

	auto ports = make_ports();
	auto r1    = parse_port_key(ports, "in");
	assert_true(r1.has_value());
	assert_true(r1->group == "main" && !r1->slot && r1->port == "in");
	auto r2 = parse_port_key(ports, "layer.3.video");
	assert_true(r2.has_value());
	assert_true(r2->group == "layer" && r2->slot == 3u && r2->port == "video");
	auto r3 = parse_port_key(ports, "operands.2");
	assert_true(r3.has_value());
	assert_true(r3->group == "operands" && r3->slot == 2u && r3->port == "operands");

	assert_false(parse_port_key(ports, "layer.x.video").has_value());
	assert_false(parse_port_key(ports, "layer.3.nope").has_value());
	assert_false(parse_port_key(ports, "layer.3").has_value());
	assert_false(parse_port_key(ports, "layer.03.video").has_value());
	assert_false(parse_port_key(ports, "operands.2.operands").has_value());
	assert_false(parse_port_key(ports, "nope").has_value());
	assert_false(parse_port_key(ports, "").has_value());
}

static void test_tick_time_aligned_rates(void**)
{
	for (std::int64_t k = 0; k <= 600; ++k) {
		assert_true(tick_time({30, 1}, k) == tick_time({60, 1}, 2 * k));
	}
	assert_true(tick_time({60000, 1001}, 1) == 16683333);
	assert_true(tick_time({60, 1}, 0) == 0);
	assert_true(tick_time({60, 1}, 1) == 16666666);
}

static void test_tick_time_large_k(void**)
{
	// 2^34 * 1e9 does not fit 64 bits.
	assert_true(tick_time({60, 1}, 1LL << 34) == 286331153066666666LL);
	// 2^40 ticks of 60 per second is 1.8e19 ns, more than a timestamp holds.
	KNURBS_ASSERT_THROWS(tick_time({60, 1}, 1LL << 40), knurbs::error::out_of_range);
}

static void test_tick_index_round_trip(void**)
{
	for (rate r : {rate{60, 1}, rate{50, 1}, rate{60000, 1001}}) {
		for (std::int64_t k : {0LL, 1LL, 2LL, 3LL, 59LL, 60LL, 1001LL, 600000LL, 1LL << 34}) {
			assert_true(tick_index_at_or_before(r, tick_time(r, k)) == k);
			assert_true(tick_index_at_or_before(r, tick_time(r, k) + 1) == k);
		}
	}
	// Just before a tick belongs to the tick before.
	assert_true(tick_index_at_or_before({60, 1}, tick_time({60, 1}, 5) - 1) == 4);
}

static void test_value_list_bounds(void**)
{
	auto fmt  = knurbs::make<fake_format>("audio", 1);
	auto list = value_list::create({value{{}, fmt}, value{}});
	assert_int_equal(list->size(), 2);
	assert_ptr_equal(list->at(0).fmt.get(), fmt.get());
	assert_false(static_cast<bool>(list->at(1).payload));
	KNURBS_ASSERT_THROWS(list->at(list->size()), knurbs::error::out_of_range);
	assert_int_equal(value_list::create({})->size(), 0);
}

static void test_rate_invalid(void**)
{
	KNURBS_ASSERT_THROWS(tick_time({0, 1}, 1), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(tick_time({60, 0}, 1), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(tick_time({60, 1}, -1), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(tick_index_at_or_before({0, 1}, 1), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(tick_index_at_or_before({60, 0}, 1), knurbs::error::invalid_argument);
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_pipeline_domain_types),
		cmocka_unit_test(test_domain_classes),
		cmocka_unit_test(test_domain_frozen),
		cmocka_unit_test(test_domain_duplicate_id),
		cmocka_unit_test(test_domain_bridges_and_converters),
		cmocka_unit_test(test_port_keys),
		cmocka_unit_test(test_tick_time_aligned_rates),
		cmocka_unit_test(test_tick_time_large_k),
		cmocka_unit_test(test_tick_index_round_trip),
		cmocka_unit_test(test_value_list_bounds),
		cmocka_unit_test(test_rate_invalid),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
