#include <algorithm>
#include <atomic>
#include <stdexcept>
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
	constexpr const char* mix_id     = "com.example.fake.mix";
	constexpr const char* flex_id    = "com.example.fake.flex-convert";
	constexpr const char* prev_id    = "com.xaymar.knurbs.graph.previous-frame";

	// A convert node type whose ports() throws on call number `throw_on` (0: never), and that has ports `x` and `y`
	// instead of `in` and `out` when its settings have `odd`.
	class flex_convert final : public fakes_detail::ports_only_type {
		int                      throw_on_;
		mutable std::atomic<int> calls_{0};

		public:
		explicit flex_convert(int throw_on) : ports_only_type(flex_id, fakes_detail::pipeline_id), throw_on_(throw_on) {}
		port_set ports(const knurbs::data& settings) const override
		{
			if (++calls_ == throw_on_) {
				throw std::runtime_error("flex_convert");
			}
			if (fakes_detail::bool_or(settings, "odd", false)) {
				return {{fakes_detail::single({fakes_detail::port("x", "video-cpu")}, {fakes_detail::port("y", "video-cpu")})}};
			}
			return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
		}
	};

	// Makes flex_convert nodes (with `odd` set when converting to the format odd). settings() calls back into the
	// graph: it takes a snapshot, and disconnects the input `cut` when that is set.
	class flex_converter final : public converter {
		knurbs::weak<graph>       graph_;
		endpoint                  cut_;
		mutable std::atomic<bool> cut_done_{false};

		public:
		mutable std::atomic<int> snapshots{0};

		flex_converter(const ref<graph>& g, endpoint cut) : graph_(g), cut_(std::move(cut)) {}
		std::string node_type_id() const override
		{
			return flex_id;
		}
		ref<knurbs::data> settings(const format& from, const format& to) const override
		{
			if (auto g = graph_.lock()) {
				if (g->snapshot()) {
					++snapshots;
				}
				if (!cut_.port.empty() && !cut_done_.exchange(true)) {
					g->disconnect(cut_);
				}
			}
			auto d = knurbs::data::create();
			d->set_string("wants", dynamic_cast<const fake_format&>(from).name());
			d->set_string("format", dynamic_cast<const fake_format&>(to).name());
			if (dynamic_cast<const fake_format&>(to).name() == "odd") {
				d->set_bool("odd", true);
			}
			return d;
		}
	};

	// in (optional) -> out (video-cpu). Its formats come from the settings it is asked with (`format` for the output, `wants` for the
	// input, empty: the offered one), never from update(), which does nothing.
	constexpr const char* settings_formats_id = "com.example.settings-formats";
	class settings_formats final : public fakes_detail::fake_type {
		class instance final : public node_instance {
			public:
			void       update(const knurbs::data&) override {}
			format_map output_formats(const format_map&, const knurbs::data& settings) override
			{
				return {{"out", knurbs::make<fake_format>("video-cpu", fakes_detail::string_or(settings, "format", "rgba"))}};
			}
			ref<format> wanted_format(std::string_view, const ref<format>& offered, const knurbs::data& settings) override
			{
				auto wants = fakes_detail::string_or(settings, "wants", "");
				return wants.empty() || !offered ? offered : knurbs::make<fake_format>(std::string(offered->type()), wants);
			}
			value_map process(process_context&) override
			{
				return {};
			}
		};

		public:
		settings_formats() : fake_type(settings_formats_id, fakes_detail::pipeline_id) {}
		port_set ports(const knurbs::data&) const override
		{
			return {{fakes_detail::single({port_decl{"in", type_expr{"video-cpu", {}, {}}, false}}, {fakes_detail::port("out", "video-cpu")})}};
		}
		ref<node_instance> create(const knurbs::data&) const override
		{
			return knurbs::make<instance>();
		}
	};

	ref<knurbs::data> settings_of(const char* key, const char* value)
	{
		auto d = knurbs::data::create();
		d->set_string(key, value);
		return d;
	}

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

	// Two sources (rgba), each into a sink; the first wants hdr, the second `second_wants`.
	struct two_mismatches : fixture {
		node_id src1;
		node_id src2;
		node_id sink1;
		node_id sink2;
		ref<flex_converter> conv;

		two_mismatches(int throw_on, const char* second_wants, bool cut_second = false)
		{
			c->registry().add(knurbs::make<flex_convert>(throw_on));
			src1  = node(source_id, "format", "rgba");
			src2  = node(source_id, "format", "rgba");
			sink1 = node(sink_id, "wants", "hdr");
			sink2 = node(sink_id, "wants", second_wants);
			g->connect({src1, "out"}, {sink1, "in"});
			g->connect({src2, "out"}, {sink2, "in"});
			conv = knurbs::make<flex_converter>(g, cut_second ? endpoint{sink2, "in"} : endpoint{});
			pipeline_domain(*c)->set_converter("video-cpu", conv);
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

static void test_insert_conversions_is_atomic(void**)
{
	two_mismatches f(2, "hdr");
	auto           p = f.compile_now();
	assert_int_equal(p->mismatches().size(), 2);
	auto revision = f.g->revision();
	bool threw    = false;
	try {
		f.g->insert_conversions(*p);
	} catch (const std::runtime_error&) {
		threw = true;
	}
	assert_true(threw);
	assert_int_equal(f.g->revision(), revision);
	auto snap = f.g->snapshot();
	assert_int_equal(snap->nodes().size(), 4);
	assert_int_equal(snap->wires().size(), 2);
}

static void test_insert_conversions_skips_converter_without_ports(void**)
{
	two_mismatches f(0, "odd");
	auto           p        = f.compile_now();
	auto           revision = f.g->revision();
	auto           inserted = f.g->insert_conversions(*p);
	assert_int_equal(inserted.size(), 1);
	assert_int_equal(f.g->revision(), revision + 1);
	auto snap = f.g->snapshot();
	assert_int_equal(snap->nodes().size(), 5);
	assert_int_equal(snap->wires().size(), 3);
	auto into = snap->endpoint_of(std::ranges::find(snap->wires(), snap->pin_of({f.sink1, "in"}).value(), &wire_record::to)->from);
	assert_true(into.value().node == inserted[0]);

	auto again = f.compile_now();
	assert_null(diag_of(*again, f.sink1));
	assert_non_null(diag_of(*again, f.sink2));
}

static void test_insert_conversions_converter_calls_graph(void**)
{
	two_mismatches f(0, "hdr");
	auto           p        = f.compile_now();
	auto           inserted = f.g->insert_conversions(*p);
	assert_int_equal(inserted.size(), 2);
	assert_int_equal(f.conv->snapshots.load(), 2);
}

static void test_insert_conversions_wire_changed_meanwhile(void**)
{
	two_mismatches f(0, "hdr", true);
	auto           p        = f.compile_now();
	auto           revision = f.g->revision();
	auto           inserted = f.g->insert_conversions(*p);
	// settings() disconnected sink2's input: only sink1's wire gets a convert node.
	assert_int_equal(inserted.size(), 1);
	assert_true(f.g->revision() > revision);
	auto snap = f.g->snapshot();
	assert_int_equal(snap->nodes().size(), 5);
	assert_int_equal(snap->wires().size(), 2);
	auto& wires = snap->wires();
	assert_true(std::ranges::find(wires, snap->pin_of({f.sink2, "in"}).value(), &wire_record::to) == wires.end());
}

namespace {

	// source (rgba) -> mix in.0, mix -> add -> previous-frame -> mix in.1.
	struct cycle : fixture {
		node_id src = node(source_id, "format", "rgba");
		node_id mix;
		node_id add = node(add_id);
		node_id prev;

		explicit cycle(bool want_hdr)
		{
			auto settings = knurbs::data::create();
			if (want_hdr) {
				settings->set_string("wants", "hdr");
				settings->set_string("wants-port", "in.1");
			}
			mix      = g->add_node(mix_id, settings);
			settings = knurbs::data::create();
			settings->set_string("type", "video-cpu");
			prev = g->add_node(prev_id, settings);
			g->connect({src, "out"}, {mix, "in.0"});
			g->connect({prev, "out"}, {mix, "in.1"});
			g->connect({mix, "out"}, {add, "in"});
			g->connect({add, "out"}, {prev, "in"});
		}
	};

} // namespace

static void test_mismatch_through_previous_frame(void**)
{
	cycle f(true);
	auto  p = f.compile_now();
	auto  m = p->mismatches();
	assert_int_equal(m.size(), 1);
	assert_true(m[0].input.node == f.mix && m[0].input.port == "in.1");
	assert_true(m[0].offered->describe() == "video-cpu:rgba");
	assert_true(m[0].wanted->describe() == "video-cpu:hdr");
	auto* d = diag_of(*p, f.mix);
	assert_non_null(d);
	assert_true(d->message == "format mismatch on in.1: video-cpu:rgba vs video-cpu:hdr");
	assert_non_null(diag_of(*p, f.add));
	assert_non_null(diag_of(*p, f.prev));
	assert_null(diag_of(*p, f.src));
}

static void test_formats_through_previous_frame(void**)
{
	cycle f(false);
	auto  p = f.compile_now();
	assert_true(p->disabled().empty());
	assert_true(p->mismatches().empty());
	auto fmt = p->output_format({f.prev, "out"});
	assert_non_null(fmt.get());
	assert_true(fmt->describe() == "video-cpu:rgba");
}

// Format resolution gets the settings of the snapshot being compiled: a changed setting of an existing instance shows
// up in output_formats and wanted_format although nothing update()d the instance.
static void test_formats_follow_compiled_settings(void**)
{
	fixture f;
	f.c->registry().add(knurbs::make<settings_formats>());
	auto src  = f.node(settings_formats_id, "format", "rgba");
	auto sink = f.node(settings_formats_id, "wants", "rgba");
	f.g->connect({src, "out"}, {sink, "in"});
	auto p = f.compile_now();
	assert_true(p->disabled().empty());
	assert_true(p->output_format({src, "out"})->describe() == "video-cpu:rgba");

	f.g->set_settings(src, settings_of("format", "hdr"));
	f.g->set_settings(sink, settings_of("wants", "hdr"));
	p = f.compile_now();
	assert_true(p->disabled().empty());
	assert_true(p->mismatches().empty());
	assert_true(p->output_format({src, "out"})->describe() == "video-cpu:hdr");

	// Only the sink changes back: it now wants rgba, which the source does not give.
	f.g->set_settings(sink, settings_of("wants", "rgba"));
	p = f.compile_now();
	assert_int_equal(p->mismatches().size(), 1);
	assert_true(p->mismatches()[0].wanted->describe() == "video-cpu:rgba");
}

// A consumer of a previous-frame node that is not in a cycle comes before the previous-frame's producer in the plan
// order. It is resolved once the previous-frame's format is known, never with that input missing: here, it would
// otherwise report the default rgba, and the hdr-wanting node after it would be disabled for a mismatch that is not
// there.
static void test_breaker_consumer_waits_for_breaker_format(void**)
{
	fixture f;
	auto    add  = f.node(add_id);
	auto    want = f.node(add_id, "wants", "hdr");
	auto    sink = f.node(sink_id);
	auto    src  = f.node(source_id, "format", "hdr");
	auto    settings = knurbs::data::create();
	settings->set_string("type", "video-cpu");
	auto prev = f.g->add_node(prev_id, settings);
	f.g->connect({src, "out"}, {prev, "in"});
	f.g->connect({prev, "out"}, {add, "in"});
	f.g->connect({add, "out"}, {want, "in"});
	f.g->connect({want, "out"}, {sink, "in"});
	auto p = f.compile_now();
	assert_true(p->disabled().empty());
	assert_true(p->mismatches().empty());
	assert_true(p->output_format({add, "out"})->describe() == "video-cpu:hdr");
	assert_true(p->output_format({want, "out"})->describe() == "video-cpu:hdr");
}

// A collect node reports the formats of its items as a list format, and an index node the format of the item it
// picks, so a consumer of the picked item is checked like any other: here it wants hdr and gets rgba.
static void test_formats_through_collect_and_index(void**)
{
	fixture f;
	auto    a  = f.node(source_id, "format", "rgba");
	auto    b  = f.node(source_id, "format", "hdr");
	auto    cs = knurbs::data::create();
	cs->set_string("type", "video-cpu");
	auto col = f.g->add_node("com.xaymar.knurbs.graph.collect", cs);
	auto is  = knurbs::data::create();
	is->set_int("index", 1);
	auto first = f.g->add_node("com.xaymar.knurbs.graph.index", knurbs::data::create());
	auto second = f.g->add_node("com.xaymar.knurbs.graph.index", is);
	auto ok     = f.node(sink_id, "wants", "hdr");
	auto bad    = f.node(sink_id, "wants", "hdr");
	f.g->connect({a, "out"}, {col, "items.0"});
	f.g->connect({b, "out"}, {col, "items.1"});
	f.g->connect({col, "out"}, {first, "list"});
	f.g->connect({col, "out"}, {second, "list"});
	f.g->connect({second, "out"}, {ok, "in"});
	f.g->connect({first, "out"}, {bad, "in"});
	// Picking a video-cpu item into a video-gpu input is caught too.
	auto third = f.g->add_node("com.xaymar.knurbs.graph.index", knurbs::data::create());
	auto gpu   = f.node(gpu_sink);
	f.g->connect({col, "out"}, {third, "list"});
	f.g->connect({third, "out"}, {gpu, "in"});
	auto p = f.compile_now();
	assert_string_equal(diag_of(*p, third)->message.c_str(), "reported format of type video-cpu on a video-gpu port");

	assert_non_null(p->output_format({col, "out"}).get());
	assert_string_equal(p->output_format({col, "out"})->describe().c_str(), "video-list[video-cpu:rgba, video-cpu:hdr]");
	assert_string_equal(p->output_format({second, "out"})->describe().c_str(), "video-cpu:hdr");
	assert_string_equal(p->output_format({first, "out"})->describe().c_str(), "video-cpu:rgba");
	assert_null(diag_of(*p, ok));
	auto* d = diag_of(*p, bad);
	assert_non_null(d);
	assert_string_equal(d->message.c_str(), "format mismatch on in: video-cpu:rgba vs video-cpu:hdr");
	assert_int_equal(p->mismatches().size(), 1);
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
		cmocka_unit_test(test_insert_conversions_is_atomic),
		cmocka_unit_test(test_insert_conversions_skips_converter_without_ports),
		cmocka_unit_test(test_insert_conversions_converter_calls_graph),
		cmocka_unit_test(test_insert_conversions_wire_changed_meanwhile),
		cmocka_unit_test(test_mismatch_through_previous_frame),
		cmocka_unit_test(test_formats_through_previous_frame),
		cmocka_unit_test(test_breaker_consumer_waits_for_breaker_format),
		cmocka_unit_test(test_formats_through_collect_and_index),
		cmocka_unit_test(test_formats_follow_compiled_settings),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
