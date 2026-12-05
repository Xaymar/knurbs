#pragma once

// Fake formats, domains and node types for the graph tests.

#include <atomic>
#include <chrono>
#include <latch>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/graph/domain.hpp"
#include "knurbs/graph/node.hpp"
#include "knurbs/registry.hpp"

namespace fakes_detail {
	inline constexpr const char* numbers_domain_id = "com.example.numbers";
	inline constexpr const char* pipeline_id       = "com.xaymar.knurbs.graph.pipeline";
} // namespace fakes_detail

class fake_format final : public knurbs::graph::format {
	std::string type_;
	std::string name_;

	public:
	fake_format(std::string type, std::string name) : type_(std::move(type)), name_(std::move(name)) {}
	std::string_view type() const noexcept override
	{
		return type_;
	}
	bool equals(const knurbs::graph::format& other) const noexcept override
	{
		auto* o = dynamic_cast<const fake_format*>(&other);
		return o && o->type_ == type_ && o->name_ == name_;
	}
	std::string describe() const override
	{
		return type_ + ":" + name_;
	}
	const std::string& name() const noexcept
	{
		return name_;
	}
};

class fake_payload final : public knurbs::object {
	public:
	explicit fake_payload(int v) : value(v) {}
	int value;
};

// Call counters, shared between a fake node type and the instances it creates.
struct fake_stats {
	std::atomic<int> process{0};
	std::atomic<int> update{0};
	std::atomic<int> activate{0};
	std::atomic<int> deactivate{0};
};

// (time, payload) pairs recorded by fake_sink.
struct fake_record {
	std::mutex                                       lock;
	std::vector<std::pair<knurbs::graph::timestamp, int>> entries;
};

using knurbs::ref;

namespace fakes_detail {

	inline std::int64_t int_or(const knurbs::data& d, std::string_view key, std::int64_t def)
	{
		return d.has(key) ? d.get_int(key) : def;
	}
	inline std::string string_or(const knurbs::data& d, std::string_view key, std::string def)
	{
		return d.has(key) ? d.get_string(key) : std::move(def);
	}
	inline bool bool_or(const knurbs::data& d, std::string_view key, bool def)
	{
		return d.has(key) ? d.get_bool(key) : def;
	}

	inline int payload_of(const knurbs::graph::value_map& in, std::string_view key)
	{
		auto it = in.find(key);
		if (it == in.end() || !it->second.payload) {
			return 0;
		}
		auto* p = dynamic_cast<fake_payload*>(it->second.payload.get());
		return p ? p->value : 0;
	}

	inline knurbs::graph::port_group single(std::vector<knurbs::graph::port_decl> in, std::vector<knurbs::graph::port_decl> out)
	{
		knurbs::graph::port_group g;
		g.name    = "ports";
		g.count   = knurbs::graph::arity::single;
		g.inputs  = std::move(in);
		g.outputs = std::move(out);
		return g;
	}

	inline knurbs::graph::port_decl port(std::string name, std::string type)
	{
		return knurbs::graph::port_decl{std::move(name), knurbs::graph::type_expr{std::move(type), {}, {}}, true};
	}

	// Common instance state: counters, the reported format name and the settings every fake reads. The compiler may
	// update() an instance while the running plan calls its process(): `add` is atomic, and the other settings are
	// only written when they change (the graph tests change them only while nothing runs).
	class fake_instance : public knurbs::graph::node_instance {
		protected:
		std::shared_ptr<fake_stats> stats_;
		std::string                 format_ = "rgba";
		std::atomic<std::int64_t>   add_{0};
		std::string                 pick_   = "a";
		bool                        throw_  = false;
		std::int64_t                fps_    = 60;

