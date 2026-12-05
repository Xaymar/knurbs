#include "subgraph.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "graph-impl.hpp"
#include "knurbs/error.hpp"
#include "knurbs/uuid.hpp"

namespace knurbs::graph::detail {

	namespace {

		[[noreturn]] void bad(const std::string& what, const std::string& why)
		{
			throw error::invalid_argument(what + ": " + why);
		}

		// The getters throw whatever data throws for a missing or wrongly typed key; this makes it error::invalid_argument
		// with the place in the message.
		template<typename T, typename Get>
		T read(const data& d, std::string_view key, const std::string& what, Get get)
		{
			if (!d.has(key)) {
				bad(what, "missing " + std::string(key));
			}
			try {
				return get(d, key);
			} catch (const error::exception&) {
				bad(what, "wrong type of " + std::string(key));
			}
		}

		std::string read_string(const data& d, std::string_view key, const std::string& what)
		{
			return read<std::string>(d, key, what, [](const data& x, std::string_view k) { return x.get_string(k); });
		}

		std::int64_t read_int(const data& d, std::string_view key, const std::string& what)
		{
			return read<std::int64_t>(d, key, what, [](const data& x, std::string_view k) { return x.get_int(k); });
		}

		ref<data> read_object(const data& d, std::string_view key, const std::string& what)
		{
			return read<ref<data>>(d, key, what, [](const data& x, std::string_view k) { return x.get_object(k); });
		}

		// An absent array is an empty one.
		std::vector<ref<data>> read_array(const data& d, std::string_view key, const std::string& what)
		{
			std::vector<ref<data>> result;
			if (!d.has(key)) {
				return result;
			}
			auto array = read<ref<data_array>>(d, key, what, [](const data& x, std::string_view k) { return x.get_array(k); });
			for (std::size_t i = 0; i < array->size(); ++i) {
				result.push_back(array->at(i));
			}
			return result;
		}

		uuid read_id(const data& d, std::string_view key, const std::string& what)
		{
			auto id = uuid::parse(read_string(d, key, what));
			if (!id || id->is_nil()) {
				bad(what, std::string(key) + " is not a valid UUID");
			}
			return *id;
		}

		std::vector<repeat_port> read_ports(const data& settings, std::string_view key)
		{
			std::vector<repeat_port> result;
			for (auto& e : read_array(settings, key, "repeat")) {
				std::string what = "repeat " + std::string(key);
				result.push_back({read_string(*e, "name", what), read_id(*e, "pin", what), read_string(*e, "type", what)});
			}
			return result;
		}

		bool has_pin(const std::map<pin_id, bool>& pins, pin_id pin, bool output)
		{
			auto it = pins.find(pin);
			return it != pins.end() && it->second == output;
		}

		// Everything that expanding one repeat node changes.
		struct expansion {
			std::vector<node_record>             nodes;
			std::vector<wire_record>             wires;
			std::map<pin_id, pin_id>             outputs; // an output pin of the repeat node -> the pin that replaces it
			std::map<pin_id, std::vector<pin_id>> inputs; // an input pin of the repeat node -> the pins that replace it
		};

		class expander {
			const registry&        types_;
			const compile_options& options_;
			const node_record&     repeat_;
			std::string            name_;

			[[noreturn]] void fail(const std::string& why) const
			{
				throw error::invalid_argument("repeat " + name_ + ": " + why);
			}

			uuid iteration_id(std::uint64_t i, const uuid& inner) const
			{
				return uuid::derive(repeat_.id, std::to_string(i) + "/" + inner.to_string());
			}

			const pin_record* pin_of_repeat(std::string_view key, bool output) const
			{
				for (auto& p : repeat_.pins) {
					if (p.output == output && p.key == key) {
						return &p;
					}
				}
				return nullptr;
			}

