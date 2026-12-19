#include "subgraph.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "graph-impl.hpp"
#include "graph-parse.hpp"
#include "knurbs/error.hpp"
#include "knurbs/uuid.hpp"
#include "templates-impl.hpp"

namespace knurbs::graph::detail {

	namespace {

		std::vector<repeat_port> read_ports(const data& settings, std::string_view key)
		{
			std::vector<repeat_port> result;
			for (auto& e : read_array(settings, key, "repeat")) {
				std::string what = "repeat " + std::string(key);
				result.push_back({read_string(*e, "name", what), read_id(*e, "pin", what), read_string(*e, "type", what)});
			}
			return result;
		}

		// The size of what a copy of `n` holds in settings, as JSON (see compile_options::max_expanded_bytes).
		std::size_t settings_bytes(const node_record& n)
		{
			std::size_t bytes = n.settings ? n.settings->to_json().size() : 0;
			for (auto& s : n.slots) {
				bytes += s.settings ? s.settings->to_json().size() : 0;
			}
			return bytes;
		}

		// Throws error::invalid_argument when `added` more bytes would take `used` past the limit of `options`.
		void check_bytes(const compile_options& options, std::size_t used, std::size_t added)
		{
			if (added > options.max_expanded_bytes || used > options.max_expanded_bytes - added) {
				throw error::invalid_argument("expands to " + std::to_string(used + added) + " bytes of settings, more than "
					+ std::to_string(options.max_expanded_bytes));
			}
		}

		bool has_pin(const std::map<pin_id, bool>& pins, pin_id pin, bool output)
		{
			auto it = pins.find(pin);
			return it != pins.end() && it->second == output;
		}

		class expander {
			const registry&        types_;
			const compile_options& options_;
			const node_record&     repeat_;

			[[noreturn]] void fail(const std::string& why) const
			{
				throw error::invalid_argument("repeat: " + why);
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
					if (!p.slot.is_nil()) {
						p.slot = iteration_id(i, p.slot);
					}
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
				r.bound_types.emplace("t", c.type);
				for (std::uint64_t i = 0; i < count; ++i) {
					r.slots.push_back({uuid::derive(repeat_.id, base + "/slot/" + std::to_string(i)), "items", data::create()});
					r.pins.push_back({uuid::derive(repeat_.id, base + "/" + std::to_string(i)), "items." + std::to_string(i), false, "items",
									  r.slots.back().id});
				}
				r.pins.push_back({uuid::derive(repeat_.id, base + "/out"), "out", true, "out", {}});
				return r;
			}

			public:
			expander(const registry& types, const compile_options& options, const node_record& repeat)
				: types_(types), options_(options), repeat_(repeat)
			{}