		public:
		explicit fake_instance(std::shared_ptr<fake_stats> s) : stats_(std::move(s)) {}
		void update(const knurbs::data& settings) override
		{
			++stats_->update;
			add_ = int_or(settings, "add", 0);
			assign(format_, string_or(settings, "format", "rgba"));
			assign(pick_, string_or(settings, "pick", "a"));
			assign(throw_, bool_or(settings, "throw", false));
			assign(fps_, int_or(settings, "fps", 60));
		}
		template<class T, class U>
		static void assign(T& field, U&& v)
		{
			if (field != v) {
				field = std::forward<U>(v);
			}
		}
		// The format name wanted on the inputs (setting `wants`; empty: the offered one), and the one reported for the
		// outputs (setting `format`), for the settings a plan is compiled with.
		virtual std::string wants_of(const knurbs::data& settings) const
		{
			return string_or(settings, "wants", "");
		}
		virtual std::string format_of(const knurbs::data& settings) const
		{
			return string_or(settings, "format", "rgba");
		}
		ref<knurbs::graph::format> wanted_format(std::string_view key, const ref<knurbs::graph::format>& offered, const knurbs::data& settings) override
		{
			auto wants = wants_of(settings);
			auto port  = string_or(settings, "wants-port", "");
			if (wants.empty() || !offered || (!port.empty() && key != port)) {
				return offered;
			}
			return knurbs::make<fake_format>(std::string(offered->type()), wants);
		}
		void activate() override
		{
			++stats_->activate;
		}
		void deactivate() override
		{
			++stats_->deactivate;
		}
		ref<knurbs::graph::format> fmt(std::string type) const
		{
			return knurbs::make<fake_format>(std::move(type), format_);
		}
		ref<knurbs::graph::format> fmt(std::string type, const knurbs::data& settings) const
		{
			return knurbs::make<fake_format>(std::move(type), format_of(settings));
		}
		knurbs::graph::value make_value(int v, std::string type) const
		{
			return knurbs::graph::value{knurbs::make<fake_payload>(v), fmt(std::move(type))};
		}
	};

	// Common type state: ID, domain, counters.
	class fake_type : public knurbs::graph::node_type {
		std::string id_;
		std::string domain_;

		public:
		std::shared_ptr<fake_stats> stats = std::make_shared<fake_stats>();

		fake_type(std::string id, std::string domain) : id_(std::move(id)), domain_(std::move(domain)) {}
		std::string_view id() const noexcept override
		{
			return id_;
		}
		std::string_view domain() const noexcept override
		{
			return domain_;
		}
		std::string_view category() const noexcept override
		{
			return "Fakes";
		}
	};

} // namespace fakes_detail

using namespace knurbs::graph;

// --- pipeline domain fakes ---

class fake_source final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		int counter_ = 0;

		public:
		using fake_instance::fake_instance;
		format_map output_formats(const format_map&, const knurbs::data& settings) override
		{
			return {{"out", fmt("video-cpu", settings)}};
		}
		value_map process(process_context&) override
		{
			++stats_->process;
			return {{"out", make_value(++counter_, "video-cpu")}};
		}
	};

	public:
	fake_source() : fake_type("com.example.fake.source", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

class fake_add final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		public:
		using fake_instance::fake_instance;
		format_map output_formats(const format_map& inputs, const knurbs::data& settings) override
		{
			// Passes the format of its input on.
			if (auto in = inputs.find("in"); in != inputs.end() && in->second) {
				return {{"out", in->second}};
			}
			return {{"out", fmt("video-cpu", settings)}};
		}
		value_map process(process_context& ctx) override
		{
			++stats_->process;
			return {{"out", make_value(fakes_detail::payload_of(ctx.inputs(), "in") + static_cast<int>(add_), "video-cpu")}};
		}
	};

	public:
	fake_add() : fake_type("com.example.fake.add", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

class fake_mix final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		public:
		using fake_instance::fake_instance;
		format_map output_formats(const format_map&, const knurbs::data& settings) override
		{
			return {{"out", fmt("video-cpu", settings)}};
		}
		value_map process(process_context& ctx) override
		{
			++stats_->process;
			int sum = 0;
			for (auto& [key, v] : ctx.inputs()) {
				sum += fakes_detail::payload_of(ctx.inputs(), key);
			}
			return {{"out", make_value(sum, "video-cpu")}};
		}
	};

	public:
	fake_mix() : fake_type("com.example.fake.mix", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		port_group g;
		g.name        = "in";
		g.count       = arity::variadic;
		g.min         = 0;
		g.auto_shrink = true;
		g.inputs      = {fakes_detail::port("in", "video-cpu")};
		port_group out = fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")});
		return {{g, out}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

class fake_scene final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		public:
		using fake_instance::fake_instance;
		format_map output_formats(const format_map&, const knurbs::data& settings) override
		{
			return {{"video", fmt("video-cpu", settings)}, {"audio", fmt("audio", settings)}};
		}
		value_map process(process_context& ctx) override
		{
			++stats_->process;
			int video = 0;
			int audio = 0;
			for (auto& [key, v] : ctx.inputs()) {
				(key.ends_with(".video") ? video : audio) += fakes_detail::payload_of(ctx.inputs(), key);
			}
			return {{"video", make_value(video, "video-cpu")}, {"audio", make_value(audio, "audio")}};
		}
	};

	public:
	fake_scene() : fake_type("com.example.fake.scene", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		port_group g;
		g.name        = "layer";
		g.count       = arity::variadic;
		g.min         = 0;
		g.auto_shrink = false;
		g.inputs      = {fakes_detail::port("video", "video-cpu"), fakes_detail::port("audio", "audio")};
		port_group out = fakes_detail::single({}, {fakes_detail::port("video", "video-cpu"), fakes_detail::port("audio", "audio")});
		return {{g, out}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

class fake_sink final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		std::shared_ptr<fake_record> record_;

		public:
		instance(std::shared_ptr<fake_stats> s, std::shared_ptr<fake_record> r) : fake_instance(std::move(s)), record_(std::move(r)) {}
		format_map output_formats(const format_map&, const knurbs::data&) override
		{
			return {};
		}
		value_map process(process_context& ctx) override
		{
			++stats_->process;
			std::lock_guard guard(record_->lock);
			record_->entries.emplace_back(ctx.time(), fakes_detail::payload_of(ctx.inputs(), "in"));
			return {};
		}
	};

	public:
	std::shared_ptr<fake_record> record = std::make_shared<fake_record>();

	fake_sink() : fake_type("com.example.fake.sink", fakes_detail::pipeline_id) {}
	node_flags flags() const noexcept override
	{
		return node_flags::clock_root;
	}
	std::optional<rate> clock_rate(const knurbs::data& settings) const override
	{
		return rate{fakes_detail::int_or(settings, "fps", 60), 1};
	}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {})}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats, record);
		inst->update(settings);
		return inst;
	}
};

