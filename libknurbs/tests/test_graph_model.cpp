#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/domain.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/uuid.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

using knurbs::core;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* source_id     = "com.example.fake.source";
	constexpr const char* add_id        = "com.example.fake.add";
	constexpr const char* mix_id        = "com.example.fake.mix";
	constexpr const char* scene_id      = "com.example.fake.scene";
	constexpr const char* sink_id       = "com.example.fake.sink";
	constexpr const char* transition_id = "com.example.fake.transition";
	constexpr const char* upload_id     = "com.example.fake.upload";
	constexpr const char* gpu_sink_id   = "com.example.fake.gpu-sink";
	constexpr const char* outputs_id    = "com.example.fake.outputs";
	constexpr const char* num_add_id    = "com.example.fake.num-add";

	ref<core> make_core()
	{
		auto c = core::create(core::options{"config", "cache"});
		register_fakes(*c);
		return c;
	}

	ref<graph> make_pipeline(const ref<core>& c)
	{
		return graph::create(c, fakes_detail::pipeline_id);
	}

	ref<knurbs::data> none()
	{
		return knurbs::data::create();
	}

	// The message of the E thrown by f, "<none>" when nothing is thrown, "<other>" for another exception.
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

	const node_record& node_of(const snapshot& s, node_id id)
	{
		for (auto& n : s.nodes()) {
			if (n.id == id) {
				return n;
			}
		}
		fail_msg("node not in snapshot");
		return s.nodes().front();
	}

	bool has_wire(const snapshot& s, pin_id from, pin_id to)
	{
		return std::ranges::any_of(s.wires(), [&](const wire_record& w) { return w.from == from && w.to == to; });
	}

	std::vector<slot_id> slot_ids(const snapshot& s, node_id n)
	{
		std::vector<slot_id> ids;
		for (auto& slot : node_of(s, n).slots) {
			ids.push_back(slot.id);
		}
		return ids;
	}

	bool wires_equal(const std::vector<wire_record>& a, const std::vector<wire_record>& b)
	{
		if (a.size() != b.size()) {
			return false;
		}
		for (auto& w : a) {
			if (!std::ranges::any_of(b, [&](const wire_record& x) { return x.from == w.from && x.to == w.to; })) {
				return false;
			}
		}
		return true;
	}

} // namespace

static void test_ids_are_uuids(void**)
{
	auto c   = make_core();
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto mix = g->add_node(mix_id, none());
	g->connect({src, "out"}, {mix, "in.0"});
	g->add_node(scene_id, none());
	std::set<knurbs::uuid> seen;
	std::size_t            count = 0;
	auto                   snap  = g->snapshot();
	for (auto& n : snap->nodes()) {
		assert_int_equal(n.id.bytes()[6] >> 4, 7);
		seen.insert(n.id);
		++count;
		for (auto& p : n.pins) {
			assert_int_equal(p.id.bytes()[6] >> 4, 7);
			seen.insert(p.id);
			++count;
		}
		for (auto& s : n.slots) {
			assert_int_equal(s.id.bytes()[6] >> 4, 7);
			seen.insert(s.id);
			++count;
		}
	}
	assert_true(count > 6);
	assert_int_equal(seen.size(), count);
}