			// `total` is the number of nodes the graph has now, this one included; `bytes` what expanding took so far.
			expansion expand(std::size_t total, std::size_t bytes) const
			{
				std::uint64_t count = 0;
				{
					auto n = read_int(*repeat_.settings, "count", "repeat");
					if (n < 1 || static_cast<std::uint64_t>(n) > options_.max_repeat_count) {
						fail("count " + std::to_string(n) + " is not within 1 to " + std::to_string(options_.max_repeat_count));
					}
					count = static_cast<std::uint64_t>(n);
				}

				repeat_spec spec;
				subgraph    sub;
				spec = parse_repeat_ports(*repeat_.settings);
				sub  = parse_subgraph(*read_object(*repeat_.settings, "graph", "repeat"));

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
				std::size_t per_copy = 0;
				for (auto& n : sub.nodes) {
					per_copy += settings_bytes(n);
				}
				// count <= max_repeat_count (32 bits) and per_copy is the size of data in memory: no overflow.
				try {
					check_bytes(options_, bytes, static_cast<std::size_t>(count) * per_copy);
				} catch (const error::invalid_argument& e) {
					fail(e.what());
				}

				expansion result;
				result.bytes = static_cast<std::size_t>(count) * per_copy;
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

		// Expands a template node into the inside of its template: the nodes of the template's graph with IDs derived from
		// the template node's.
		class template_expander {
			const compile_options&   options_;
			const node_record&       node_;
			const resolved_template& resolved_;
			std::string_view         domain_;

			[[noreturn]] void fail(const std::string& why) const
			{
				throw error::invalid_argument("template " + resolved_.header.id + ": " + why);
			}

			uuid derived(const uuid& inner) const
			{
				return uuid::derive(node_.id, inner.to_string());
			}

			const pin_record* pin_of_node(std::string_view key, bool output) const
			{
				for (auto& p : node_.pins) {
					if (p.output == output && p.key == key) {
						return &p;
					}
				}
				return nullptr;
			}

			node_record copy_node(const node_record& n) const
			{
				node_record r = n;
				r.id          = derived(n.id);
				r.settings    = n.settings->clone();
				for (auto& s : r.slots) {
					s.id       = derived(s.id);
					s.settings = s.settings->clone();
				}
				for (auto& p : r.pins) {
					p.id = derived(p.id);
					if (!p.slot.is_nil()) {
						p.slot = derived(p.slot);
					}
				}
				return r;
			}

			public:
			template_expander(const compile_options& options, const node_record& node, const resolved_template& resolved, std::string_view domain)
				: options_(options), node_(node), resolved_(resolved), domain_(domain)
			{}

			// `total` is the number of nodes the graph has now, this one included; `bytes` what expanding took so far.
			expansion expand(std::size_t total, std::size_t bytes) const
			{
				ref<snapshot> inside;
				try {
					inside = open_template(*options_.templates, *resolved_.file)->snapshot();
				} catch (const error::exception& e) {
					fail(e.what());
				}
				if (inside->domain() != domain_) {
					fail("is for the domain " + std::string(inside->domain()) + ", not " + std::string(domain_));
				}
				if (total - 1 + inside->nodes().size() > options_.max_steps) {
					fail("expands to " + std::to_string(total - 1 + inside->nodes().size()) + " nodes, more than "
						 + std::to_string(options_.max_steps));
				}

				for (auto& n : inside->nodes()) {
					bytes += settings_bytes(n);
				}
				try {
					check_bytes(options_, 0, bytes);
				} catch (const error::invalid_argument& e) {
					fail(e.what());
				}

				expansion result;
				for (auto& n : inside->nodes()) {
					result.nodes.push_back(copy_node(n));
					result.bytes += settings_bytes(result.nodes.back());
				}
				for (auto& w : inside->wires()) {
					result.wires.push_back({derived(w.from), derived(w.to)});
				}
				for (auto& p : resolved_.header.parameters) {
					if (!node_.settings->has(p.name)) {
						continue;
					}
					auto target = std::ranges::find(result.nodes, derived(p.node), &node_record::id);
					if (target == result.nodes.end()) {
						fail("parameter " + p.name + " is for the node " + p.node.to_string() + ", which the template does not have");
					}
					// The value must be of the type of the setting it overrides, when the node has that setting.
					auto given = value_kind_of(*node_.settings, p.name);
					if (target->settings->has(p.key)) {
						auto own = value_kind_of(*target->settings, p.key);
						if (own != given) {
							fail("parameter " + p.name + " is " + describe_kind(given) + ", but the setting " + p.key + " it overrides is "
								 + describe_kind(own));
						}
					}
					copy_value(*node_.settings, p.name, *target->settings, p.key);
				}
				for (auto& p : resolved_.header.inputs) {
					if (auto* outer = pin_of_node(p.name, false)) {
						result.inputs[outer->id].push_back(derived(p.target));
					}
				}
				for (auto& p : resolved_.header.outputs) {
					if (auto* outer = pin_of_node(p.name, true)) {
						result.outputs[outer->id] = derived(p.target);
					}
				}
				return result;
			}
		};

	} // namespace