class fake_switch final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		public:
		using fake_instance::fake_instance;
		format_map output_formats(const format_map&, const knurbs::data& settings) override
		{
			return {{"out", fmt("video-cpu", settings)}};
		}
		std::vector<std::string> active_inputs(const tick_info&) const override
		{
			return {pick_};
		}
		value_map process(process_context& ctx) override
		{
			++stats_->process;
			return {{"out", make_value(fakes_detail::payload_of(ctx.inputs(), pick_), "video-cpu")}};
		}
	};

	public:
	fake_switch() : fake_type("com.example.fake.switch", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single(
			{fakes_detail::port("a", "video-cpu"), fakes_detail::port("b", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

class fake_throw final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		public:
		using fake_instance::fake_instance;
		format_map output_formats(const format_map&, const knurbs::data& settings) override
		{
			return {{"out", fmt("video-cpu", settings)}};
		}
		value_map process(process_context& ctx) override
		{
			++stats_->process;
			if (throw_) {
				throw std::runtime_error("fake_throw");
			}
			return {{"out", make_value(fakes_detail::payload_of(ctx.inputs(), "in"), "video-cpu")}};
		}
	};

	public:
	fake_throw() : fake_type("com.example.fake.throw", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

// process() waits on `gate` (count it down from the test to release every call).
class fake_wait final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		std::shared_ptr<std::latch>       gate_;
		std::shared_ptr<std::atomic<int>> delay_ms_;

		public:
		instance(std::shared_ptr<fake_stats> s, std::shared_ptr<std::latch> g, std::shared_ptr<std::atomic<int>> d)
			: fake_instance(std::move(s)), gate_(std::move(g)), delay_ms_(std::move(d))
		{}
		format_map output_formats(const format_map&, const knurbs::data& settings) override
		{
			return {{"out", fmt("video-cpu", settings)}};
		}
		value_map process(process_context& ctx) override
		{
			++stats_->process;
			gate_->wait();
			// A run that takes at least this long, whatever the scheduling of other threads.
			if (int ms = delay_ms_->load(); ms > 0) {
				std::this_thread::sleep_for(std::chrono::milliseconds(ms));
			}
			return {{"out", make_value(fakes_detail::payload_of(ctx.inputs(), "in"), "video-cpu")}};
		}
	};

	public:
	std::shared_ptr<std::latch>       gate     = std::make_shared<std::latch>(1);
	std::shared_ptr<std::atomic<int>> delay_ms = std::make_shared<std::atomic<int>>(0);

	fake_wait() : fake_type("com.example.fake.wait", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats, gate, delay_ms);
		inst->update(settings);
		return inst;
	}
};

// video-cpu `in` (wants the format `wants`, default rgba) to video-cpu `out` (format `format`, default hdr).
class fake_convert final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		public:
		using fake_instance::fake_instance;
		void update(const knurbs::data& settings) override
		{
			fake_instance::update(settings);
			format_ = format_of(settings);
		}
		std::string wants_of(const knurbs::data& settings) const override
		{
			return fakes_detail::string_or(settings, "wants", "rgba");
		}
		std::string format_of(const knurbs::data& settings) const override
		{
			return fakes_detail::string_or(settings, "format", "hdr");
		}
		format_map output_formats(const format_map&, const knurbs::data& settings) override
		{
			return {{"out", fmt("video-cpu", settings)}};
		}
		value_map process(process_context& ctx) override
		{
			++stats_->process;
			return {{"out", make_value(fakes_detail::payload_of(ctx.inputs(), "in"), "video-cpu")}};
		}
	};

	public:
	fake_convert() : fake_type("com.example.fake.convert", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-cpu")})}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

// Converts between fake formats with fake_convert nodes; refuses to convert to or from the format `refuse`.
class fake_converter final : public knurbs::graph::converter {
	std::string refuse_;

	public:
	explicit fake_converter(std::string refuse = {}) : refuse_(std::move(refuse)) {}
	std::string node_type_id() const override
	{
		return "com.example.fake.convert";
	}
	ref<knurbs::data> settings(const knurbs::graph::format& from, const knurbs::graph::format& to) const override
	{
		auto* f = dynamic_cast<const fake_format*>(&from);
		auto* t = dynamic_cast<const fake_format*>(&to);
		if (!f || !t || f->name() == refuse_ || t->name() == refuse_) {
			return {};
		}
		auto d = knurbs::data::create();
		d->set_string("wants", f->name());
		d->set_string("format", t->name());
		return d;
	}
};

// An output `out` of type video-gpu that reports a video-cpu format.
class fake_wrong_type final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		public:
		using fake_instance::fake_instance;
		format_map output_formats(const format_map&, const knurbs::data& settings) override
		{
			return {{"out", fmt("video-cpu", settings)}};
		}
		value_map process(process_context&) override
		{
			++stats_->process;
			return {};
		}
	};

	public:
	fake_wrong_type() : fake_type("com.example.fake.wrong-type", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({}, {fakes_detail::port("out", "video-gpu")})}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