			node_record copy_node(const node_record& n, std::uint64_t i, std::uint64_t count) const
			{
				node_record r = n;
				r.id          = iteration_id(i, n.id);
				r.settings    = n.settings->clone();
				r.settings->set_int("repeat-iteration", static_cast<std::int64_t>(i));
				r.settings->set_int("repeat-count", static_cast<std::int64_t>(count));
				r.missing = !types_.find(n.type_id);
				for (auto& s : r.slots) {
					s.id       = iteration_id(i, s.id);
					s.settings = s.settings->clone();
				}
				for (auto& p : r.pins) {
					p.id = iteration_id(i, p.id);
				}
				return r;
			}

			// The node that gathers one collected output of every iteration into a list.
			node_record collect_node(const repeat_port& c, std::uint64_t count) const
			{
				std::string base = "collect/" + c.pin.to_string();
				node_record r;
				r.id           = uuid::derive(repeat_.id, base);
				r.type_id      = collect_type_id;
				r.type_version = 0;
				if (auto t = types_.find(collect_type_id)) {
					r.type_version = t->version();
				}
				r.settings = data::create();
				r.settings->set_int("count", static_cast<std::int64_t>(count));
				r.settings->set_string("type", c.type);
				for (std::uint64_t i = 0; i < count; ++i) {
					r.slots.push_back({uuid::derive(repeat_.id, base + "/slot/" + std::to_string(i)), "items", data::create()});
					r.pins.push_back({uuid::derive(repeat_.id, base + "/" + std::to_string(i)), "items." + std::to_string(i), false});
				}
				r.pins.push_back({uuid::derive(repeat_.id, base + "/out"), "out", true});
				return r;
			}

			public:
			expander(const registry& types, const compile_options& options, const node_record& repeat)
				: types_(types), options_(options), repeat_(repeat), name_(repeat.id.to_string())
			{}

			// `total` is the number of nodes the graph has now, this one included.
			expansion expand(std::size_t total) const
			{
				std::uint64_t count = 0;
				{
					auto n = read_int(*repeat_.settings, "count", "repeat " + name_);
					if (n < 1 || static_cast<std::uint64_t>(n) > options_.max_repeat_count) {
						fail("count " + std::to_string(n) + " is not within 1 to " + std::to_string(options_.max_repeat_count));
					}
					count = static_cast<std::uint64_t>(n);
				}

				repeat_spec spec;
				subgraph    sub;
				try {
					spec = parse_repeat_ports(*repeat_.settings);
					sub  = parse_subgraph(*read_object(*repeat_.settings, "graph", "repeat"));
				} catch (const error::invalid_argument& e) {
					fail(e.what());
				}

				std::map<pin_id, bool> pins; // pin -> is an output
				for (auto& n : sub.nodes) {
					for (auto& p : n.pins) {
						pins.emplace(p.id, p.output);
					}
				}
				auto check = [&](pin_id pin, bool output, const std::string& name) {
					if (!has_pin(pins, pin, output)) {
						fail(name + " refers to " + pin.to_string() + ", which is not an " + (output ? "output" : "input")
							 + " pin of the graph");
					}
				};
				for (auto& p : spec.inputs) {
					check(p.pin, false, p.name);
				}
				for (auto& p : spec.outputs) {
					check(p.pin, true, p.name);
				}
				for (auto& p : spec.collect) {
					check(p.pin, true, p.name);
				}
				for (auto& c : spec.carried) {
					check(c.input_pin, false, c.name);
					check(c.output_pin, true, c.name);
				}

				std::uint64_t added = count * sub.nodes.size() + spec.collect.size();
				if (total - 1 + added > options_.max_steps) {
					fail("expands to " + std::to_string(total - 1 + added) + " nodes, more than " + std::to_string(options_.max_steps));
				}

				expansion result;
				for (std::uint64_t i = 0; i < count; ++i) {
					for (auto& n : sub.nodes) {
						result.nodes.push_back(copy_node(n, i, count));
					}
					for (auto& w : sub.wires) {
						result.wires.push_back({iteration_id(i, w.from), iteration_id(i, w.to)});
					}
					for (auto& c : spec.carried) {
						if (i + 1 < count) {
							result.wires.push_back({iteration_id(i, c.output_pin), iteration_id(i + 1, c.input_pin)});
						}
					}
				}
				auto outer = [&](const std::string& name, bool output) -> pin_id {
					const pin_record* p = pin_of_repeat(name, output);
					return p ? p->id : pin_id();
				};
				for (auto& p : spec.inputs) {
					if (auto from = outer(p.name, false); !from.is_nil()) {
						for (std::uint64_t i = 0; i < count; ++i) {
							result.inputs[from].push_back(iteration_id(i, p.pin));
						}
					}
				}
				for (auto& p : spec.outputs) {
					if (auto from = outer(p.name, true); !from.is_nil()) {
						result.outputs[from] = iteration_id(count - 1, p.pin);
					}
				}
				for (auto& c : spec.carried) {
					if (auto from = outer(c.name, false); !from.is_nil()) {
						result.inputs[from].push_back(iteration_id(0, c.input_pin));
					}
					if (auto from = outer(c.name, true); !from.is_nil()) {
						result.outputs[from] = iteration_id(count - 1, c.output_pin);
					}
				}
				for (auto& c : spec.collect) {
					node_record node = collect_node(c, count);
					for (std::uint64_t i = 0; i < count; ++i) {
						result.wires.push_back({iteration_id(i, c.pin), node.pins[i].id});
					}
					if (auto from = outer(c.name, true); !from.is_nil()) {
						result.outputs[from] = node.pins.back().id;
					}
					result.nodes.push_back(std::move(node));
				}
				return result;
			}
		};

	} // namespace

