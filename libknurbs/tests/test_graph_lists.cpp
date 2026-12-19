#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/domain.hpp"
#include "knurbs/graph/executor.hpp"
#include "knurbs/graph/file.hpp"
#include "knurbs/graph/graph.hpp"

#include "graph-fakes.hpp"
#include "graph-repeat-helpers.hpp"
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
	constexpr const char* counter_id = "com.example.lists.counter";
	constexpr const char* int_rec_id = "com.example.lists.int-record";
	constexpr const char* ctl_rec_id = "com.example.lists.control-record";
	constexpr const char* make_list  = "com.xaymar.knurbs.graph.make-list";
	constexpr const char* get_id     = "com.xaymar.knurbs.graph.get";
	constexpr const char* length_id  = "com.xaymar.knurbs.graph.length";
	constexpr const char* concat_id  = "com.xaymar.knurbs.graph.concat";
	constexpr const char* source_id  = "com.example.fake.source";
	constexpr const char* sink_id    = "com.example.fake.sink";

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

	// numbers domain: an int output `out` that counts up from the setting `add`, one per tick.
	class counter final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			int next_ = 0;

			public:
			using fake_instance::fake_instance;
			format_map output_formats(const format_map&, const data&) override
			{
				return {};
			}
			value_map process(process_context&) override
			{
				return {{"out", value{knurbs::make<fake_payload>(static_cast<int>(add_) + next_++), {}}}};
			}
		};

		public:
		counter() : fake_type(counter_id, fakes_detail::numbers_domain_id) {}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({}, {fakes_detail::port("out", "int")})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats);
			inst->update(settings);
			return inst;
		}
	};

	// A clock root (60 per second) that records what its input `in` (of the setting `type`) gets: the payload of a
	// fake_payload, the int `value` of a data payload, -1 for the fallback value.
	class recorder final : public fakes_detail::fake_type {
		class instance final : public fakes_detail::fake_instance {
			std::shared_ptr<std::vector<int>> seen_;

			public:
			instance(std::shared_ptr<fake_stats> s, std::shared_ptr<std::vector<int>> seen)
				: fake_instance(std::move(s)), seen_(std::move(seen))
			{}
			format_map output_formats(const format_map&, const data&) override
			{
				return {};
			}
			value_map process(process_context& ctx) override
			{
				auto& v = ctx.inputs().at("in");
				if (auto* p = dynamic_cast<fake_payload*>(v.payload.get())) {
					seen_->push_back(p->value);
				} else if (auto* d = dynamic_cast<data*>(v.payload.get())) {
					seen_->push_back(static_cast<int>(d->get_int("value")));
				} else {
					seen_->push_back(-1);
				}
				return {};
			}
		};

		std::string type_;

		public:
		std::shared_ptr<std::vector<int>> seen = std::make_shared<std::vector<int>>();

		recorder(const char* id, const char* domain, std::string type) : fake_type(id, domain), type_(std::move(type)) {}
		node_flags flags() const noexcept override
		{
			return node_flags::clock_root;
		}
		std::optional<rate> clock_rate(const data&) const override
		{
			return rate{60, 1};
		}
		port_set ports(const data&) const override
		{
			return {{fakes_detail::single({fakes_detail::port("in", type_)}, {})}};
		}
		ref<node_instance> create(const data& settings) const override
		{
			auto inst = knurbs::make<instance>(stats, seen);
			inst->update(settings);
			return inst;
		}
	};

	struct fixture {
		ref<core>           c = core::create(core::options{"config", "cache"});
		ref<graph>          g;
		ref<instance_store> store = instance_store::create();
		ref<executor>       exec;

		explicit fixture(const char* domain_id = fakes_detail::numbers_domain_id)
		{
			register_fakes(*c);
			c->registry().add(knurbs::make<fake_pack>());
			c->registry().add(knurbs::make<fake_unpack>());
			c->registry().add(knurbs::make<fake_wrap>());
			c->registry().add(knurbs::make<counter>());
			c->registry().add(knurbs::make<recorder>(int_rec_id, fakes_detail::numbers_domain_id, "int"));
			c->registry().add(knurbs::make<recorder>(ctl_rec_id, fakes_detail::pipeline_id, "control"));
			g = graph::create(c, domain_id);
		}
		~fixture()
		{
			if (exec) {
				exec->stop();
			}
		}

		node_id with(const char* type, const char* key, std::int64_t v)
		{
			auto s = data::create();
			s->set_int(key, v);
			return g->add_node(type, s);
		}
		node_id get(std::int64_t index, const char* mode = "absolute")
		{
			auto s = data::create();
			s->set_int("index", index);
			s->set_string("mode", mode);
			return g->add_node(get_id, s);
		}
		ref<plan> compile_now()
		{
			auto p = compile(*g->snapshot(), c->registry(), *store);
			for (auto& d : p->disabled()) {
				print_message("disabled: %s\n", d.message.c_str());
			}
			assert_true(p->disabled().empty());
			if (!exec) {
				exec = executor::create(c, store, {});
			}
			exec->set_plan(p);
			return p;
		}
		std::vector<int> seen(const char* id)
		{
			return *dynamic_cast<recorder&>(*c->registry().find(id)).seen;
		}
		std::vector<int> items(const endpoint& e, timestamp t)
		{
			std::vector<int> result;
			auto*            list = dynamic_cast<value_list*>(exec->result(e, t).payload.get());
			assert_non_null(list);
			for (std::size_t i = 0; i < list->size(); ++i) {
				auto* p = dynamic_cast<fake_payload*>(list->at(i).payload.get());
				result.push_back(p ? p->value : -1);
			}
			return result;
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
	auto snap = f.g->snapshot();
	for (auto& n : snap->nodes()) {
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

// --- core list nodes ---

// make-list gathers its items in slot order and get picks one, for an element type that is no video type: the values
// follow their sources tick by tick.
static void test_make_list_get_values(void**)
{
	fixture f;
	auto    a    = f.with(counter_id, "add", 10);
	auto    b    = f.with(counter_id, "add", 20);
	auto    c    = f.with(counter_id, "add", 30);
	auto    list = f.g->add_node(make_list, data::create());
	auto    pick = f.get(2);
	auto    rec  = f.g->add_node(int_rec_id, data::create());
	f.g->connect({a, "out"}, {list, "items.0"});
	f.g->connect({b, "out"}, {list, "items.1"});
	f.g->connect({c, "out"}, {list, "items.2"});
	assert_true(f.g->port_type({list, "out"}) == "list.int");
	f.g->connect({list, "out"}, {pick, "list"});
	assert_true(f.g->port_type({pick, "out"}) == "int");
	f.g->connect({pick, "out"}, {rec, "in"});
	auto p = f.compile_now();
	// No item has a format, but the list's length is known.
	assert_string_equal(p->output_format({list, "out"})->describe().c_str(), "list.int[none, none, none]");
	for (timestamp t : {0, 16'666'666, 33'333'333}) {
		f.exec->tick(rec, t);
	}
	assert_true(f.seen(int_rec_id) == std::vector<int>({30, 31, 32}));
	assert_true(f.items({list, "out"}, 33'333'333) == std::vector<int>({12, 22, 32}));
	// Removing the last item's wire shrinks the list.
	f.g->disconnect({list, "items.2"});
	assert_int_equal(f.g->slot_count(list, "items"), 2);
}

// The same for video frames, with their formats.
static void test_make_list_get_video(void**)
{
	fixture f(fakes_detail::pipeline_id);
	auto    a    = f.g->add_node(source_id, data::create());
	auto    s    = data::create();
	s->set_string("format", "hdr");
	auto b    = f.g->add_node(source_id, s);
	auto list = f.g->add_node(make_list, data::create());
	auto pick = f.get(1);
	auto rec  = f.g->add_node(sink_id, data::create());
	f.g->connect({a, "out"}, {list, "items.0"});
	f.g->connect({b, "out"}, {list, "items.1"});
	f.g->connect({list, "out"}, {pick, "list"});
	f.g->connect({pick, "out"}, {rec, "in"});
	assert_true(f.g->port_type({list, "out"}) == "list.video-cpu");
	auto p = f.compile_now();
	assert_string_equal(p->output_format({list, "out"})->describe().c_str(), "list.video-cpu[video-cpu:rgba, video-cpu:hdr]");
	assert_string_equal(p->output_format({pick, "out"})->describe().c_str(), "video-cpu:hdr");
	f.exec->tick(rec, 0);
	f.exec->tick(rec, 16'666'666);
	auto& r = *dynamic_cast<fake_sink&>(*f.c->registry().find(sink_id)).record;
	assert_int_equal(r.entries.size(), 2);
	assert_int_equal(r.entries[0].second, 1);
	assert_int_equal(r.entries[1].second, 2);
}

// length gives the length of a list as a control value.
static void test_length_value(void**)
{
	fixture f(fakes_detail::pipeline_id);
	auto    list = f.g->add_node(make_list, data::create());
	for (int i = 0; i < 3; ++i) {
		auto src = f.g->add_node(source_id, data::create());
		f.g->connect({src, "out"}, {list, "items." + std::to_string(i)});
	}
	auto len = f.g->add_node(length_id, data::create());
	auto rec = f.g->add_node(ctl_rec_id, data::create());
	f.g->connect({list, "out"}, {len, "list"});
	assert_true(f.g->port_type({len, "out"}) == "control");
	f.g->connect({len, "out"}, {rec, "in"});
	f.compile_now();
	f.exec->tick(rec, 0);
	assert_true(f.seen(ctl_rec_id) == std::vector<int>({3}));
	// length needs the pipeline domain's control type: it is not available in other domains.
	fixture numbers;
	KNURBS_ASSERT_THROWS(numbers.g->add_node(length_id, data::create()), knurbs::error::invalid_argument);
}

// concat joins its lists in slot order; its format is the items' formats in that order.
static void test_concat_order(void**)
{
	fixture f;
	auto    first  = f.g->add_node(make_list, data::create());
	auto    second = f.g->add_node(make_list, data::create());
	auto    s      = data::create();
	s->set_string("type", "int");
	s->set_string("format", "k");
	auto k = f.g->add_node(const_id, s);
	f.g->connect({f.with(counter_id, "add", 1), "out"}, {first, "items.0"});
	f.g->connect({f.with(counter_id, "add", 2), "out"}, {first, "items.1"});
	f.g->connect({k, "out"}, {second, "items.0"});
	auto cat = f.g->add_node(concat_id, data::create());
	f.g->connect({second, "out"}, {cat, "lists.0"});
	f.g->connect({first, "out"}, {cat, "lists.1"});
	assert_true(f.g->port_type({cat, "out"}) == "list.int");
	auto pick = f.get(0);
	auto rec  = f.g->add_node(int_rec_id, data::create());
	f.g->connect({cat, "out"}, {pick, "list"});
	f.g->connect({pick, "out"}, {rec, "in"});
	auto p = f.compile_now();
	assert_string_equal(p->output_format({cat, "out"})->describe().c_str(), "list.int[int:k, none, none]");
	f.exec->tick(rec, 0);
	assert_true(f.items({cat, "out"}, 0) == std::vector<int>({0, 1, 2}));
	// Lists of another element type don't go in.
	auto floats = f.g->add_node(make_list, data::create());
	auto fs     = data::create();
	fs->set_string("type", "float");
	f.g->connect({f.g->add_node(const_id, fs), "out"}, {floats, "items.0"});
	KNURBS_ASSERT_THROWS(f.g->connect({floats, "out"}, {cat, "lists.2"}), knurbs::error::invalid_argument);
}

// A list input whose value is the fallback still counts for its compile-time length: a constant-index get behind a
// concat picks the item the compile said it would.
static void test_concat_keeps_length_of_fallback_input(void**)
{
	fixture f;
	auto    packed = f.g->add_node(pack_id, data::create()); // reports 2 items, but its process gives nothing
	auto    s      = data::create();
	s->set_string("type", "int");
	s->set_string("format", "k");
	f.g->connect({f.g->add_node(const_id, s), "out"}, {packed, "items.0"});
	f.g->connect({f.g->add_node(const_id, s), "out"}, {packed, "items.1"});
	auto tail = f.g->add_node(make_list, data::create());
	f.g->connect({f.with(counter_id, "add", 7), "out"}, {tail, "items.0"});
	auto cat = f.g->add_node(concat_id, data::create());
	f.g->connect({packed, "out"}, {cat, "lists.0"});
	f.g->connect({tail, "out"}, {cat, "lists.1"});
	auto pick = f.get(2);
	auto rec  = f.g->add_node(int_rec_id, data::create());
	f.g->connect({cat, "out"}, {pick, "list"});
	f.g->connect({pick, "out"}, {rec, "in"});
	auto p = f.compile_now();
	assert_true(p->warnings().empty());
	f.exec->tick(rec, 0);
	assert_true(f.items({cat, "out"}, 0) == std::vector<int>({-1, -1, 7}));
	assert_true(f.seen(int_rec_id) == std::vector<int>({7}));
}

// An index outside the list gives the fallback value (the node still runs), and the compile says so when it can tell.
static void test_get_out_of_range(void**)
{
	fixture f;
	auto    list = f.g->add_node(make_list, data::create());
	f.g->connect({f.with(counter_id, "add", 1), "out"}, {list, "items.0"});
	f.g->connect({f.with(counter_id, "add", 2), "out"}, {list, "items.1"});
	auto pick = f.get(5);
	auto rec  = f.g->add_node(int_rec_id, data::create());
	f.g->connect({list, "out"}, {pick, "list"});
	f.g->connect({pick, "out"}, {rec, "in"});
	auto p = f.compile_now();
	assert_int_equal(p->warnings().size(), 1);
	assert_true(p->warnings()[0].node == pick);
	assert_string_equal(p->warnings()[0].message.c_str(), "get: index 5 is out of range (the list has 2 items)");
	assert_null(p->output_format({pick, "out"}).get());
	f.exec->tick(rec, 0);
	assert_true(f.seen(int_rec_id) == std::vector<int>({-1}));
	// In range again: no warning.
	auto s = data::create();
	s->set_int("index", 1);
	f.g->set_settings(pick, s);
	p = f.compile_now();
	assert_true(p->warnings().empty());
	f.exec->tick(rec, 16'666'666);
	assert_true(f.seen(int_rec_id) == std::vector<int>({-1, 3}));
}

// A list of video-cpu does not go into a list of video-gpu, even though a video-cpu frame would be uploaded.
static void test_core_lists_not_bridged(void**)
{
	fixture f(fakes_detail::pipeline_id);
	pipeline_domain(*f.c)->set_bridge("video-cpu", "video-gpu", upload_id);
	auto cpu = f.g->add_node(make_list, data::create());
	f.g->connect({f.g->add_node(source_id, data::create()), "out"}, {cpu, "items.0"});
	auto pick = f.get(0);
	f.g->connect({pick, "out"}, {f.g->add_node("com.example.fake.gpu-sink", data::create()), "in"});
	assert_true(f.g->port_type({pick, "list"}) == "list.video-gpu");
	assert_true(thrown<knurbs::error::invalid_argument>([&] { f.g->connect({cpu, "out"}, {pick, "list"}); })
				== "type mismatch: list.video-cpu vs list.video-gpu");
	// Element by element it is the user's: get, then the bridge, then make-list.
	auto each = f.get(0);
	f.g->connect({cpu, "out"}, {each, "list"});
	auto gpu = f.g->add_node(make_list, data::create());
	f.g->connect({gpu, "out"}, {pick, "list"});
	auto ids = f.g->connect({each, "out"}, {gpu, "items.0"});
	assert_int_equal(ids.size(), 1); // the upload node
	assert_true(f.g->port_type({gpu, "items.0"}) == "video-gpu");
}

// List types are written as their IDs (here in the settings of repeat groups) and read back.
static void test_file_round_trip(void**)
{
	using namespace repeat_helpers;
	fixture f(fakes_detail::pipeline_id);
	auto    add  = pass_node("com.example.fake.add");
	auto    down = carried_chain(add, 3);
	down.collect = {{"levels", add.out().id, "video-cpu"}};
	inner_node pick{uuid::generate(), get_id, data::create(), {{uuid::generate(), "list", false}, {uuid::generate(), "out", true}}};
	inner_node sink{uuid::generate(), sink_id, data::create(), {{uuid::generate(), "in", false}}};
	repeat_def up;
	up.count  = 3;
	up.graph  = graph_data({pick, sink}, {{pick.out().id, sink.in().id}});
	up.inputs = {{"list", pick.in("list").id, "list.video-cpu"}};

	auto src    = f.g->add_node(source_id, data::create());
	auto first  = f.g->add_node("com.xaymar.knurbs.graph.repeat", down.settings());
	auto second = f.g->add_node("com.xaymar.knurbs.graph.repeat", up.settings());
	auto len    = f.g->add_node(length_id, data::create());
	f.g->connect({src, "out"}, {first, "v"});
	f.g->connect({first, "levels"}, {second, "list"});
	f.g->connect({first, "levels"}, {len, "list"});
	assert_true(f.g->port_type({first, "levels"}) == "list.video-cpu");
	f.compile_now();

	auto json = to_data(*f.g->snapshot())->to_json();
	assert_non_null(std::strstr(json.c_str(), "\"list.video-cpu\""));
	auto g2 = from_data(f.c, *data::from_json(json));
	assert_true(g2->port_type({first, "levels"}) == "list.video-cpu");
	assert_true(g2->port_type({second, "list"}) == "list.video-cpu");
	assert_true(g2->port_type({len, "list"}) == "list.video-cpu");
	assert_string_equal(to_data(*g2->snapshot())->to_json().c_str(), json.c_str());

	// A repeat group that collects lists declares lists of lists: that is refused.
	auto bad = down;
	bad.collect = {{"levels", add.out().id, "list.video-cpu"}};
	KNURBS_ASSERT_THROWS(f.g->add_node("com.xaymar.knurbs.graph.repeat", bad.settings()), knurbs::error::invalid_argument);
}

// A get inside a repeat group whose iteration runs past the list warns on the repeat node.
static void test_get_warning_in_repeat_group(void**)
{
	using namespace repeat_helpers;
	fixture f;
	auto    s = data::create();
	s->set_string("mode", "iteration");
	inner_node pick{uuid::generate(), get_id, s, {{uuid::generate(), "list", false}, {uuid::generate(), "out", true}}};
	repeat_def group;
	group.count   = 3;
	group.graph   = graph_data({pick});
	group.inputs  = {{"list", pick.in("list").id, "list.int"}};
	group.outputs = {{"v", pick.out().id, "int"}};

	auto list = f.g->add_node(make_list, data::create());
	f.g->connect({f.with(counter_id, "add", 1), "out"}, {list, "items.0"});
	f.g->connect({f.with(counter_id, "add", 2), "out"}, {list, "items.1"});
	auto rep = f.g->add_node("com.xaymar.knurbs.graph.repeat", group.settings());
	auto rec = f.g->add_node(int_rec_id, data::create());
	f.g->connect({list, "out"}, {rep, "list"});
	f.g->connect({rep, "v"}, {rec, "in"});
	auto p = f.compile_now();
	assert_int_equal(p->warnings().size(), 1);
	assert_true(p->warnings()[0].node == rep);
	assert_non_null(std::strstr(p->warnings()[0].message.c_str(), "get: index 2 is out of range (the list has 2 items)"));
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
		cmocka_unit_test(test_make_list_get_values),
		cmocka_unit_test(test_make_list_get_video),
		cmocka_unit_test(test_length_value),
		cmocka_unit_test(test_concat_order),
		cmocka_unit_test(test_concat_keeps_length_of_fallback_input),
		cmocka_unit_test(test_get_out_of_range),
		cmocka_unit_test(test_core_lists_not_bridged),
		cmocka_unit_test(test_file_round_trip),
		cmocka_unit_test(test_get_warning_in_repeat_group),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