// --- numbers domain ---

// Registers the domain com.example.numbers on `c` (char, short, int, long, half, float, double: class numeric;
// float2: class vector).
inline ref<knurbs::graph::domain> register_numbers_domain(knurbs::core& c)
{
	auto d = knurbs::graph::domain::create(fakes_detail::numbers_domain_id);
	for (auto t : {"char", "short", "int", "long", "half", "float", "double"}) {
		d->add_type(t, {"numeric"});
	}
	d->add_type("float2", {"vector"});
	c.graph_domains().add(d);
	return d;
}

// Output `out` of the fixed type in the setting `type`.
class fake_const final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		std::string type_ = "int";

		public:
		using fake_instance::fake_instance;
		void update(const knurbs::data& settings) override
		{
			fake_instance::update(settings);
			type_ = fakes_detail::string_or(settings, "type", "int");
		}
		format_map output_formats(const format_map&, const knurbs::data& settings) override
		{
			return {{"out", fmt(fakes_detail::string_or(settings, "type", "int"), settings)}};
		}
		value_map process(process_context&) override
		{
			++stats_->process;
			return {{"out", make_value(static_cast<int>(add_), type_)}};
		}
	};

	public:
	fake_const() : fake_type("com.example.fake.const", fakes_detail::numbers_domain_id) {}
	port_set ports(const knurbs::data& settings) const override
	{
		return {{fakes_detail::single({}, {fakes_detail::port("out", fakes_detail::string_or(settings, "type", "int"))})}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

// The Add node: any number (at least 2) of numeric operands of one type t (variadic group `operands`), one result of
// type t (single group).
class fake_num_add final : public fakes_detail::fake_type {
	class instance final : public fakes_detail::fake_instance {
		public:
		using fake_instance::fake_instance;
		format_map output_formats(const format_map& inputs, const knurbs::data&) override
		{
			for (auto& [key, f] : inputs) {
				if (f) {
					return {{"result", f}};
				}
			}
			return {};
		}
		value_map process(process_context& ctx) override
		{
			++stats_->process;
			int sum = 0;
			for (auto& [key, v] : ctx.inputs()) {
				sum += fakes_detail::payload_of(ctx.inputs(), key);
			}
			return {{"result", knurbs::graph::value{knurbs::make<fake_payload>(sum), {}}}};
		}
	};

	public:
	fake_num_add() : fake_type("com.example.fake.num-add", fakes_detail::numbers_domain_id) {}
	port_set ports(const knurbs::data&) const override
	{
		port_group g;
		g.name        = "operands";
		g.count       = arity::variadic;
		g.min         = 2;
		g.auto_shrink = true;
		g.inputs      = {port_decl{"operands", type_expr{{}, "t", "numeric"}, true}};
		port_group out = fakes_detail::single({}, {port_decl{"result", type_expr{{}, "t", {}}, true}});
		return {{g, out}};
	}
	ref<node_instance> create(const knurbs::data& settings) const override
	{
		auto inst = knurbs::make<instance>(stats);
		inst->update(settings);
		return inst;
	}
};

// --- fakes for the graph model ---

// Ports only (create() is never called by the model tests); the instance outputs nothing.
namespace fakes_detail {
	class null_instance final : public fake_instance {
		public:
		using fake_instance::fake_instance;
		knurbs::graph::format_map output_formats(const knurbs::graph::format_map&, const knurbs::data&) override
		{
			return {};
		}
		knurbs::graph::value_map process(knurbs::graph::process_context&) override
		{
			++stats_->process;
			return {};
		}
	};

	class ports_only_type : public fake_type {
		public:
		using fake_type::fake_type;
		ref<knurbs::graph::node_instance> create(const knurbs::data& settings) const override
		{
			auto inst = knurbs::make<null_instance>(stats);
			inst->update(settings);
			return inst;
		}
	};
} // namespace fakes_detail

// numbers domain: one input `in` of type int.
class fake_int_sink final : public fakes_detail::ports_only_type {
	public:
	fake_int_sink() : ports_only_type("com.example.fake.int-sink", fakes_detail::numbers_domain_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({fakes_detail::port("in", "int")}, {})}};
	}
};