	subgraph parse_subgraph(const data& graph)
	{
		parsed_graph parsed = parse_graph(graph, graph_shape::inner);
		return {std::move(parsed.nodes), std::move(parsed.wires)};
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
		for (auto& p : spec.collect) {
			if (list_element(p.type)) {
				bad("repeat", "collect " + p.name + " is of a list type: there are no lists of lists");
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

	void inline_expansion(graph_parts& g, std::size_t index, expansion e)
	{
		const node_record& replaced = g.nodes[index];

		std::set<pin_id> own;
		for (auto& p : replaced.pins) {
			own.insert(p.id);
		}
		// Wires and publications of the replaced node's pins move to the pins that replace them.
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
		for (auto& w : g.wires) {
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
		g.wires = std::move(rewired);

		std::vector<published_record> kept;
		for (auto& p : g.published) {
			if (auto from = source(p.output)) {
				kept.push_back({p.name, *from});
			}
		}
		g.published = std::move(kept);

		auto at = g.nodes.erase(g.nodes.begin() + static_cast<std::ptrdiff_t>(index));
		g.nodes.insert(at, std::make_move_iterator(e.nodes.begin()), std::make_move_iterator(e.nodes.end()));
	}

	ref<snapshot> make_snapshot(const snapshot& like, graph_parts parts)
	{
		auto result        = make<snapshot_impl>();
		result->domain_    = std::string(like.domain());
		result->revision_  = like.revision();
		result->wires_     = std::move(parts.wires);
		result->published_ = std::move(parts.published);
		for (auto& n : parts.nodes) {
			for (auto& p : n.pins) {
				result->endpoints_.emplace(p.id, endpoint{n.id, p.key});
				result->pins_.emplace(std::pair{n.id, p.key}, p.id);
			}
		}
		result->nodes_ = std::move(parts.nodes);
		return result;
	}

	ref<snapshot> expand_subgraphs(const snapshot& snap, const registry& types, const compile_options& options, std::map<node_id, std::string>& failed,
		expansion_origins& origins)
	{
		auto is_repeat   = [](const node_record& n) { return !n.missing && n.type_id == repeat_type_id; };
		auto is_template = [](const node_record& n) { return !n.missing && n.type_id == template_node_type_id; };
		if (!std::ranges::any_of(snap.nodes(), [&](const node_record& n) { return is_repeat(n) || is_template(n); })) {
			return {};
		}

		graph_parts g{snap.nodes(), snap.wires(), snap.published()};

		// Repeat groups and templates nest, so go on until none is left that can be expanded. The templates a node is
		// inside of (outermost first) tell a template that contains itself.
		std::map<node_id, std::vector<std::string>> inside;
		std::set<node_id>                           unresolved; // templates that are not in the library
		bool                                        changed = false;
		std::size_t                                 bytes   = 0; // see compile_options::max_expanded_bytes
		std::set<pin_id>                            own_pins;    // the pins of `snap`
		std::map<pin_id, pin_id>                    replaced_by; // a pin that replaces an output pin of `snap` -> that pin
		for (auto& n : snap.nodes()) {
			for (auto& p : n.pins) {
				own_pins.insert(p.id);
			}
		}
		for (;;) {
			auto it = std::ranges::find_if(g.nodes, [&](const node_record& n) {
				return !failed.contains(n.id) && (is_repeat(n) || (is_template(n) && !unresolved.contains(n.id)));
			});
			if (it == g.nodes.end()) {
				break;
			}
			auto        index  = static_cast<std::size_t>(it - g.nodes.begin());
			node_record node   = *it;
			auto        parent = inside.find(node.id);
			auto        chain  = parent != inside.end() ? parent->second : std::vector<std::string>();

			// A node that cannot be expanded stays as it is, with the reason: the compiler disables it.
			expansion e;
			try {
				if (is_repeat(node)) {
					e = expander(types, options, node).expand(g.nodes.size(), bytes);
				} else {
					resolved_template resolved = resolve_template(options.templates.get(), *node.settings);
					if (!resolved.file) {
						unresolved.insert(node.id);
						continue;
					}
					const std::string& id = resolved.header.id;
					if (std::ranges::find(chain, id) != chain.end()) {
						std::string path;
						for (auto& c : chain) {
							path += c + " -> ";
						}
						failed.emplace(node.id, "template " + id + ": contains itself: " + path + id);
						continue;
					}
					chain.push_back(id);
					e = template_expander(options, node, resolved, snap.domain()).expand(g.nodes.size(), bytes);
				}
			} catch (const std::exception& ex) {
				std::string what = ex.what();
				std::string kind = is_repeat(node) ? "repeat" : "template";
				failed.emplace(node.id, what.starts_with(kind) ? what : kind + ": " + what);
				continue;
			}
			for (auto& n : e.nodes) {
				inside[n.id] = chain;
			}
			// Where it came from: the node of `snap` (this one, or the one it was expanded from), and the pins of `snap`
			// that its pins replace.
			auto    from_node = origins.nodes.find(node.id);
			node_id from      = from_node != origins.nodes.end() ? from_node->second : node.id;
			if (from_node != origins.nodes.end()) {
				origins.nodes.erase(from_node);
			}
			for (auto& n : e.nodes) {
				origins.nodes.insert_or_assign(n.id, from);
			}
			for (auto& [pin, by] : e.outputs) {
				pin_id original = pin;
				if (auto r = replaced_by.find(pin); r != replaced_by.end()) {
					original = r->second;
					replaced_by.erase(r);
				} else if (!own_pins.contains(pin)) {
					continue;
				}
				origins.outputs.insert_or_assign(original, by);
				replaced_by.insert_or_assign(by, original);
			}
			for (auto& [pin, by] : e.inputs) {
				pin_id original = pin;
				if (auto r = origins.inputs.find(pin); r != origins.inputs.end()) {
					original = r->second;
					origins.inputs.erase(r);
				} else if (!own_pins.contains(pin)) {
					continue;
				}
				for (auto& b : by) {
					origins.inputs.insert_or_assign(b, original);
				}
			}
			bytes += e.bytes;
			inline_expansion(g, index, std::move(e));
			changed = true;
		}
		if (!changed) {
			return {};
		}
		return make_snapshot(snap, std::move(g));
	}

} // namespace knurbs::graph::detail
