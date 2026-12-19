#include <algorithm>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/file.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/plan.hpp"
#include "knurbs/uuid.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::data;
using knurbs::data_array;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* source_id    = "com.example.fake.source";
	constexpr const char* add_id       = "com.example.fake.add";
	constexpr const char* mix_id       = "com.example.fake.mix";
	constexpr const char* scene_id     = "com.example.fake.scene";
	constexpr const char* versioned_id = "com.example.fake.versioned";
	constexpr const char* unknown_id   = "com.example.unknown.thing";

	// A node type at version 3 that records how it was migrated.
	class fake_versioned final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			public:
			using fake_instance::fake_instance;
			format_map output_formats(const format_map&, const knurbs::data& settings) override
			{
				return {{"out", fmt("video-cpu", settings)}};
			}
			value_map process(process_context&) override
			{
				return {{"out", make_value(0, "video-cpu")}};
			}
		};

		public:
		mutable std::atomic<int>          migrations{0};
		mutable std::atomic<std::uint32_t> migrated_from{0};

		fake_versioned() : fake_type(versioned_id, fakes_detail::pipeline_id) {}
		std::uint32_t version() const noexcept override
		{
			return 3;
		}
		port_set ports(const knurbs::data&) const override
		{
			return {{fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
		}
		void migrate(knurbs::data& settings, std::uint32_t from) const override
		{
			++migrations;
			migrated_from = from;
			if (settings.has("refuse")) {
				throw std::runtime_error("cannot migrate " + settings.get_string("refuse"));
			}
			settings.set_bool("migrated", true);
		}
		ref<node_instance> create(const knurbs::data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats);
			inst->update(settings);
			return inst;
		}
	};

	struct fixture {
		std::vector<std::string> warnings;
		std::mutex               log_lock;
		ref<core>                c;
		ref<fake_versioned>      versioned = knurbs::make<fake_versioned>();

		fixture()
		{
			core::options o{"config", "cache"};
			o.sink = [this](knurbs::log::level l, std::string_view text) noexcept {
				if (l == knurbs::log::level::warning) {
					std::lock_guard guard(log_lock);
					warnings.emplace_back(text);
				}
			};
			c = core::create(std::move(o));
			register_fakes(*c);
			c->registry().add(versioned);
		}

		ref<graph> pipeline()
		{
			return graph::create(c, fakes_detail::pipeline_id);
		}
	};

	std::string json_of(const data& d)
	{
		return d.to_json();
	}

	// What a file on disk goes through.
	ref<data> reparsed(const data& d)
	{
		return data::from_json(d.to_json());
	}

	ref<data> none()
	{
		return data::create();
	}

	ref<data_array> array_of(std::vector<ref<data>> items)
	{
		auto a = data_array::create();
		for (auto& i : items) {
			a->push_back(i);
		}
		return a;
	}

	// A file with the header of a root graph and the given nodes, wires and published names.
	ref<data> file_with(std::vector<ref<data>> nodes, std::vector<ref<data>> wires = {}, std::vector<ref<data>> published = {})
	{
		auto f = data::create();
		f->set_int("format", 1);
		f->set_string("id", "");
		f->set_string("name", "");
		f->set_string("author", "");
		f->set_int("version", 0);
		f->set_string("domain", fakes_detail::pipeline_id);
		f->set_array("inputs", array_of({}));
		f->set_array("outputs", array_of({}));
		f->set_array("parameters", array_of({}));
		f->set_array("nodes", array_of(std::move(nodes)));
		f->set_array("wires", array_of(std::move(wires)));
		f->set_array("published", array_of(std::move(published)));
		return f;
	}

	ref<data> pin_entry(const knurbs::uuid& id, const std::string& port, const knurbs::uuid& slot = {})
	{
		auto p = data::create();
		p->set_string("id", id.to_string());
		p->set_string("port", port);
		if (!slot.is_nil()) {
			p->set_string("slot", slot.to_string());
		}
		return p;
	}

	ref<data> node_entry(const knurbs::uuid& id, const std::string& type, std::uint32_t type_version, ref<data> settings,
		std::vector<ref<data>> slots, std::vector<ref<data>> pins)
	{
		auto n = data::create();
		n->set_string("id", id.to_string());
		n->set_string("type", type);
		n->set_int("type-version", type_version);
		n->set_object("settings", std::move(settings));
		n->set_array("slots", array_of(std::move(slots)));
		n->set_array("pins", array_of(std::move(pins)));
		return n;
	}

	ref<data> wire_entry(const knurbs::uuid& from, const knurbs::uuid& to)
	{
		auto w = data::create();
		w->set_string("from", from.to_string());
		w->set_string("to", to.to_string());
		return w;
	}

	std::set<knurbs::uuid> ids_of(const snapshot& s)
	{
		std::set<knurbs::uuid> ids;
		for (auto& n : s.nodes()) {
			ids.insert(n.id);
			for (auto& slot : n.slots) {
				ids.insert(slot.id);
			}
			for (auto& p : n.pins) {
				ids.insert(p.id);
			}
		}
		return ids;
	}

	void test_round_trip(void**)
	{
		fixture f;
		auto    g = f.pipeline();

		node_id source = g->add_node(source_id, none());
		node_id add1   = g->add_node(add_id, none());
		node_id add2   = g->add_node(add_id, none());
		node_id mix    = g->add_node(mix_id, none());
		node_id scene  = g->add_node(scene_id, none());

		// Fan-out: one output, two inputs.
		g->connect({source, "out"}, {add1, "in"});
		g->connect({source, "out"}, {add2, "in"});
		// A variadic group with slot settings.
		g->connect({add1, "out"}, {mix, "in.0"});
		g->connect({add2, "out"}, {mix, "in.1"});
		auto weight = data::create();
		weight->set_int("weight", 2);
		g->set_slot_settings(mix, "in", 1, weight);
		// A grouped slot.
		g->connect({mix, "out"}, {scene, "layer.0.video"});
		auto layer = data::create();
		layer->set_string("name", "front");
		g->set_slot_settings(scene, "layer", 0, layer);
		g->publish({mix, "out"}, "mixed");

		auto        snap = g->snapshot();
		std::string json = json_of(*to_data(*snap));

		auto g2 = from_data(f.c, *data::from_json(json));
		assert_string_equal(json_of(*to_data(*g2->snapshot())).c_str(), json.c_str());

		auto s2 = g2->snapshot();
		assert_int_equal(s2->nodes().size(), 5);
		assert_int_equal(s2->wires().size(), 5);
		assert_int_equal(s2->published().size(), 1);
		assert_true(ids_of(*s2) == ids_of(*snap));
		assert_int_equal(g2->slot_count(mix, "in"), 2);
		assert_int_equal(g2->slot_settings(mix, "in", 1)->get_int("weight"), 2);
		assert_string_equal(g2->slot_settings(scene, "layer", 0)->get_string("name").c_str(), "front");
		assert_true(g2->port_type({scene, "layer.0.video"}).has_value());

		// The header survives too.
		template_header h;
		h.id      = "com.example.bloom";
		h.name    = "Bloom";
		h.author  = "Someone";
		h.version = 3;
		h.inputs.push_back({"in", "video-cpu", g->pin({add1, "in"})});
		h.outputs.push_back({"out", "video-cpu", g->pin({mix, "out"})});
		h.parameters.push_back({"weight", mix, "weight"});
		auto file = reparsed(*to_data(*snap, h));
		auto read = read_header(*file);
		assert_string_equal(read.id.c_str(), "com.example.bloom");
		assert_string_equal(read.name.c_str(), "Bloom");
		assert_string_equal(read.author.c_str(), "Someone");
		assert_int_equal(read.version, 3);
		assert_int_equal(read.inputs.size(), 1);
		assert_true(read.inputs[0].target == h.inputs[0].target);
		assert_string_equal(read.inputs[0].type.c_str(), "video-cpu");
		assert_int_equal(read.outputs.size(), 1);
		assert_int_equal(read.parameters.size(), 1);
		assert_true(read.parameters[0].node == mix);
		assert_string_equal(read.parameters[0].key.c_str(), "weight");
		assert_string_equal(json_of(*to_data(*from_data(f.c, *file)->snapshot(), read)).c_str(), json_of(*file).c_str());
	}

	void test_missing_type_round_trip(void**)
	{
		fixture f;

		auto source_node = knurbs::uuid::generate();
		auto source_out  = knurbs::uuid::generate();
		auto thing       = knurbs::uuid::generate();
		auto thing_in    = knurbs::uuid::generate();
		auto thing_out   = knurbs::uuid::generate();
		auto thing_slot  = knurbs::uuid::generate();
		auto thing_layer = knurbs::uuid::generate();
		auto sink_node   = knurbs::uuid::generate();
		auto sink_in     = knurbs::uuid::generate();

		auto thing_settings = data::create();
		thing_settings->set_int("strength", 7);
		auto sub = data::create();
		sub->set_string("mode", "soft");
		thing_settings->set_object("extra", sub);
		auto slot_settings = data::create();
		slot_settings->set_string("tag", "x");
		auto slot = data::create();
		slot->set_string("id", thing_slot.to_string());
		slot->set_string("group", "layer");
		slot->set_object("settings", slot_settings);

		auto file = file_with(
			{node_entry(source_node, source_id, 1, none(), {}, {pin_entry(source_out, "out")}),
				node_entry(thing, unknown_id, 9, thing_settings, {slot},
					{pin_entry(thing_in, "in"), pin_entry(thing_out, "out"), pin_entry(thing_layer, "video", thing_slot)}),
				node_entry(sink_node, "com.example.fake.sink", 1, none(), {}, {pin_entry(sink_in, "in")})},
			{wire_entry(source_out, thing_in), wire_entry(thing_out, sink_in)});
		// What a file on disk looks like.
		std::string json = json_of(*file);

		auto g = from_data(f.c, *data::from_json(json));
		auto s = g->snapshot();
		assert_int_equal(s->nodes().size(), 3);
		auto missing = std::ranges::find_if(s->nodes(), [&](const node_record& n) { return n.id == thing; });
		assert_true(missing != s->nodes().end());
		assert_true(missing->missing);
		assert_int_equal(missing->type_version, 9);
		assert_int_equal(s->wires().size(), 2);

		auto store = instance_store::create();
		auto p     = compile(*s, f.c->registry(), *store);
		bool disabled = false;
		for (auto& d : p->disabled()) {
			disabled = disabled || d.node == thing;
		}
		assert_true(disabled);

		assert_string_equal(json_of(*to_data(*s)).c_str(), json.c_str());
	}

	void test_migrate_called(void**)
	{
		fixture f;
		auto    node = knurbs::uuid::generate();
		auto    out  = knurbs::uuid::generate();

		auto old_settings = data::create();
		old_settings->set_int("legacy", 1);
		auto g = from_data(f.c, *file_with({node_entry(node, versioned_id, 1, old_settings, {}, {pin_entry(out, "out")})}));
		assert_int_equal(f.versioned->migrations.load(), 1);
		assert_int_equal(f.versioned->migrated_from.load(), 1);
		auto s = g->snapshot();
		assert_true(s->nodes()[0].settings->get_bool("migrated"));
		assert_int_equal(s->nodes()[0].settings->get_int("legacy"), 1);
		assert_int_equal(s->nodes()[0].type_version, 3);
		assert_false(s->nodes()[0].missing);

		// Saved at the current version: nothing to migrate.
		from_data(f.c, *file_with({node_entry(node, versioned_id, 3, old_settings, {}, {pin_entry(out, "out")})}));
		assert_int_equal(f.versioned->migrations.load(), 1);

		// Saving writes the current version and the migrated settings.
		auto saved = to_data(*s);
		auto nodes = saved->get_array("nodes");
		assert_int_equal(nodes->at(0)->get_int("type-version"), 3);
	}

	void test_newer_type_version_kept_missing(void**)
	{
		fixture f;
		auto    node = knurbs::uuid::generate();
		auto    out  = knurbs::uuid::generate();
		auto    file = file_with({node_entry(node, versioned_id, 4, none(), {}, {pin_entry(out, "out")})});
		std::string json = json_of(*file);

		auto g = from_data(f.c, *data::from_json(json));
		assert_int_equal(f.versioned->migrations.load(), 0);
		assert_true(g->snapshot()->nodes()[0].missing);
		assert_string_equal(json_of(*to_data(*g->snapshot())).c_str(), json.c_str());
	}

	// A node whose type refuses its settings (or is older than the file) loads as missing; the cause is logged and
	// shows in the diagnostic of the compiled node.
	void test_missing_node_keeps_cause(void**)
	{
		fixture f;
		auto    node     = knurbs::uuid::generate();
		auto    out      = knurbs::uuid::generate();
		auto    settings = data::create();
		settings->set_string("refuse", "this");
		auto g = from_data(f.c, *file_with({node_entry(node, versioned_id, 1, settings, {}, {pin_entry(out, "out")})}));
		assert_true(g->snapshot()->nodes()[0].missing);
		{
			std::lock_guard guard(f.log_lock);
			assert_int_equal(f.warnings.size(), 1);
			assert_true(f.warnings[0].find("cannot migrate this") != std::string::npos);
			assert_true(f.warnings[0].find(node.to_string()) != std::string::npos);
		}
		auto store = instance_store::create();
		auto p     = compile(*g->snapshot(), f.c->registry(), *store);
		assert_int_equal(p->disabled().size(), 1);
		assert_string_equal(p->disabled()[0].message.c_str(),
			"missing node type com.example.fake.versioned: migrate from type version 1 failed: cannot migrate this");

		auto newer = from_data(f.c, *file_with({node_entry(node, versioned_id, 4, none(), {}, {pin_entry(out, "out")})}));
		p          = compile(*newer->snapshot(), f.c->registry(), *store);
		assert_string_equal(p->disabled()[0].message.c_str(),
			"missing node type com.example.fake.versioned: saved with type version 4, newer than the installed 3");
	}

	void test_newer_format_rejected(void**)
	{
		fixture f;
		auto    file = file_with({});
		file->set_int("format", 2);
		KNURBS_ASSERT_THROWS(from_data(f.c, *file), knurbs::error::version_mismatch);
		KNURBS_ASSERT_THROWS(read_header(*file), knurbs::error::version_mismatch);
	}

	void test_malformed_rejected(void**)
	{
		fixture f;
		auto    node = knurbs::uuid::generate();
		auto    out  = knurbs::uuid::generate();

		// A wire naming a pin that does not exist.
		auto file = file_with({node_entry(node, source_id, 0, none(), {}, {pin_entry(out, "out")})},
			{wire_entry(out, knurbs::uuid::generate())});
		KNURBS_ASSERT_THROWS(from_data(f.c, *file), knurbs::error::invalid_argument);

		// No format at all.
		auto no_format = file_with({});
		no_format->erase("format");
		KNURBS_ASSERT_THROWS(from_data(f.c, *no_format), knurbs::error::invalid_argument);

		// An ID used twice.
		auto twice = file_with({node_entry(node, source_id, 0, none(), {}, {pin_entry(node, "out")})});
		KNURBS_ASSERT_THROWS(from_data(f.c, *twice), knurbs::error::invalid_argument);

		// A wire into an output.
		auto sink = knurbs::uuid::generate();
		auto in   = knurbs::uuid::generate();
		auto wrong = file_with({node_entry(node, source_id, 0, none(), {}, {pin_entry(out, "out")}),
								   node_entry(sink, "com.example.fake.sink", 0, none(), {}, {pin_entry(in, "in")})},
			{wire_entry(in, out)});
		KNURBS_ASSERT_THROWS(from_data(f.c, *wrong), knurbs::error::invalid_argument);

		// A type that does not agree with the other end of a wire.
		auto scene     = knurbs::uuid::generate();
		auto scene_out = knurbs::uuid::generate();
		auto audio_in  = knurbs::uuid::generate();
		auto mismatch  = file_with({node_entry(scene, scene_id, 0, none(), {}, {pin_entry(scene_out, "audio")}),
									   node_entry(sink, "com.example.fake.sink", 0, none(), {}, {pin_entry(audio_in, "in")})},
			 {wire_entry(scene_out, audio_in)});
		KNURBS_ASSERT_THROWS(from_data(f.c, *mismatch), knurbs::error::invalid_argument);

		// An unknown domain.
		auto domain = file_with({});
		domain->set_string("domain", "com.example.nowhere");
		KNURBS_ASSERT_THROWS(from_data(f.c, *domain), knurbs::error::not_found);
	}

	void test_node_ids_preserved(void**)
	{
		fixture f;
		auto    g = f.pipeline();

		node_id source = g->add_node(source_id, none());
		node_id scene  = g->add_node(scene_id, none());
		g->connect({source, "out"}, {scene, "layer.0.video"});

		auto file = reparsed(*to_data(*g->snapshot()));
		auto g2   = from_data(f.c, *file);
		auto s2   = g2->snapshot();
		auto ids  = ids_of(*s2);
		assert_true(ids == ids_of(*g->snapshot()));
		assert_true(ids.contains(source));
		assert_true(ids.contains(scene));

		node_id added = g2->add_node(add_id, none());
		assert_false(ids.contains(added));
		auto after = g2->snapshot(); // held: a range over a temporary's member would dangle
		for (auto& n : after->nodes()) {
			if (n.id == added) {
				for (auto& p : n.pins) {
					assert_false(ids.contains(p.id));
				}
			}
		}
		// A node added to a loaded graph can be wired like any other.
		g2->connect({added, "out"}, {scene, "layer.1.video"});
	}

} // namespace

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_round_trip),
		cmocka_unit_test(test_missing_type_round_trip),
		cmocka_unit_test(test_migrate_called),
		cmocka_unit_test(test_newer_type_version_kept_missing),
		cmocka_unit_test(test_missing_node_keeps_cause),
		cmocka_unit_test(test_newer_format_rejected),
		cmocka_unit_test(test_malformed_rejected),
		cmocka_unit_test(test_node_ids_preserved),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