// Exactly two `scene` slots (video-cpu `video`, audio `audio`), output `out`.
class fake_transition final : public fakes_detail::ports_only_type {
	public:
	fake_transition() : ports_only_type("com.example.fake.transition", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		port_group g;
		g.name   = "scene";
		g.count  = arity::variadic;
		g.min    = 2;
		g.max    = 2;
		g.inputs = {fakes_detail::port("video", "video-cpu"), fakes_detail::port("audio", "audio")};
		return {{g, fakes_detail::single({}, {fakes_detail::port("out", "video-cpu")})}};
	}
};

// video-cpu `in` to video-gpu `out`: the bridge the tests register for that pair.
class fake_upload final : public fakes_detail::ports_only_type {
	public:
	fake_upload() : ports_only_type("com.example.fake.upload", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({fakes_detail::port("in", "video-cpu")}, {fakes_detail::port("out", "video-gpu")})}};
	}
};

// One input `in` of type video-gpu.
class fake_gpu_sink final : public fakes_detail::ports_only_type {
	public:
	fake_gpu_sink() : ports_only_type("com.example.fake.gpu-sink", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data&) const override
	{
		return {{fakes_detail::single({fakes_detail::port("in", "video-gpu")}, {})}};
	}
};

// The settings int `outputs` (default 2) gives the video-cpu outputs out-1 .. out-<outputs>.
class fake_outputs final : public fakes_detail::ports_only_type {
	public:
	fake_outputs() : ports_only_type("com.example.fake.outputs", fakes_detail::pipeline_id) {}
	port_set ports(const knurbs::data& settings) const override
	{
		std::vector<port_decl> outs;
		for (std::int64_t i = 1; i <= fakes_detail::int_or(settings, "outputs", 2); ++i) {
			outs.push_back(fakes_detail::port("out-" + std::to_string(i), "video-cpu"));
		}
		return {{fakes_detail::single({}, std::move(outs))}};
	}
};

// Registers the numbers domain and every fake node type with `c`.
inline void register_fakes(knurbs::core& c)
{
	register_numbers_domain(c);
	auto& r = c.registry();
	r.add(knurbs::make<fake_source>());
	r.add(knurbs::make<fake_add>());
	r.add(knurbs::make<fake_mix>());
	r.add(knurbs::make<fake_scene>());
	r.add(knurbs::make<fake_sink>());
	r.add(knurbs::make<fake_switch>());
	r.add(knurbs::make<fake_throw>());
	r.add(knurbs::make<fake_wait>());
	r.add(knurbs::make<fake_const>());
	r.add(knurbs::make<fake_num_add>());
	r.add(knurbs::make<fake_int_sink>());
	r.add(knurbs::make<fake_transition>());
	r.add(knurbs::make<fake_upload>());
	r.add(knurbs::make<fake_gpu_sink>());
	r.add(knurbs::make<fake_outputs>());
	r.add(knurbs::make<fake_convert>());
	r.add(knurbs::make<fake_wrong_type>());
}