	subgraph parse_subgraph(const data& graph)
	{
		subgraph          result;
		std::set<uuid>    seen;
		auto              claim = [&](const uuid& id, const std::string& what) {
            if (!seen.insert(id).second) {
                bad(what, "ID " + id.to_string() + " is used twice");
            }
		};
		std::map<pin_id, bool> pins;

		for (auto& n : read_array(graph, "nodes", "graph")) {
			node_record r;
			r.id = read_id(*n, "id", "graph node");
			claim(r.id, "graph node");
			std::string what = "graph node " + r.id.to_string();
			r.type_id        = read_string(*n, "type", what);
			r.type_version   = n->has("version") ? static_cast<std::uint32_t>(read_int(*n, "version", what)) : 0;
			r.settings       = n->has("settings") ? read_object(*n, "settings", what)->clone() : data::create();
			r.missing        = false;
			if (n->has("bound")) {
				auto bound = read_object(*n, "bound", what);
				for (auto& k : bound->keys()) {
					r.bound_types.emplace(k, read_string(*bound, k, what));
				}
			}
			for (auto& s : read_array(*n, "slots", what)) {
				slot_id id = read_id(*s, "id", what + " slot");
				claim(id, what + " slot");
				r.slots.push_back({id, read_string(*s, "group", what + " slot"),
								   s->has("settings") ? read_object(*s, "settings", what + " slot")->clone() : data::create()});
			}
			for (auto& p : read_array(*n, "pins", what)) {
				pin_id id = read_id(*p, "id", what + " pin");
				claim(id, what + " pin");
				bool output = read<bool>(*p, "output", what + " pin", [](const data& x, std::string_view k) { return x.get_bool(k); });
				r.pins.push_back({id, read_string(*p, "key", what + " pin"), output});
				pins.emplace(id, output);
			}
			result.nodes.push_back(std::move(r));
		}

		for (auto& w : read_array(graph, "wires", "graph")) {
			wire_record r{read_id(*w, "from", "graph wire"), read_id(*w, "to", "graph wire")};
			if (!has_pin(pins, r.from, true) || !has_pin(pins, r.to, false)) {
				bad("graph wire", r.from.to_string() + " to " + r.to.to_string() + " does not connect an output pin to an input pin");
			}
			result.wires.push_back(r);
		}
		return result;
	}

