#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <tuple>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/executor.hpp"
#include "knurbs/graph/file.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/plan.hpp"
#include "knurbs/graph/templates.hpp"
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

	constexpr const char* source_id = "com.example.fake.source";
	constexpr const char* add_id    = "com.example.fake.add";
	constexpr const char* sink_id   = "com.example.fake.sink";

	struct fixture {
		ref<core>             c = core::create(core::options{"config", "cache"});
		ref<template_library> lib;
		ref<instance_store>   store = instance_store::create();
		ref<graph>            g;
		ref<executor>         exec;

		fixture()
		{
			register_fakes(*c);
			lib  = template_library::create(c);
			g    = graph::create(c, fakes_detail::pipeline_id);
			exec = executor::create(c, store, {});
		}

		compile_options options() const
		{
			compile_options o;
			o.templates = lib;
			return o;
		}

		ref<plan> compile_now()
		{
			return compile(*g->snapshot(), c->registry(), *store, options());
		}

		// source -> template node -> sink, in `g`. Returns the template node.
		node_id between(const ref<data>& settings, node_id& src, node_id& snk)
		{
			src          = g->add_node(source_id, data::create());
			snk          = g->add_node(sink_id, data::create());
			auto tpl     = g->add_node(template_node_type_id, settings);
			g->connect({src, "out"}, {tpl, "in"});
			g->connect({tpl, "out"}, {snk, "in"});
			return tpl;
		}

		// What the sink sees on its first tick.
		int first_tick(const ref<plan>& p, node_id snk)
		{
			assert_true(p->disabled().empty());
			exec->set_plan(p);
			exec->tick(snk, 0);
			auto& r = *dynamic_cast<fake_sink&>(*c->registry().find(sink_id)).record;
			std::lock_guard guard(r.lock);
			return r.entries.at(0).second;
		}

		ref<graph> pipeline()
		{
			return graph::create(c, fakes_detail::pipeline_id);
		}

		// A template file: `build` fills the graph and the header (the ID, version and name are set already).
		ref<data> make_file(const std::string& id, std::uint32_t version, const std::function<void(graph&, template_header&)>& build)
		{
			auto            inner = pipeline();
			template_header header;
			header.id      = id;
			header.name    = id;
			header.version = version;
			build(*inner, header);
			return to_data(*inner->snapshot(), header);
		}

		node_id add_with(graph& target, std::int64_t add)
		{
			auto s = data::create();
			s->set_int("add", add);
			return target.add_node(add_id, s);
		}
	};

	exposed_port port_of(const char* name, const pin_id& pin)
	{
		return {name, "video-cpu", pin};
	}

	// in -> add(a) -> add(b) -> out, with the parameter `amount` on the first add when `parameter` is set.
	ref<data> plus(fixture& f, const std::string& id, std::uint32_t version, std::int64_t a, std::int64_t b, bool parameter = false)
	{
		return f.make_file(id, version, [&](graph& g, template_header& h) {
			auto first  = f.add_with(g, a);
			auto second = f.add_with(g, b);
			g.connect({first, "out"}, {second, "in"});
			h.inputs  = {port_of("in", g.pin({first, "in"}))};
			h.outputs = {port_of("out", g.pin({second, "out"}))};
			if (parameter) {
				h.parameters = {{"amount", first, "add"}};
			}
		});
	}

	// in -> one node of `type` with `settings` -> out.
	ref<data> single(fixture& f, const std::string& id, const char* type, const ref<data>& settings)
	{
		return f.make_file(id, 1, [&](graph& g, template_header& h) {
			auto n    = g.add_node(type, settings);
			h.inputs  = {port_of("in", g.pin({n, "in"}))};
			h.outputs = {port_of("out", g.pin({n, "out"}))};
		});
	}

	// The fake payload of `v`; -1 when there is none.
	int payload(const value& v)
	{
		auto* p = dynamic_cast<fake_payload*>(v.payload.get());
		return p ? p->value : -1;
	}

	const diagnostic* diag_of(const std::vector<diagnostic>& list, node_id n)
	{
		auto it = std::ranges::find(list, n, &diagnostic::node);
		return it != list.end() ? &*it : nullptr;
	}

} // namespace

