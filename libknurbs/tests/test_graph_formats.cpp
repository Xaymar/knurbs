#include <algorithm>
#include <string>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/domain.hpp"
#include "knurbs/graph/graph.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* source_id  = "com.example.fake.source";
	constexpr const char* add_id     = "com.example.fake.add";
	constexpr const char* sink_id    = "com.example.fake.sink";
	constexpr const char* convert_id = "com.example.fake.convert";
	constexpr const char* wrong_id   = "com.example.fake.wrong-type";
	constexpr const char* gpu_sink   = "com.example.fake.gpu-sink";

	struct fixture {
		ref<core>           c = core::create(core::options{"config", "cache"});
		ref<graph>          g;
		ref<instance_store> store = instance_store::create();

		fixture()
		{
			register_fakes(*c);
			g = graph::create(c, fakes_detail::pipeline_id);
		}

		node_id node(const char* type, const char* key = nullptr, const char* value = nullptr)
		{
			auto d = knurbs::data::create();
			if (key) {
				d->set_string(key, value);
			}
			return g->add_node(type, d);
		}

		ref<plan> compile_now()
		{
			return compile(*g->snapshot(), c->registry(), *store);
		}

		void set_converter(std::string refuse = {})
		{
			pipeline_domain(*c)->set_converter("video-cpu", knurbs::make<fake_converter>(std::move(refuse)));
		}
	};

	const diagnostic* diag_of(const plan& p, node_id n)
	{
		for (auto& d : p.disabled()) {
			if (d.node == n) {
				return &d;
			}
		}
		return nullptr;
	}

	// source (rgba) -> sink wanting hdr.
	struct mismatched : fixture {
		node_id src  = node(source_id, "format", "rgba");
		node_id sink = node(sink_id, "wants", "hdr");

		mismatched()
		{
			g->connect({src, "out"}, {sink, "in"});
		}
	};

} // namespace

static void test_formats_propagate(void**)
{
	fixture f;
	auto    src = f.node(source_id, "format", "hdr");
	auto    add = f.node(add_id);
	f.g->connect({src, "out"}, {add, "in"});
	auto p = f.compile_now();
	assert_true(p->disabled().empty());
	auto fmt = p->output_format({add, "out"});
	assert_non_null(fmt.get());
	assert_true(fmt->describe() == "video-cpu:hdr");
	assert_null(p->output_format({add, "nope"}).get());
	auto wires = p->wires();
	assert_int_equal(wires.size(), 1);
	assert_true(wires[0].from.node == src && wires[0].to.node == add);
	assert_true(wires[0].fmt->describe() == "video-cpu:hdr");
}

static void test_mismatch_disables_consumer(void**)
{
	mismatched f;
	auto       p = f.compile_now();
	auto*      d = diag_of(*p, f.sink);
	assert_non_null(d);
	assert_true(d->message == "format mismatch on in: video-cpu:rgba vs video-cpu:hdr");
	assert_null(diag_of(*p, f.src));
	auto m = p->mismatches();
	assert_int_equal(m.size(), 1);
	assert_true(m[0].input.node == f.sink && m[0].input.port == "in");
	assert_true(m[0].offered->describe() == "video-cpu:rgba");
	assert_true(m[0].wanted->describe() == "video-cpu:hdr");
	assert_true(p->order() == std::vector<node_id>({f.src}));
	assert_int_equal(f.g->snapshot()->nodes().size(), 2);
}