	repeat_spec parse_repeat_ports(const data& settings)
	{
		repeat_spec spec;
		spec.inputs  = read_ports(settings, "inputs");
		spec.outputs = read_ports(settings, "outputs");
		spec.collect = read_ports(settings, "collect");
		for (auto& e : read_array(settings, "carried", "repeat")) {
			std::string what = "repeat carried";
			spec.carried.push_back({read_string(*e, "name", what), read_id(*e, "input-pin", what), read_id(*e, "output-pin", what),
									read_string(*e, "type", what)});
		}

		std::set<std::string> in_names;
		std::set<std::string> out_names;
		for (auto& p : spec.inputs) {
			if (!in_names.insert(p.name).second) {
				bad("repeat", "input " + p.name + " is declared twice");
			}
		}
		for (auto& c : spec.carried) {
			if (!in_names.insert(c.name).second || !out_names.insert(c.name).second) {
				bad("repeat", "carried " + c.name + " clashes with another port");
			}
		}
		for (auto* list : {&spec.outputs, &spec.collect}) {
			for (auto& p : *list) {
				if (!out_names.insert(p.name).second) {
					bad("repeat", "output " + p.name + " is declared twice");
				}
			}
		}
		return spec;
	}

	ref<snapshot> expand_subgraphs(const snapshot& snap, const registry& types, const compile_options& options)
	{
		auto is_repeat = [](const node_record& n) { return !n.missing && n.type_id == repeat_type_id; };
		if (!std::ranges::any_of(snap.nodes(), is_repeat)) {
			return {};
		}

		std::vector<node_record>      nodes     = snap.nodes();
		std::vector<wire_record>      wires     = snap.wires();
		std::vector<published_record> published = snap.published();

		for (;;) {
			auto it = std::ranges::find_if(nodes, is_repeat);
			if (it == nodes.end()) {
				break;
			}
			node_record repeat = *it;
			expansion   e      = expander(types, options, repeat).expand(nodes.size());

			std::set<pin_id> own;
			for (auto& p : repeat.pins) {
				own.insert(p.id);
			}
			// Wires and publications of the repeat node's pins move to the pins that replace them.
			auto source = [&](pin_id pin) -> std::optional<pin_id> {
				if (auto r = e.outputs.find(pin); r != e.outputs.end()) {
					return r->second;
				}
				if (own.contains(pin)) {
					return std::nullopt;
				}
				return pin;
			};
			std::vector<wire_record> rewired = std::move(e.wires);
			for (auto& w : wires) {
				auto from = source(w.from);
				if (!from) {
					continue;
				}
				if (auto r = e.inputs.find(w.to); r != e.inputs.end()) {
					for (pin_id to : r->second) {
						rewired.push_back({*from, to});
					}
				} else if (!own.contains(w.to)) {
					rewired.push_back({*from, w.to});
				}
			}
			wires = std::move(rewired);

			std::vector<published_record> kept;
			for (auto& p : published) {
				if (auto from = source(p.output)) {
					kept.push_back({p.name, *from});
				}
			}
			published = std::move(kept);

			auto at = nodes.erase(nodes.begin() + (it - nodes.begin()));
			nodes.insert(at, std::make_move_iterator(e.nodes.begin()), std::make_move_iterator(e.nodes.end()));
		}

		auto result       = make<snapshot_impl>();
		result->domain_   = std::string(snap.domain());
		result->revision_ = snap.revision();
		result->wires_    = std::move(wires);
		result->published_ = std::move(published);
		for (auto& n : nodes) {
			for (auto& p : n.pins) {
				result->endpoints_.emplace(p.id, endpoint{n.id, p.key});
				result->pins_.emplace(std::pair{n.id, p.key}, p.id);
			}
		}
		result->nodes_ = std::move(nodes);
		return result;
	}

} // namespace knurbs::graph::detail