static void test_signature(void**)
{
	template_header h;
	h.inputs     = {{"in", "video", {}}};
	h.outputs    = {{"out", "video", {}}};
	h.parameters = {{"radius", {}, "radius"}};
	assert_string_equal(signature(h).c_str(), "in:video|out:video|radius");

	// Sorted by name inside each list, whatever the order of the header.
	h.inputs     = {{"b", "audio", {}}, {"a", "video", {}}};
	h.parameters = {{"zeta", {}, "z"}, {"alpha", {}, "a"}};
	assert_string_equal(signature(h).c_str(), "a:video;b:audio|out:video|alpha;zeta");

	assert_string_equal(signature({}).c_str(), "||");
}

static void test_library_find_and_newest_compatible(void**)
{
	fixture f;
	f.lib->add(plus(f, "com.example.t", 1, 1, 1));
	f.lib->add(plus(f, "com.example.t", 2, 1, 3));
	f.lib->add(plus(f, "com.example.t", 3, 1, 1, true)); // another signature (a parameter)
	f.lib->add(plus(f, "com.example.other", 9, 1, 1));

	auto headers = f.lib->list();
	assert_int_equal(headers.size(), 4);
	assert_string_equal(headers[0].id.c_str(), "com.example.other");
	assert_int_equal(headers[1].version, 1);
	assert_int_equal(headers[3].version, 3);

	assert_true(f.lib->find("com.example.t", 2).get() != nullptr);
	assert_true(f.lib->find("com.example.t", 4).get() == nullptr);
	assert_true(f.lib->find("com.example.nothing", 1).get() == nullptr);

	auto sig = signature(read_header(*f.lib->find("com.example.t", 1)));
	auto got = f.lib->newest_compatible("com.example.t", sig);
	assert_true(got.get() != nullptr);
	assert_int_equal(read_header(*got).version, 2);
	assert_true(f.lib->newest_compatible("com.example.t", "in:video-cpu|out:audio|").get() == nullptr);
	assert_true(f.lib->newest_compatible("com.example.nothing", sig).get() == nullptr);

	// The same ID and version replaces.
	f.lib->add(plus(f, "com.example.t", 2, 1, 5));
	assert_int_equal(f.lib->list().size(), 4);

	// A root graph is not a template.
	auto root = to_data(*f.pipeline()->snapshot());
	KNURBS_ASSERT_THROWS(f.lib->add(root), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(f.lib->add({}), knurbs::error::invalid_argument);
}

static void test_library_add_directory(void**)
{
	namespace fs = std::filesystem;
	fixture f;
	auto    dir = fs::temp_directory_path() / ("knurbs-templates-" + uuid::generate().to_string());
	fs::create_directories(dir);
	auto write = [&](const char* name, const std::string& text) {
		std::ofstream(dir / name, std::ios::binary) << text;
	};
	write("good.knurbs-graph.json", plus(f, "com.example.good", 1, 1, 1)->to_json());
	write("broken.knurbs-graph.json", "{ not json");
	write("root.knurbs-graph.json", to_data(*f.pipeline()->snapshot())->to_json());
	write("ignored.json", plus(f, "com.example.ignored", 1, 1, 1)->to_json());

	f.lib->add_directory(dir);
	auto headers = f.lib->list();
	assert_int_equal(headers.size(), 1);
	assert_string_equal(headers[0].id.c_str(), "com.example.good");

	KNURBS_ASSERT_THROWS(f.lib->add_directory(dir / "missing"), knurbs::error::not_found);
	fs::remove_all(dir);
}

static void test_template_expands(void**)
{
	fixture f;
	auto    file = plus(f, "com.example.plus-two", 1, 1, 1);
	f.lib->add(file);
	node_id src, snk;
	auto    tpl = f.between(template_node_settings(*file), src, snk);

	auto p = f.compile_now();
	// The template node is gone; its two nodes, with derived IDs, sit between the source and the sink.
	auto order = p->order();
	assert_int_equal(order.size(), 4);
	assert_true(std::ranges::find(order, tpl) == order.end());
	assert_int_equal(f.first_tick(p, snk), 1 + 2);
}

static void test_parameter_override(void**)
{
	fixture f;
	auto    file = plus(f, "com.example.plus-two", 1, 1, 1, true);
	f.lib->add(file);
	auto settings = template_node_settings(*file);
	// The default is the template's own value.
	assert_int_equal(settings->get_int("amount"), 1);
	settings->set_int("amount", 5);
	node_id src, snk;
	f.between(settings, src, snk);
	assert_int_equal(f.first_tick(f.compile_now(), snk), 1 + 5 + 1);
}

static void test_derived_ids(void**)
{
	fixture f;
	auto    file = plus(f, "com.example.plus-two", 1, 1, 1);
	f.lib->add(file);
	node_id src, snk;
	auto    tpl = f.between(template_node_settings(*file), src, snk);
	auto    p   = f.compile_now();

	auto nodes = file->get_array("nodes");
	auto order = p->order();
	for (std::size_t i = 0; i < nodes->size(); ++i) {
		auto inner = nodes->at(i)->get_string("id");
		assert_true(std::ranges::find(order, uuid::derive(tpl, inner)) != order.end());
	}
}

static void test_newer_compatible_version_used(void**)
{
	fixture f;
	auto    v1 = plus(f, "com.example.plus", 1, 1, 1); // +2
	auto    v2 = plus(f, "com.example.plus", 2, 1, 3); // +4
	f.lib->add(v1);
	node_id src, snk;
	f.between(template_node_settings(*v1), src, snk); // saved with v1
	f.lib->add(v2);
	assert_int_equal(f.first_tick(f.compile_now(), snk), 1 + 4);
}

static void test_incompatible_version_keeps_saved(void**)
{
	fixture f;
	auto    v1 = plus(f, "com.example.plus", 1, 1, 1);
	// v2 has an extra input.
	auto v2 = f.make_file("com.example.plus", 2, [&](graph& g, template_header& h) {
		auto first  = f.add_with(g, 1);
		auto second = f.add_with(g, 10);
		auto extra  = f.add_with(g, 0);
		g.connect({first, "out"}, {second, "in"});
		h.inputs  = {port_of("in", g.pin({first, "in"})), port_of("extra", g.pin({extra, "in"}))};
		h.outputs = {port_of("out", g.pin({second, "out"}))};
	});
	f.lib->add(v1);
	f.lib->add(v2);
	node_id src, snk;
	f.between(template_node_settings(*v1), src, snk);
	assert_int_equal(f.first_tick(f.compile_now(), snk), 1 + 2);
}

static void test_saved_version_used_when_newest_is_gone(void**)
{
	fixture f;
	auto    v1 = plus(f, "com.example.plus", 1, 1, 1);
	f.lib->add(v1);
	node_id src, snk;
	f.between(template_node_settings(*v1), src, snk);
	// Only another signature of the template is installed under v2, v1 stays installed.
	f.lib->add(plus(f, "com.example.plus", 2, 1, 1, true));
	assert_int_equal(f.first_tick(f.compile_now(), snk), 1 + 2);
}

static void test_missing_template_disabled_keeps_wires(void**)
{
	fixture f;
	auto    file = plus(f, "com.example.plus", 3, 1, 1); // not added to the library
	node_id src, snk;
	auto    tpl = f.between(template_node_settings(*file), src, snk);

	auto p = f.compile_now();
	auto it = std::ranges::find_if(p->disabled(), [&](const diagnostic& d) { return d.node == tpl; });
	assert_true(it != p->disabled().end());
	assert_string_equal(it->message.c_str(), "missing template com.example.plus 3");
	// The wires stay.
	assert_int_equal(p->wires().size(), 2);
	assert_true(std::ranges::any_of(p->wires(), [&](const wire_info& w) { return w.from.node == src && w.to.node == tpl; }));
	assert_true(std::ranges::any_of(p->wires(), [&](const wire_info& w) { return w.from.node == tpl && w.to.node == snk; }));

	// No library at all is the same.
	compile_options none;
	auto            q = compile(*f.g->snapshot(), f.c->registry(), *f.store, none);
	assert_true(std::ranges::any_of(q->disabled(), [&](const diagnostic& d) { return d.node == tpl; }));

	// A file round trip changes nothing.
	auto before = to_data(*f.g->snapshot());
	auto again  = from_data(f.c, *data::from_json(before->to_json()));
	assert_string_equal(to_data(*again->snapshot())->to_json().c_str(), before->to_json().c_str());

	// The template turning up enables the node.
	f.lib->add(file);
	assert_int_equal(f.first_tick(f.compile_now(), snk), 1 + 2);
}

static void test_nested_templates(void**)
{
	fixture f;
	auto    inner = plus(f, "com.example.inner", 1, 1, 1);
	f.lib->add(inner);
	// outer: in -> inner -> add(10) -> out
	auto outer = f.make_file("com.example.outer", 1, [&](graph& g, template_header& h) {
		auto use = g.add_node(template_node_type_id, template_node_settings(*inner));
		auto add = f.add_with(g, 10);
		g.connect({use, "out"}, {add, "in"});
		h.inputs  = {port_of("in", g.pin({use, "in"}))};
		h.outputs = {port_of("out", g.pin({add, "out"}))};
	});
	f.lib->add(outer);
	node_id src, snk;
	f.between(template_node_settings(*outer), src, snk);
	assert_int_equal(f.first_tick(f.compile_now(), snk), 1 + 2 + 10);
}

static void test_nested_template_cycle_rejected(void**)
{
	fixture f;
	auto    uses = [&](const std::string& id) {
        template_header h;
        h.id      = id;
        h.inputs  = {{"in", "video-cpu", {}}};
        h.outputs = {{"out", "video-cpu", {}}};
        return template_node_settings(h);
	};
	auto make = [&](const std::string& id, const std::string& other) {
		return f.make_file(id, 1, [&](graph& g, template_header& h) {
			auto use  = g.add_node(template_node_type_id, uses(other));
			h.inputs  = {port_of("in", g.pin({use, "in"}))};
			h.outputs = {port_of("out", g.pin({use, "out"}))};
		});
	};
	f.lib->add(make("com.example.a", "com.example.b"));
	f.lib->add(make("com.example.b", "com.example.a"));

	// The use that closes the cycle is disabled (and with it what it feeds); the compile goes on.
	node_id src, snk;
	f.between(uses("com.example.a"), src, snk);
	auto p = f.compile_now();
	assert_true(std::ranges::count(p->order(), src) == 1);
	bool found = false;
	for (auto& d : p->disabled()) {
		if (d.message.find("contains itself") != std::string::npos) {
			found = true;
			assert_true(d.message.find("com.example.a") != std::string::npos);
			assert_true(d.message.find("com.example.b") != std::string::npos);
		}
	}
	assert_true(found);
	assert_true(std::ranges::any_of(p->disabled(), [&](const diagnostic& d) { return d.node == snk; }));
}

static void test_template_with_repeat_inside(void**)
{
	fixture f;
	// A template whose inside is a repeat group of three adds, and a repeat whose inner graph uses a template.
	auto inner_file = plus(f, "com.example.inner", 1, 1, 1);
	f.lib->add(inner_file);
	auto repeat_settings = [&](const ref<data>& node_settings) {
		auto graph = data::create();
		auto nodes = data_array::create();
		auto n     = data::create();
		auto in    = uuid::generate();
		auto out   = uuid::generate();
		n->set_string("id", uuid::generate().to_string());
		n->set_string("type", template_node_type_id);
		n->set_object("settings", node_settings);
		auto pins = data_array::create();
		for (auto& [id, key, output] : {std::tuple{in, "in", false}, std::tuple{out, "out", true}}) {
			auto pd = data::create();
			pd->set_string("id", id.to_string());
			pd->set_string("key", key);
			pd->set_bool("output", output);
			pins->push_back(pd);
		}
		n->set_array("pins", pins);
		nodes->push_back(n);
		graph->set_array("nodes", nodes);
		graph->set_array("wires", data_array::create());

		auto s = data::create();
		s->set_int("count", 3);
		s->set_object("graph", graph);
		auto carried = data_array::create();
		auto c       = data::create();
		c->set_string("name", "v");
		c->set_string("input-pin", in.to_string());
		c->set_string("output-pin", out.to_string());
		c->set_string("type", "video-cpu");
		carried->push_back(c);
		s->set_array("carried", carried);
		return s;
	};
	auto src = f.g->add_node(source_id, data::create());
	auto snk = f.g->add_node(sink_id, data::create());
	auto rep = f.g->add_node("com.xaymar.knurbs.graph.repeat", repeat_settings(template_node_settings(*inner_file)));
	f.g->connect({src, "out"}, {rep, "v"});
	f.g->connect({rep, "v"}, {snk, "in"});
	assert_int_equal(f.first_tick(f.compile_now(), snk), 1 + 3 * 2);
}

static void test_steps_limit_counts_templates(void**)
{
	fixture f;
	auto    file = plus(f, "com.example.plus", 1, 1, 1);
	f.lib->add(file);
	node_id src, snk;
	auto    tpl = f.between(template_node_settings(*file), src, snk);
	auto    o   = f.options();
	o.max_steps = 3; // source, sink and two nodes of the template
	auto p      = compile(*f.g->snapshot(), f.c->registry(), *f.store, o);
	assert_int_equal(p->disabled().size(), 2); // the sink and the template node
	assert_true(p->disabled()[1].node == tpl);
	assert_string_equal(p->disabled()[1].message.c_str(), "template com.example.plus: expands to 4 nodes, more than 3");
	o.max_steps = 4;
	assert_true(compile(*f.g->snapshot(), f.c->registry(), *f.store, o)->disabled().empty());
}

namespace {

	// in -> use(inner) -> out
	ref<data> wrapping(fixture& f, const std::string& id, const ref<data>& inner)
	{
		return f.make_file(id, 1, [&](graph& g, template_header& h) {
			auto use  = g.add_node(template_node_type_id, template_node_settings(*inner));
			h.inputs  = {port_of("in", g.pin({use, "in"}))};
			h.outputs = {port_of("out", g.pin({use, "out"}))};
		});
	}

	std::vector<std::string> ids_of(const data& collection)
	{
		std::vector<std::string> ids;
		auto                     templates = collection.get_array("templates");
		for (std::size_t i = 0; i < templates->size(); ++i) {
			ids.push_back(templates->at(i)->get_string("id"));
		}
		return ids;
	}

} // namespace

static void test_export_packs_non_bundled(void**)
{
	fixture f;
	auto    bundled  = plus(f, "com.example.bundled", 1, 1, 1);
	auto    helper   = plus(f, "com.example.helper", 1, 1, 1);
	auto    user     = wrapping(f, "com.example.user", helper); // uses a template of its own
	auto    unused   = plus(f, "com.example.unused", 1, 1, 1);
	for (auto& t : {bundled, helper, user, unused}) {
		f.lib->add(t);
	}
	node_id src, snk;
	f.between(template_node_settings(*bundled), src, snk);
	auto other = f.g->add_node(template_node_type_id, template_node_settings(*user));
	f.g->connect({src, "out"}, {other, "in"});

	auto collection = export_collection(*f.g->snapshot(), *f.lib, {"com.example.bundled"});
	assert_true(ids_of(*collection) == std::vector<std::string>({"com.example.user", "com.example.helper"}));
	// The graph is the file of the graph.
	assert_string_equal(collection->get_object("graph")->to_json().c_str(), to_data(*f.g->snapshot())->to_json().c_str());

	// Importing installs them, and what comes out of a file works.
	auto fresh = template_library::create(f.c);
	auto text  = data::from_json(collection->to_json());
	import_collection(*text, *fresh, {"com.example.bundled"});
	assert_int_equal(fresh->list().size(), 2);
	assert_true(fresh->find("com.example.helper", 1).get() != nullptr);
	assert_true(fresh->find("com.example.bundled", 1).get() == nullptr);
	import_collection(*text, *fresh, {"com.example.bundled"}); // again: the same files, nothing changes
	assert_int_equal(fresh->list().size(), 2);
}

static void test_export_follows_repeat_and_skips_missing(void**)
{
	fixture f;
	auto    inner = plus(f, "com.example.inner", 1, 1, 1);
	f.lib->add(inner);
	auto absent = plus(f, "com.example.absent", 1, 1, 1); // not in the library
	node_id src, snk;
	f.between(template_node_settings(*absent), src, snk);
	// A repeat node whose graph uses `inner`.
	auto graph = data::create();
	auto nodes = data_array::create();
	auto n     = data::create();
	n->set_string("id", uuid::generate().to_string());
	n->set_string("type", template_node_type_id);
	n->set_object("settings", template_node_settings(*inner));
	nodes->push_back(n);
	graph->set_array("nodes", nodes);
	auto settings = data::create();
	settings->set_int("count", 2);
	settings->set_object("graph", graph);
	f.g->add_node("com.xaymar.knurbs.graph.repeat", settings);

	auto collection = export_collection(*f.g->snapshot(), *f.lib, {});
	assert_true(ids_of(*collection) == std::vector<std::string>({"com.example.inner"}));
}

// A format mismatch at the input of a template node is reported on the template node's input, so that
// insert_conversions puts the convert node on the graph's own wire.
static void test_template_input_conversion(void**)
{
	fixture f;
	pipeline_domain(*f.c)->set_converter("video-cpu", knurbs::make<fake_converter>());
	auto s = data::create();
	s->set_string("wants", "hdr");
	auto file = single(f, "com.example.wants-hdr", add_id, s);
	f.lib->add(file);
	node_id src, snk;
	auto    tpl = f.between(template_node_settings(*file), src, snk);

	auto p = f.compile_now();
	assert_int_equal(p->mismatches().size(), 1);
	assert_true(p->mismatches()[0].input.node == tpl);
	assert_string_equal(p->mismatches()[0].input.port.c_str(), "in");
	auto inserted = f.g->insert_conversions(*p);
	assert_int_equal(inserted.size(), 1);
	auto snap = f.g->snapshot();
	auto into = std::ranges::find(snap->wires(), snap->pin_of({tpl, "in"}).value(), &wire_record::to);
	assert_true(into != snap->wires().end());
	assert_true(snap->endpoint_of(into->from).value().node == inserted[0]);

	auto again = f.compile_now();
	assert_true(again->mismatches().empty());
	assert_true(again->disabled().empty());
}

// What fails inside a template, while compiling or while running, shows on the template node.
static void test_template_inner_failure_shown(void**)
{
	{
		fixture f; // no converter: the mismatch inside stays
		auto    s = data::create();
		s->set_string("wants", "hdr");
		auto file = single(f, "com.example.wants-hdr", add_id, s);
		f.lib->add(file);
		node_id src, snk;
		auto    tpl = f.between(template_node_settings(*file), src, snk);
		auto    p   = f.compile_now();
		auto*   d   = diag_of(p->disabled(), tpl);
		assert_non_null(d);
		assert_true(d->message.starts_with(std::string("inner node ") + add_id));
		assert_true(d->message.contains("format mismatch on in"));
		// Only nodes of the graph itself are named.
		for (auto& e : p->disabled()) {
			assert_true(e.node == tpl || e.node == snk);
		}
	}
	{
		fixture f;
		auto    s = data::create();
		s->set_bool("throw", true);
		auto file = single(f, "com.example.throws", "com.example.fake.throw", s);
		f.lib->add(file);
		node_id src, snk;
		auto    tpl = f.between(template_node_settings(*file), src, snk);
		auto    p   = f.compile_now();
		assert_true(p->disabled().empty());
		f.exec->set_plan(p);
		f.exec->tick(snk, 0);
		auto  list = f.exec->disabled();
		auto* d    = diag_of(list, tpl);
		assert_non_null(d);
		assert_true(d->message.contains("fake_throw"));
	}
}

// result() and output_format() take the outputs of a template node.
static void test_template_output_result(void**)
{
	fixture f;
	auto    file = plus(f, "com.example.plus-two", 1, 1, 1);
	f.lib->add(file);
	node_id src, snk;
	auto    tpl = f.between(template_node_settings(*file), src, snk);
	auto    p   = f.compile_now();
	assert_non_null(p->output_format({tpl, "out"}).get());
	f.exec->set_plan(p);
	for (int t = 0; t < 3; ++t) {
		f.exec->tick(snk, t);
		// The source counts its runs from 1.
		assert_int_equal(payload(f.exec->result({tpl, "out"}, t)), t + 1 + 2);
	}
	assert_int_equal(payload(f.exec->result({tpl, "out"}, 1)), 1 + 1 + 2);
}

// A template that cannot be expanded disables its node with a diagnostic, and the rest of the graph compiles.
static void test_template_failures_disable_node(void**)
{
	auto diag = [](const plan& p, node_id n) {
		for (auto& d : p.disabled()) {
			if (d.node == n) {
				return d.message;
			}
		}
		return std::string();
	};
	// Another domain than the graph's.
	{
		fixture         f;
		auto            numbers = graph::create(f.c, "com.example.numbers");
		auto            k       = numbers->add_node("com.example.fake.const", data::create());
		template_header h;
		h.id      = "com.example.numbers";
		h.version = 1;
		h.outputs = {{"out", "int", numbers->pin({k, "out"})}};
		auto file = to_data(*numbers->snapshot(), h);
		f.lib->add(file);
		auto tpl = f.g->add_node(template_node_type_id, template_node_settings(*file));
		auto p   = f.compile_now();
		assert_string_equal(diag(*p, tpl).c_str(),
			"template com.example.numbers: is for the domain com.example.numbers, not com.xaymar.knurbs.graph.pipeline");
	}
	// A parameter of another type than the setting it overrides.
	{
		fixture f;
		auto    file = plus(f, "com.example.plus", 1, 1, 1, true);
		f.lib->add(file);
		auto settings = template_node_settings(*file);
		settings->set_string("amount", "five");
		node_id src, snk;
		auto    tpl = f.between(settings, src, snk);
		auto    p   = f.compile_now();
		assert_string_equal(diag(*p, tpl).c_str(), "template com.example.plus: parameter amount is a string, but the setting add it overrides is an integer");
		assert_false(diag(*p, snk).empty());
		assert_true(std::ranges::count(p->order(), src) == 1);
	}
	// An empty object or array is a value like any other: of the wrong type here.
	{
		fixture f;
		auto    file = plus(f, "com.example.plus", 1, 1, 1, true);
		f.lib->add(file);
		auto settings = template_node_settings(*file);
		settings->set_array("amount", data_array::create());
		node_id src, snk;
		auto    tpl = f.between(settings, src, snk);
		assert_string_equal(diag(*f.compile_now(), tpl).c_str(), "template com.example.plus: parameter amount is an array, but the setting add it overrides is an integer");
	}
}

// Importing never changes what is installed: a bundled template is not taken from a collection, a template with the
// ID and version of an installed one but other content is a conflict (and nothing of the collection is added), as is
// a file that does not load. The library keeps copies of what it is given, and hands out copies when exporting.
static void test_import_does_not_replace(void**)
{
	fixture f;
	auto    installed = plus(f, "com.example.plus", 1, 1, 1);
	auto    bundled   = plus(f, "com.example.bundled", 1, 1, 1);
	f.lib->add(installed);
	f.lib->add(bundled);
	auto installed_json = f.lib->find("com.example.plus", 1)->to_json();
	auto bundled_json   = f.lib->find("com.example.bundled", 1)->to_json();

	auto collection_of = [](std::vector<ref<data>> files) {
		auto c         = data::create();
		auto templates = data_array::create();
		for (auto& t : files) {
			templates->push_back(t);
		}
		c->set_array("templates", templates);
		return c;
	};
	auto fresh_one = plus(f, "com.example.fresh", 1, 1, 1);

	// Same ID and version, other content: a conflict, and the fresh template of the same collection is not added.
	auto hijack = plus(f, "com.example.plus", 1, 100, 100);
	KNURBS_ASSERT_THROWS(import_collection(*collection_of({fresh_one, hijack}), *f.lib, {}), knurbs::error::already_exists);
	assert_string_equal(f.lib->find("com.example.plus", 1)->to_json().c_str(), installed_json.c_str());
	assert_null(f.lib->find("com.example.fresh", 1).get());

	// A file that does not load (a node of another domain): nothing is added either.
	auto broken = plus(f, "com.example.broken", 1, 1, 1);
	broken->get_array("nodes")->at(0)->set_string("type", "com.example.fake.const");
	KNURBS_ASSERT_THROWS(import_collection(*collection_of({fresh_one, broken}), *f.lib, {}), knurbs::error::invalid_argument);
	assert_null(f.lib->find("com.example.fresh", 1).get());

	// A bundled template is never taken from a collection, whatever it holds.
	auto fake_bundled = plus(f, "com.example.bundled", 1, 7, 7);
	import_collection(*collection_of({fresh_one, fake_bundled}), *f.lib, {"com.example.bundled"});
	assert_string_equal(f.lib->find("com.example.bundled", 1)->to_json().c_str(), bundled_json.c_str());
	assert_non_null(f.lib->find("com.example.fresh", 1).get());

	// The same content again is no conflict.
	import_collection(*collection_of({installed}), *f.lib, {});

	// Copies: changing what was added, or an exported collection, leaves the library alone.
	installed->set_string("name", "changed");
	assert_string_equal(f.lib->find("com.example.plus", 1)->to_json().c_str(), installed_json.c_str());
	node_id src, snk;
	f.between(template_node_settings(*installed), src, snk);
	auto collection = export_collection(*f.g->snapshot(), *f.lib, {});
	collection->get_array("templates")->at(0)->set_string("name", "changed");
	assert_string_equal(f.lib->find("com.example.plus", 1)->to_json().c_str(), installed_json.c_str());
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_signature),
		cmocka_unit_test(test_library_find_and_newest_compatible),
		cmocka_unit_test(test_library_add_directory),
		cmocka_unit_test(test_template_expands),
		cmocka_unit_test(test_parameter_override),
		cmocka_unit_test(test_derived_ids),
		cmocka_unit_test(test_newer_compatible_version_used),
		cmocka_unit_test(test_incompatible_version_keeps_saved),
		cmocka_unit_test(test_saved_version_used_when_newest_is_gone),
		cmocka_unit_test(test_missing_template_disabled_keeps_wires),
		cmocka_unit_test(test_nested_templates),
		cmocka_unit_test(test_nested_template_cycle_rejected),
		cmocka_unit_test(test_template_failures_disable_node),
		cmocka_unit_test(test_import_does_not_replace),
		cmocka_unit_test(test_template_with_repeat_inside),
		cmocka_unit_test(test_steps_limit_counts_templates),
		cmocka_unit_test(test_export_packs_non_bundled),
		cmocka_unit_test(test_export_follows_repeat_and_skips_missing),
		cmocka_unit_test(test_template_input_conversion),
		cmocka_unit_test(test_template_inner_failure_shown),
		cmocka_unit_test(test_template_output_result),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