static void test_mismatch_propagates_downstream(void**)
{
	fixture f;
	auto    src  = f.node(source_id, "format", "rgba");
	auto    add  = f.node(add_id, "wants", "hdr");
	auto    sink = f.node(sink_id);
	f.g->connect({src, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {sink, "in"});
	auto p = f.compile_now();
	assert_non_null(diag_of(*p, add));
	assert_non_null(diag_of(*p, sink));
	assert_int_equal(p->mismatches().size(), 1);
	assert_true(p->order() == std::vector<node_id>({src}));
}

static void test_explicit_convert_node_fixes_mismatch(void**)
{
	fixture f;
	auto    src  = f.node(source_id, "format", "rgba");
	auto    conv = f.node(convert_id);
	auto    sink = f.node(sink_id, "wants", "hdr");
	f.g->connect({src, "out"}, {conv, "in"});
	f.g->connect({conv, "out"}, {sink, "in"});
	auto p = f.compile_now();
	assert_true(p->disabled().empty());
	assert_true(p->mismatches().empty());
	assert_true(p->order() == std::vector<node_id>({src, conv, sink}));
}

static void test_insert_conversions(void**)
{
	mismatched f;
	f.set_converter();
	auto p        = f.compile_now();
	auto revision = f.g->revision();
	auto inserted = f.g->insert_conversions(*p);
	assert_int_equal(inserted.size(), 1);
	assert_int_equal(f.g->revision(), revision + 1);

	auto snap = f.g->snapshot();
	assert_int_equal(snap->nodes().size(), 3);
	assert_int_equal(snap->wires().size(), 2);
	auto& rec = *std::ranges::find(snap->nodes(), inserted[0], &node_record::id);
	assert_true(rec.type_id == convert_id);
	assert_true(rec.settings->get_bool("auto-inserted"));
	assert_true(snap->wires()[0].from == snap->pin_of({f.src, "out"}).value());
	auto into = snap->endpoint_of(snap->wires()[0].to).value();
	assert_true(into.node == inserted[0] && into.port == "in");
	auto from = snap->endpoint_of(snap->wires()[1].from).value();
	assert_true(from.node == inserted[0] && from.port == "out");
	assert_true(snap->wires()[1].to == snap->pin_of({f.sink, "in"}).value());

	auto again = f.compile_now();
	assert_true(again->disabled().empty());
	assert_true(again->mismatches().empty());
	assert_true(f.g->insert_conversions(*again).empty());
}

static void test_insert_conversions_without_converter(void**)
{
	mismatched f;
	auto       p = f.compile_now();
	assert_true(f.g->insert_conversions(*p).empty());
	assert_int_equal(f.g->snapshot()->nodes().size(), 2);
	assert_non_null(diag_of(*f.compile_now(), f.sink));
}

static void test_insert_conversions_empty_settings(void**)
{
	mismatched f;
	f.set_converter("hdr");
	auto p        = f.compile_now();
	auto revision = f.g->revision();
	assert_true(f.g->insert_conversions(*p).empty());
	assert_int_equal(f.g->revision(), revision);
	assert_non_null(diag_of(*f.compile_now(), f.sink));
}

static void test_insert_conversions_stale_plan(void**)
{
	mismatched f;
	f.set_converter();
	auto p = f.compile_now();
	f.g->disconnect({f.sink, "in"});
	auto revision = f.g->revision();
	assert_true(f.g->insert_conversions(*p).empty());
	assert_int_equal(f.g->revision(), revision);
	assert_int_equal(f.g->snapshot()->nodes().size(), 2);
}

static void test_wrong_reported_type_disables_producer(void**)
{
	fixture f;
	auto    bad  = f.node(wrong_id);
	auto    sink = f.node(gpu_sink);
	f.g->connect({bad, "out"}, {sink, "in"});
	auto  p = f.compile_now();
	auto* d = diag_of(*p, bad);
	assert_non_null(d);
	assert_true(d->message == "reported format of type video-cpu on a video-gpu port");
	assert_non_null(diag_of(*p, sink));
	assert_null(p->output_format({bad, "out"}).get());
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_formats_propagate),
		cmocka_unit_test(test_mismatch_disables_consumer),
		cmocka_unit_test(test_mismatch_propagates_downstream),
		cmocka_unit_test(test_explicit_convert_node_fixes_mismatch),
		cmocka_unit_test(test_insert_conversions),
		cmocka_unit_test(test_insert_conversions_without_converter),
		cmocka_unit_test(test_insert_conversions_empty_settings),
		cmocka_unit_test(test_insert_conversions_stale_plan),
		cmocka_unit_test(test_wrong_reported_type_disables_producer),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
