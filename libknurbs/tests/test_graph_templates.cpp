#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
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
		ref<core>              c = core::create(core::options{"config", "cache"});
		ref<template_library>  lib;
		ref<instance_store>    store = instance_store::create();
		ref<graph>             g;

		fixture()
		{
			register_fakes(*c);
			lib = template_library::create(c);
			g   = graph::create(c, fakes_detail::pipeline_id);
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

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_signature),
		cmocka_unit_test(test_library_find_and_newest_compatible),
		cmocka_unit_test(test_library_add_directory),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