static void test_add_connect_snapshot(void**)
{
	auto c   = make_core();
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto add = g->add_node(add_id, none());
	auto snk = g->add_node(sink_id, none());
	assert_true(g->connect({src, "out"}, {add, "in"}).empty());
	g->connect({add, "out"}, {snk, "in"});
	auto s = g->snapshot();
	assert_int_equal(s->nodes().size(), 3);
	assert_int_equal(s->wires().size(), 2);
	assert_int_equal(g->revision(), 5);
	assert_int_equal(s->revision(), 5);
	assert_true(s->domain() == fakes_detail::pipeline_id);
	assert_true(has_wire(*s, g->pin({src, "out"}), g->pin({add, "in"})));
	auto ep = s->endpoint_of(g->pin({add, "out"}));
	assert_true(ep.has_value() && ep->node == add && ep->port == "out");
	assert_true(s->pin_of({snk, "in"}) == g->pin({snk, "in"}));
	assert_true(node_of(*s, add).type_id == add_id);
	assert_int_equal(node_of(*s, add).type_version, 1);
	assert_false(node_of(*s, add).missing);
	auto e = g->endpoint_of(g->pin({snk, "in"}));
	assert_true(e.node == snk && e.port == "in");
	KNURBS_ASSERT_THROWS(g->pin({snk, "nope"}), knurbs::error::not_found);
	KNURBS_ASSERT_THROWS(g->endpoint_of(knurbs::uuid::generate()), knurbs::error::not_found);
	KNURBS_ASSERT_THROWS(g->connect({knurbs::uuid::generate(), "out"}, {snk, "in"}), knurbs::error::not_found);
	KNURBS_ASSERT_THROWS(g->connect({src, "nope"}, {snk, "in"}), knurbs::error::invalid_argument);
	// An input used as output, and the other way round.
	KNURBS_ASSERT_THROWS(g->connect({add, "in"}, {snk, "in"}), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(g->connect({src, "out"}, {add, "out"}), knurbs::error::invalid_argument);
	assert_int_equal(g->revision(), 5);
}

static void test_wrong_domain_rejected(void**)
{
	auto c = make_core();
	auto g = make_pipeline(c);
	KNURBS_ASSERT_THROWS(g->add_node(num_add_id, none()), knurbs::error::invalid_argument);
	KNURBS_ASSERT_THROWS(graph::create(c, "com.example.no-such-domain"), knurbs::error::not_found);
	// The domain is frozen once a graph uses it.
	KNURBS_ASSERT_THROWS(pipeline_domain(*c)->add_type("late"), knurbs::error::unsupported);
	assert_int_equal(g->revision(), 0);
}

static void test_fan_out(void**)
{
	auto c   = make_core();
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto a1  = g->add_node(add_id, none());
	auto a2  = g->add_node(add_id, none());
	g->connect({src, "out"}, {a1, "in"});
	g->connect({src, "out"}, {a2, "in"});
	auto s = g->snapshot();
	assert_int_equal(s->wires().size(), 2);
	assert_true(has_wire(*s, g->pin({src, "out"}), g->pin({a1, "in"})));
	assert_true(has_wire(*s, g->pin({src, "out"}), g->pin({a2, "in"})));
}

static void test_input_takes_one_wire(void**)
{
	auto c  = make_core();
	auto g  = make_pipeline(c);
	auto s1 = g->add_node(source_id, none());
	auto s2 = g->add_node(source_id, none());
	auto a  = g->add_node(add_id, none());
	g->connect({s1, "out"}, {a, "in"});
	KNURBS_ASSERT_THROWS(g->connect({s2, "out"}, {a, "in"}), knurbs::error::already_exists);
	KNURBS_ASSERT_THROWS(g->connect({s1, "out"}, {a, "in"}), knurbs::error::already_exists);
	assert_int_equal(g->snapshot()->wires().size(), 1);
}

static void test_type_mismatch(void**)
{
	auto c     = make_core();
	auto g     = make_pipeline(c);
	auto scene = g->add_node(scene_id, none());
	auto src   = g->add_node(source_id, none());
	auto gpu   = g->add_node(gpu_sink_id, none());
	assert_true(thrown<knurbs::error::invalid_argument>([&] { g->connect({scene, "audio"}, {gpu, "in"}); })
				== "type mismatch: audio vs video-gpu");
	assert_true(thrown<knurbs::error::invalid_argument>([&] { g->connect({src, "out"}, {gpu, "in"}); })
				== "type mismatch: video-cpu vs video-gpu");
	assert_true(g->snapshot()->wires().empty());
	assert_int_equal(g->snapshot()->nodes().size(), 3);
}

static void test_bridge_inserted_on_connect(void**)
{
	auto c = make_core();
	pipeline_domain(*c)->set_bridge("video-cpu", "video-gpu", upload_id);
	auto g    = make_pipeline(c);
	auto src  = g->add_node(source_id, none());
	auto gpu  = g->add_node(gpu_sink_id, none());
	auto rev  = g->revision();
	auto made = g->connect({src, "out"}, {gpu, "in"});
	assert_int_equal(made.size(), 1);
	assert_int_equal(g->revision(), rev + 1);
	auto  s  = g->snapshot();
	auto& up = node_of(*s, made[0]);
	assert_true(up.type_id == upload_id);
	assert_true(up.settings->get_bool("auto-inserted"));
	assert_int_equal(s->wires().size(), 2);
	assert_true(has_wire(*s, g->pin({src, "out"}), g->pin({made[0], "in"})));
	assert_true(has_wire(*s, g->pin({made[0], "out"}), g->pin({gpu, "in"})));
}

static void test_inserted_bridge_is_ordinary(void**)
{
	auto c = make_core();
	pipeline_domain(*c)->set_bridge("video-cpu", "video-gpu", upload_id);
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto gpu = g->add_node(gpu_sink_id, none());
	auto up  = g->connect({src, "out"}, {gpu, "in"}).at(0);
	auto settings = knurbs::data::create();
	settings->set_int("quality", 3);
	g->set_settings(up, settings);
	assert_int_equal(node_of(*g->snapshot(), up).settings->get_int("quality"), 3);
	g->remove_node(up);
	auto s = g->snapshot();
	assert_int_equal(s->nodes().size(), 2);
	assert_true(s->wires().empty());
}

static void test_variadic_grows_on_connect(void**)
{
	auto c   = make_core();
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto mix = g->add_node(mix_id, none());
	assert_int_equal(g->slot_count(mix, "in"), 0);
	g->connect({src, "out"}, {mix, "in.0"});
	g->connect({src, "out"}, {mix, "in.1"});
	assert_int_equal(g->slot_count(mix, "in"), 2);
	KNURBS_ASSERT_THROWS(g->connect({src, "out"}, {mix, "in.3"}), knurbs::error::out_of_range);
	assert_int_equal(g->slot_count(mix, "in"), 2);
	KNURBS_ASSERT_THROWS(g->slot_count(mix, "nope"), knurbs::error::invalid_argument);
}

static void test_auto_shrink_moves_up(void**)
{
	auto c   = make_core();
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto mix = g->add_node(mix_id, none());
	for (int i = 0; i < 3; ++i) {
		g->connect({src, "out"}, {mix, "in." + std::to_string(i)});
	}
	auto last = g->pin({mix, "in.2"});
	g->disconnect({mix, "in.1"});
	assert_int_equal(g->slot_count(mix, "in"), 2);
	assert_true(g->endpoint_of(last).port == "in.1");
	assert_true(g->pin({mix, "in.1"}) == last);
	auto s = g->snapshot();
	assert_int_equal(s->wires().size(), 2);
	assert_true(has_wire(*s, g->pin({src, "out"}), last));
}

static void test_group_slots_move_together(void**)
{
	auto c     = make_core();
	auto g     = make_pipeline(c);
	auto src   = g->add_node(source_id, none());
	auto other = g->add_node(scene_id, none());
	auto scene = g->add_node(scene_id, none());
	assert_int_equal(g->add_slot(scene, "layer"), 0);
	assert_int_equal(g->add_slot(scene, "layer"), 1);
	for (auto key : {"layer.0.video", "layer.0.audio", "layer.1.video", "layer.1.audio"}) {
		g->pin({scene, key});
	}
	auto settings = knurbs::data::create();
	settings->set_string("name", "second");
	g->set_slot_settings(scene, "layer", 1, settings);

	g->connect({src, "out"}, {scene, "layer.0.video"});
	g->connect({other, "audio"}, {scene, "layer.0.audio"});
	g->connect({src, "out"}, {scene, "layer.1.video"});
	g->connect({other, "audio"}, {scene, "layer.1.audio"});

	auto before   = g->snapshot();
	auto slot1    = node_of(*before, scene).slots.at(1).id;
	auto video1   = g->pin({scene, "layer.1.video"});
	auto audio1   = g->pin({scene, "layer.1.audio"});
	g->remove_slot(scene, "layer", 0);

	assert_int_equal(g->slot_count(scene, "layer"), 1);
	auto after = g->snapshot();
	assert_int_equal(after->wires().size(), 2);
	assert_true(node_of(*after, scene).slots.at(0).id == slot1);
	assert_true(node_of(*after, scene).slots.at(0).group == "layer");
	assert_true(node_of(*after, scene).slots.at(0).settings->get_string("name") == "second");
	assert_true(g->slot_settings(scene, "layer", 0)->get_string("name") == "second");
	assert_true(g->pin({scene, "layer.0.video"}) == video1);
	assert_true(g->pin({scene, "layer.0.audio"}) == audio1);
	assert_true(has_wire(*after, g->pin({src, "out"}), video1));
	assert_true(has_wire(*after, g->pin({other, "audio"}), audio1));
	KNURBS_ASSERT_THROWS(g->pin({scene, "layer.1.video"}), knurbs::error::not_found);
	KNURBS_ASSERT_THROWS(g->remove_slot(scene, "layer", 1), knurbs::error::out_of_range);
}

static void test_no_auto_shrink_keeps_slot(void**)
{
	auto c     = make_core();
	auto g     = make_pipeline(c);
	auto src   = g->add_node(source_id, none());
	auto other = g->add_node(scene_id, none());
	auto scene = g->add_node(scene_id, none());
	g->connect({src, "out"}, {scene, "layer.0.video"});
	g->connect({other, "audio"}, {scene, "layer.0.audio"});
	auto settings = knurbs::data::create();
	settings->set_int("opacity", 50);
	g->set_slot_settings(scene, "layer", 0, settings);
	g->disconnect({scene, "layer.0.video"});
	g->disconnect({scene, "layer.0.audio"});
	assert_int_equal(g->slot_count(scene, "layer"), 1);
	assert_int_equal(g->slot_settings(scene, "layer", 0)->get_int("opacity"), 50);
	KNURBS_ASSERT_THROWS(g->disconnect({scene, "layer.0.audio"}), knurbs::error::not_found);
}

static void test_move_slot(void**)
{
	auto c     = make_core();
	auto g     = make_pipeline(c);
	auto src   = g->add_node(source_id, none());
	auto scene = g->add_node(scene_id, none());
	for (int i = 0; i < 3; ++i) {
		g->connect({src, "out"}, {scene, "layer." + std::to_string(i) + ".video"});
	}
	auto before = g->snapshot();
	auto ids    = slot_ids(*before, scene);
	auto pin2   = g->pin({scene, "layer.2.video"});
	g->move_slot(scene, "layer", 2, 0);
	auto after = g->snapshot();
	assert_true(slot_ids(*after, scene) == (std::vector<slot_id>{ids[2], ids[0], ids[1]}));
	assert_true(wires_equal(before->wires(), after->wires()));
	assert_true(g->endpoint_of(pin2).port == "layer.0.video");
	KNURBS_ASSERT_THROWS(g->move_slot(scene, "layer", 3, 0), knurbs::error::out_of_range);
	g->add_slot(scene, "layer", 1);
	assert_int_equal(g->slot_count(scene, "layer"), 4);
	assert_true(slot_ids(*g->snapshot(), scene)[0] == ids[2]);
	assert_true(slot_ids(*g->snapshot(), scene)[2] == ids[0]);
	KNURBS_ASSERT_THROWS(g->add_slot(scene, "layer", 5), knurbs::error::out_of_range);
}

static void test_max_slots(void**)
{
	auto c   = make_core();
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto tr  = g->add_node(transition_id, none());
	assert_int_equal(g->slot_count(tr, "scene"), 2);
	g->connect({src, "out"}, {tr, "scene.1.video"});
	KNURBS_ASSERT_THROWS(g->connect({src, "out"}, {tr, "scene.2.video"}), knurbs::error::out_of_range);
	KNURBS_ASSERT_THROWS(g->add_slot(tr, "scene"), knurbs::error::out_of_range);
	assert_int_equal(g->slot_count(tr, "scene"), 2);
}

static void test_min_slots(void**)
{
	auto c   = make_core();
	auto g   = graph::create(c, fakes_detail::numbers_domain_id);
	auto k   = g->add_node("com.example.fake.const", none());
	auto add = g->add_node(num_add_id, none());
	assert_int_equal(g->slot_count(add, "operands"), 2);
	KNURBS_ASSERT_THROWS(g->remove_slot(add, "operands", 0), knurbs::error::invalid_argument);
	for (int i = 0; i < 3; ++i) {
		g->connect({k, "out"}, {add, "operands." + std::to_string(i)});
	}
	assert_int_equal(g->slot_count(add, "operands"), 3);
	g->disconnect({add, "operands.0"});
	assert_int_equal(g->slot_count(add, "operands"), 2);
	g->disconnect({add, "operands.0"});
	assert_int_equal(g->slot_count(add, "operands"), 2);
	g->disconnect({add, "operands.1"});
	assert_int_equal(g->slot_count(add, "operands"), 2);
	assert_true(g->snapshot()->wires().empty());
}

static void test_remove_node_drops_wires_and_publications(void**)
{
	auto c   = make_core();
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto add = g->add_node(add_id, none());
	auto snk = g->add_node(sink_id, none());
	g->connect({src, "out"}, {add, "in"});
	g->connect({add, "out"}, {snk, "in"});
	g->publish({add, "out"}, "program");
	g->publish({src, "out"}, "raw");
	g->remove_node(add);
	auto s = g->snapshot();
	assert_int_equal(s->nodes().size(), 2);
	assert_true(s->wires().empty());
	assert_int_equal(s->published().size(), 1);
	assert_true(s->published()[0].name == "raw");
	KNURBS_ASSERT_THROWS(g->remove_node(add), knurbs::error::not_found);
	// The input is free again.
	g->connect({src, "out"}, {snk, "in"});
}

static void test_settings_change_drops_vanished_port_wires(void**)
{
	auto c        = make_core();
	auto g        = make_pipeline(c);
	auto settings = knurbs::data::create();
	settings->set_int("outputs", 3);
	auto outs = g->add_node(outputs_id, settings);
	auto a1   = g->add_node(add_id, none());
	auto a3   = g->add_node(add_id, none());
	g->connect({outs, "out-1"}, {a1, "in"});
	g->connect({outs, "out-3"}, {a3, "in"});
	g->publish({outs, "out-3"}, "third");
	auto pin1 = g->pin({outs, "out-1"});
	settings  = knurbs::data::create();
	settings->set_int("outputs", 2);
	g->set_settings(outs, settings);
	auto s = g->snapshot();
	assert_int_equal(s->wires().size(), 1);
	assert_true(g->pin({outs, "out-1"}) == pin1);
	assert_true(has_wire(*s, pin1, g->pin({a1, "in"})));
	assert_true(s->published().empty());
	KNURBS_ASSERT_THROWS(g->pin({outs, "out-3"}), knurbs::error::not_found);
	assert_int_equal(node_of(*s, outs).pins.size(), 2);
	settings->set_int("outputs", 4);
	g->set_settings(outs, settings);
	assert_true(g->pin({outs, "out-1"}) == pin1);
	assert_int_equal(node_of(*g->snapshot(), outs).pins.size(), 4);
}

static void test_missing_type_node_keeps_wires(void**)
{
	auto c   = make_core();
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto snk = g->add_node(sink_id, none());
	auto m   = g->add_node("com.example.unknown", none());
	g->connect({src, "out"}, {m, "whatever"});
	g->connect({m, "some.output"}, {snk, "in"});
	auto  s  = g->snapshot();
	auto& mn = node_of(*s, m);
	assert_true(mn.missing);
	assert_true(mn.type_id == "com.example.unknown");
	assert_int_equal(mn.pins.size(), 2);
	assert_int_equal(s->wires().size(), 2);
	assert_false(g->port_type({m, "whatever"}).has_value());
	// The pin keeps its direction.
	KNURBS_ASSERT_THROWS(g->connect({m, "whatever"}, {snk, "in"}), knurbs::error::invalid_argument);
}

static void test_snapshot_is_immutable(void**)
{
	auto c        = make_core();
	auto g        = make_pipeline(c);
	auto settings = knurbs::data::create();
	settings->set_int("add", 1);
	auto src = g->add_node(source_id, none());
	auto add = g->add_node(add_id, settings);
	auto s   = g->snapshot();
	settings->set_int("add", 2);
	g->connect({src, "out"}, {add, "in"});
	g->set_settings(add, settings);
	g->add_node(sink_id, none());
	assert_int_equal(s->nodes().size(), 2);
	assert_true(s->wires().empty());
	assert_int_equal(s->revision(), 2);
	assert_int_equal(node_of(*s, add).settings->get_int("add"), 1);
	auto s2 = g->snapshot();
	settings->set_int("add", 3);
	assert_int_equal(node_of(*s2, add).settings->get_int("add"), 2);
}

static void test_publish_names(void**)
{
	auto c   = make_core();
	auto g   = make_pipeline(c);
	auto src = g->add_node(source_id, none());
	auto snk = g->add_node(sink_id, none());
	KNURBS_ASSERT_THROWS(g->publish({src, "out"}, "Cam"), knurbs::error::invalid_argument);
	g->publish({src, "out"}, "cam-soft");
	KNURBS_ASSERT_THROWS(g->publish({src, "out"}, "cam-soft"), knurbs::error::already_exists);
	KNURBS_ASSERT_THROWS(g->publish({snk, "in"}, "input"), knurbs::error::invalid_argument);
	auto s = g->snapshot();
	assert_int_equal(s->published().size(), 1);
	assert_true(s->published()[0].output == g->pin({src, "out"}));
	g->unpublish("cam-soft");
	assert_true(g->snapshot()->published().empty());
	KNURBS_ASSERT_THROWS(g->unpublish("cam-soft"), knurbs::error::not_found);
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_ids_are_uuids),
		cmocka_unit_test(test_add_connect_snapshot),
		cmocka_unit_test(test_wrong_domain_rejected),
		cmocka_unit_test(test_fan_out),
		cmocka_unit_test(test_input_takes_one_wire),
		cmocka_unit_test(test_type_mismatch),
		cmocka_unit_test(test_bridge_inserted_on_connect),
		cmocka_unit_test(test_inserted_bridge_is_ordinary),
		cmocka_unit_test(test_variadic_grows_on_connect),
		cmocka_unit_test(test_auto_shrink_moves_up),
		cmocka_unit_test(test_group_slots_move_together),
		cmocka_unit_test(test_no_auto_shrink_keeps_slot),
		cmocka_unit_test(test_move_slot),
		cmocka_unit_test(test_max_slots),
		cmocka_unit_test(test_min_slots),
		cmocka_unit_test(test_remove_node_drops_wires_and_publications),
		cmocka_unit_test(test_settings_change_drops_vanished_port_wires),
		cmocka_unit_test(test_missing_type_node_keeps_wires),
		cmocka_unit_test(test_snapshot_is_immutable),
		cmocka_unit_test(test_publish_names),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
