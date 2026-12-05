#include "graph-impl.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "knurbs/error.hpp"
#include "knurbs/naming.hpp"
#include "knurbs/registry.hpp"
#include "plan-impl.hpp"
#include "typing.hpp"

namespace knurbs::graph {

	namespace detail {

		namespace {

			ref<data> copy_or_empty(const ref<data>& d)
			{
				return d ? d->clone() : data::create();
			}

			const port_decl* find_decl(const port_group& g, std::string_view port, bool output)
			{
				for (const port_decl& p : output ? g.outputs : g.inputs) {
					if (p.name == port) {
						return &p;
					}
				}
				return nullptr;
			}

		} // namespace

		bool graph_state::has_wire(pin_id pin) const noexcept
		{
			return std::ranges::any_of(wires, [&](const wire_record& w) { return w.from == pin || w.to == pin; });
		}

		graph_impl::graph_impl(weak<core> c, ref<knurbs::graph::domain> d)
			: core_(std::move(c)), domain_(std::move(d)), domain_id_(domain_->id())
		{}

		void graph_impl::bump() noexcept
		{
			revision_.fetch_add(1, std::memory_order_acq_rel);
		}

		ref<core> graph_impl::lock_core() const
		{
			auto c = core_.lock();
			if (!c) {
				throw error::core_gone("graph: the core is gone");
			}
			return c;
		}

		// --- nodes and pins ---

		node_state& graph_impl::node(node_id id)
		{
			auto it = state_.nodes.find(id);
			if (it == state_.nodes.end()) {
				throw error::not_found("graph: unknown node " + id.to_string());
			}
			return it->second;
		}

		const node_state& graph_impl::node(node_id id) const
		{
			return const_cast<graph_impl*>(this)->node(id);
		}

		const port_group* graph_impl::decl_group(const node_state& n, std::string_view name)
		{
			for (const port_group& g : n.ports.groups) {
				if (g.name == name) {
					return &g;
				}
			}
			return nullptr;
		}

		group_state& graph_impl::variadic(node_state& n, std::string_view name)
		{
			for (group_state& g : n.groups) {
				if (g.name == name) {
					return g;
				}
			}
			throw error::invalid_argument("graph: no variadic group " + std::string(name) + " on " + n.type_id);
		}

		const group_state& graph_impl::variadic(const node_state& n, std::string_view name) const
		{
			return const_cast<graph_impl*>(this)->variadic(const_cast<node_state&>(n), name);
		}

		std::uint32_t graph_impl::position_of(const node_state& n, const pin_state& p) const
		{
			const group_state& g = variadic(n, p.group);
			for (std::size_t i = 0; i < g.slots.size(); ++i) {
				if (g.slots[i].id == p.slot) {
					return static_cast<std::uint32_t>(i);
				}
			}
			throw error::not_found("graph: slot of pin " + p.id.to_string() + " is gone");
		}

		std::string graph_impl::key_of(const node_state& n, const pin_state& p) const
		{
			if (!p.in_slot) {
				return p.port;
			}
			return port_key(p.group, position_of(n, p), p.port);
		}

		void graph_impl::add_pin(node_state& n, pin_state p)
		{
			pin_id id = p.id;
			n.pins.emplace(id, std::move(p));
			state_.pin_owner[id] = n.id;
		}

		void graph_impl::erase_pins(node_state& n, const std::vector<pin_id>& pins)
		{
			for (pin_id id : pins) {
				n.pins.erase(id);
				state_.pin_owner.erase(id);
			}
		}

		slot_state graph_impl::make_slot(node_state& n, const port_group& g)
		{
			slot_state s{uuid::generate(), data::create(), {}};
			for (bool output : {false, true}) {
				for (const port_decl& d : output ? g.outputs : g.inputs) {
					pin_state p{uuid::generate(), g.name, d.name, output, true, s.id, d.type};
					s.pins.push_back(p.id);
					add_pin(n, std::move(p));
				}
			}
			return s;
		}

		// Builds a node without touching the graph state, so that the node type's ports() runs outside the lock.
		node_state graph_impl::make_node(std::string_view type_id, ref<data> settings) const
		{
			node_state n;
			n.id       = uuid::generate();
			n.type_id  = std::string(type_id);
			n.settings = copy_or_empty(settings);

			auto t = lock_core()->registry().find(type_id);
			if (!t) {
				if (!naming::is_valid_type_id(type_id)) {
					throw error::invalid_argument("graph: invalid type ID: " + std::string(type_id));
				}
				n.missing = true;
				return n;
			}
			auto* nt = dynamic_cast<node_type*>(t.get());
			if (!nt) {
				throw error::invalid_argument("graph: not a node type: " + std::string(type_id));
			}
			if (!nt->domain().empty() && nt->domain() != domain_id_) {
				throw error::invalid_argument(
					"graph: node type " + std::string(type_id) + " is of domain " + std::string(nt->domain()) + ", not " + domain_id_);
			}
			n.type         = ref<node_type>::retain(nt);
			n.type_version = nt->version();
			n.ports        = nt->ports(*n.settings);
			return n;
		}

		// Adds the node and its pins (and `min` slots of every variadic group) to the graph.
		void graph_impl::insert_node(node_state n)
		{
			node_id id = n.id;
			auto [it, inserted] = state_.nodes.emplace(id, std::move(n));
			node_state& node    = it->second;
			state_.order.push_back(id);
			for (const port_group& g : node.ports.groups) {
				if (g.count == arity::single) {
					for (bool output : {false, true}) {
						for (const port_decl& d : output ? g.outputs : g.inputs) {
							pin_state p{uuid::generate(), g.name, d.name, output, false, {}, d.type};
							node.single_pins.push_back(p.id);
							add_pin(node, std::move(p));
						}
					}
				} else {
					group_state gs{g.name, {}};
					for (std::uint32_t i = 0; i < g.min; ++i) {
						gs.slots.push_back(make_slot(node, g));
					}
					node.groups.push_back(std::move(gs));
				}
			}
		}

		node_id graph_impl::add_node(std::string_view type_id, ref<data> settings)
		{
			node_state n  = make_node(type_id, std::move(settings));
			node_id    id = n.id;
			std::lock_guard guard(mutex_);
			insert_node(std::move(n));
			bump();
			return id;
		}

		void graph_impl::remove_node(node_id id)
		{
			std::lock_guard guard(mutex_);
			node_state&      n = node(id);
			std::set<pin_id> pins;
			for (const auto& [pin, p] : n.pins) {
				pins.insert(pin);
			}
			std::set<pin_id> touched = drop_wires_of(pins);
			drop_publications_of(pins);
			for (pin_id pin : pins) {
				state_.pin_owner.erase(pin);
			}
			state_.nodes.erase(id);
			std::erase(state_.order, id);
			settle(touched);
			bump();
		}

		void graph_impl::set_settings(node_id id, ref<data> settings)
		{
			settings = copy_or_empty(settings);
			ref<node_type> type;
			{
				std::lock_guard guard(mutex_);
				type = node(id).type;
			}
			// The node type's ports() runs outside the lock.
			std::optional<port_set> ports;
			if (type) {
				ports = type->ports(*settings);
			}

			std::lock_guard guard(mutex_);
			node_state&     n = node(id);
			n.settings        = settings;
			if (!n.type || !ports) {
				bump();
				return;
			}

			// Keep the pins of ports that still exist (by key, and in the same direction), drop the others.
			std::vector<pin_id> singles;
			auto keep_single = [&](const port_group& g, const port_decl& d, bool output) {
				for (pin_id old : n.single_pins) {
					pin_state& p = n.pins.at(old);
					if (p.port == d.name && p.output == output && std::ranges::find(singles, old) == singles.end()) {
						p.group = g.name;
						p.type  = d.type;
						singles.push_back(old);
						return;
					}
				}
				pin_state p{uuid::generate(), g.name, d.name, output, false, {}, d.type};
				singles.push_back(p.id);
				add_pin(n, std::move(p));
			};
			std::vector<group_state> groups;
			for (const port_group& g : ports->groups) {
				if (g.count == arity::single) {
					for (bool output : {false, true}) {
						for (const port_decl& d : output ? g.outputs : g.inputs) {
							keep_single(g, d, output);
						}
					}
					continue;
				}
				group_state gs{g.name, {}};
				for (group_state& old : n.groups) {
					if (old.name == g.name) {
						gs.slots = std::move(old.slots);
					}
				}
				for (slot_state& s : gs.slots) {
					std::vector<pin_id> pins;
					for (bool output : {false, true}) {
						for (const port_decl& d : output ? g.outputs : g.inputs) {
							auto it = std::ranges::find_if(s.pins, [&](pin_id pin) {
								const pin_state& p = n.pins.at(pin);
								return p.port == d.name && p.output == output;
							});
							if (it != s.pins.end()) {
								n.pins.at(*it).type = d.type;
								pins.push_back(*it);
							} else {
								pin_state p{uuid::generate(), g.name, d.name, output, true, s.id, d.type};
								pins.push_back(p.id);
								add_pin(n, std::move(p));
							}
						}
					}
					s.pins = std::move(pins);
				}
				while (g.max != 0 && gs.slots.size() > g.max) {
					gs.slots.pop_back();
				}
				while (gs.slots.size() < g.min) {
					gs.slots.push_back(make_slot(n, g));
				}
				groups.push_back(std::move(gs));
			}
			std::set<pin_id> live(singles.begin(), singles.end());
			for (const group_state& g : groups) {
				for (const slot_state& slot : g.slots) {
					live.insert(slot.pins.begin(), slot.pins.end());
				}
			}
			std::set<pin_id> vanished;
			for (const auto& [pin, p] : n.pins) {
				if (!live.contains(pin)) {
					vanished.insert(pin);
				}
			}
			n.ports       = std::move(*ports);
			n.single_pins = std::move(singles);
			n.groups      = std::move(groups);

			std::set<pin_id> touched = drop_wires_of(vanished);
			drop_publications_of(vanished);
			erase_pins(n, std::vector<pin_id>(vanished.begin(), vanished.end()));
			settle(touched);
			unbind_unused(n, state_);
			recheck_wires(n);
			bump();
		}

		// Drops the wires of `n` whose types no longer agree after a settings change, binding variables where a wire
		// now fixes them.
		void graph_impl::recheck_wires(node_state& n)
		{
			for (bool changed = true; changed;) {
				changed = false;
				for (std::size_t i = 0; i < state_.wires.size(); ++i) {
					const wire_record w = state_.wires[i];
					if (state_.pin_owner.at(w.from) != n.id && state_.pin_owner.at(w.to) != n.id) {
						continue;
					}
					node_state& from = state_.nodes.at(state_.pin_owner.at(w.from));
					node_state& to   = state_.nodes.at(state_.pin_owner.at(w.to));
					bool        ok   = true;
					try {
						unify_plan plan = unify(*domain_, from, from.pins.at(w.from).type, to, to.pins.at(w.to).type);
						ok              = !plan.bridge;
						if (ok) {
							apply(state_, plan);
						}
					} catch (const error::invalid_argument&) {
						ok = false;
					}
					if (!ok) {
						std::set<pin_id> touched = drop_wires_of({w.to});
						settle(touched);
						changed = true;
						break;
					}
				}
			}
		}

		// --- wires and publications ---

		std::set<pin_id> graph_impl::drop_wires_of(const std::set<pin_id>& pins)
		{
			std::set<pin_id> touched;
			std::erase_if(state_.wires, [&](const wire_record& w) {
				if (pins.contains(w.from) || pins.contains(w.to)) {
					touched.insert(w.from);
					touched.insert(w.to);
					return true;
				}
				return false;
			});
			return touched;
		}

		void graph_impl::drop_publications_of(const std::set<pin_id>& pins)
		{
			std::erase_if(state_.published, [&](const published_record& p) { return pins.contains(p.output); });
		}

		// After wires were removed: shrinks auto_shrink groups whose slot of a touched pin was left with no wires (and
		// no publications), and unbinds the variables nothing uses any more.
		void graph_impl::settle(const std::set<pin_id>& touched)
		{
			std::set<node_id> nodes;
			for (pin_id pin : touched) {
				auto owner = state_.pin_owner.find(pin);
				if (owner == state_.pin_owner.end()) {
					continue;
				}
				node_state& n = state_.nodes.at(owner->second);
				nodes.insert(n.id);
				const pin_state& p = n.pins.at(pin);
				if (!p.in_slot) {
					continue;
				}
				const port_group* decl = decl_group(n, p.group);
				group_state&      g    = variadic(n, p.group);
				if (!decl || !decl->auto_shrink || g.slots.size() <= decl->min) {
					continue;
				}
				auto slot = std::ranges::find_if(g.slots, [&](const slot_state& s) { return s.id == p.slot; });
				bool used = std::ranges::any_of(slot->pins, [&](pin_id id) {
					return state_.has_wire(id)
						|| std::ranges::any_of(state_.published, [&](const published_record& r) { return r.output == id; });
				});
				if (!used) {
					std::vector<pin_id> pins = slot->pins;
					g.slots.erase(slot);
					erase_pins(n, pins);
				}
			}
			for (node_id id : nodes) {
				unbind_unused(state_.nodes.at(id), state_);
			}
		}

		graph_impl::target graph_impl::resolve(const endpoint& e, mode m, std::optional<bool> want_output) const
		{
			auto unknown = [&](const std::string& what) {
				std::string message = "graph: " + what + " on node " + e.node.to_string();
				if (m == mode::lookup) {
					throw error::not_found(message);
				}
				throw error::invalid_argument(message);
			};

			const node_state& n = node(e.node);
			target            t;
			t.node = const_cast<node_state*>(&n);
			t.port = e.port;

			if (n.missing) {
				for (const auto& [id, p] : n.pins) {
					if (key_of(n, p) == e.port) {
						t.pin    = id;
						t.output = p.output;
					}
				}
				if (!t.pin) {
					if (m == mode::lookup || !want_output || !naming::is_valid_key(e.port)) {
						unknown("unknown port " + e.port);
					}
					t.new_missing = true;
					t.output      = *want_output;
				}
			} else {
				auto ref = parse_port_key(n.ports, e.port);
				if (!ref) {
					unknown("unknown port " + e.port);
				}
				const port_group* g = decl_group(n, ref->group);
				t.group             = ref->group;
				t.port              = ref->port;
				// A port name may be both an input and an output of one group: prefer the wanted direction.
				const bool       first = want_output.value_or(false);
				const port_decl* d     = find_decl(*g, ref->port, first);
				t.output               = first;
				if (!d) {
					d        = find_decl(*g, ref->port, !first);
					t.output = !first;
				}
				t.type = d->type;
				if (!ref->slot) {
					for (pin_id id : n.single_pins) {
						const pin_state& p = n.pins.at(id);
						if (p.port == ref->port && p.output == t.output) {
							t.pin = id;
						}
					}
				} else {
					const group_state& gs    = variadic(n, ref->group);
					const auto         count = static_cast<std::uint32_t>(gs.slots.size());
					if (*ref->slot < count) {
						for (pin_id id : gs.slots[*ref->slot].pins) {
							const pin_state& p = n.pins.at(id);
							if (p.port == ref->port && p.output == t.output) {
								t.pin = id;
							}
						}
					} else if (m == mode::lookup) {
						unknown("no slot " + std::to_string(*ref->slot) + " for port " + e.port);
					} else if (*ref->slot > count || (g->max != 0 && count >= g->max)) {
						throw error::out_of_range("graph: slot " + std::to_string(*ref->slot) + " of " + ref->group
							+ " is out of range (" + std::to_string(count) + " slots)");
					} else {
						t.new_slot = true;
					}
				}
				if (!t.pin && !t.new_slot) {
					unknown("unknown port " + e.port);
				}
			}
			if (want_output && t.output != *want_output) {
				throw error::invalid_argument("graph: " + e.port + (t.output ? " is an output" : " is an input"));
			}
			return t;
		}

		pin_id graph_impl::materialize(const target& t)
		{
			node_state& n = *t.node;
			if (t.pin) {
				return *t.pin;
			}
			if (t.new_missing) {
				pin_state p{uuid::generate(), {}, t.port, t.output, false, {}, {}};
				pin_id    id = p.id;
				n.single_pins.push_back(id);
				add_pin(n, std::move(p));
				return id;
			}
			group_state& gs = variadic(n, t.group);
			gs.slots.push_back(make_slot(n, *decl_group(n, t.group)));
			for (pin_id id : gs.slots.back().pins) {
				const pin_state& p = n.pins.at(id);
				if (p.port == t.port && p.output == t.output) {
					return id;
				}
			}
			throw error::not_found("graph: port " + t.port + " missing from a new slot");
		}

		std::vector<node_id> graph_impl::connect(const endpoint& output, const endpoint& input)
		{
			std::lock_guard guard(mutex_);
			target          out = resolve(output, mode::connect, true);
			target          in  = resolve(input, mode::connect, false);
			if (in.pin && state_.has_wire(*in.pin)) {
				throw error::already_exists("graph: input " + input.port + " already has a wire");
			}
			if (out.new_missing && in.new_missing && out.node == in.node && out.port == in.port) {
				throw error::invalid_argument("graph: " + input.port + " can't be both an output and an input");
			}
			unify_plan plan = unify(*domain_, *out.node, out.type, *in.node, in.type);

			std::optional<node_state> bridge;
			if (plan.bridge) {
				// Runs the bridge type's ports() under the lock.
				auto settings = data::create();
				settings->set_bool("auto-inserted", true);
				bridge = make_node(*plan.bridge, settings);
			}

			// Nothing below throws for a reason other than running out of memory.
			pin_id from = materialize(out);
			// Making the output's slot may have made the input's too (a variadic group with inputs and outputs).
			pin_id to = materialize(resolve(input, mode::connect, false));
			apply(state_, plan);

			std::vector<node_id> inserted;
			if (bridge) {
				node_id id = bridge->id;
				insert_node(std::move(*bridge));
				inserted.push_back(id);
				pin_id bridge_in  = materialize(resolve({id, "in"}, mode::connect, false));
				pin_id bridge_out = materialize(resolve({id, "out"}, mode::connect, true));
				state_.wires.push_back({from, bridge_in});
				state_.wires.push_back({bridge_out, to});
			} else {
				state_.wires.push_back({from, to});
			}
			bump();
			return inserted;
		}

		std::vector<node_id> graph_impl::insert_conversions(const plan& compiled)
		{
			auto& from_plan = static_cast<const plan_impl&>(compiled);

			// A mismatch whose wire is still there as compiled, and the converter for its type.
			struct candidate {
				pin_id         from;
				pin_id         to;
				ref<converter> conv;
				ref<format>    offered;
				ref<format>    wanted;
				node_state     node; // the convert node, built outside the lock
			};

			// The wire into `to` if it still comes from `from`.
			auto current_wire = [&](pin_id from, pin_id to) -> wire_record* {
				auto wire = std::ranges::find_if(state_.wires, [&](const wire_record& w) { return w.to == to; });
				if (wire == state_.wires.end() || wire->from != from || !state_.pin_owner.contains(to)) {
					return nullptr;
				}
				return &*wire;
			};

			// 1. Under the lock: which mismatches can still be fixed, and by which converter.
			std::vector<candidate> candidates;
			{
				std::lock_guard guard(mutex_);
				// The mismatches are on the graph's own inputs (those of an expanded template or repeat node included),
				// so the wires are those of the snapshot the plan was compiled from, before the expansion.
				const auto& source = *from_plan.source;
				for (const format_mismatch& m : from_plan.mismatch_list) {
					// The input pin (a node may have an output of the same name).
					std::optional<pin_id> in_pin;
					if (auto rec = std::ranges::find(source.nodes(), m.input.node, &node_record::id); rec != source.nodes().end()) {
						auto pin = std::ranges::find_if(rec->pins, [&](const pin_record& p) { return !p.output && p.key == m.input.port; });
						if (pin != rec->pins.end()) {
							in_pin = pin->id;
						}
					}
					if (!in_pin || !m.offered || !m.wanted) {
						continue;
					}
					// The wire the plan was compiled with; it has to be there still.
					auto& wires         = source.wires();
					auto  compiled_wire = std::ranges::find_if(wires, [&](const wire_record& w) { return w.to == *in_pin; });
					if (compiled_wire == wires.end() || !current_wire(compiled_wire->from, *in_pin)) {
						continue;
					}
					const node_state& consumer = state_.nodes.at(state_.pin_owner.at(*in_pin));
					auto              type     = resolved_type(consumer, consumer.pins.at(*in_pin).type);
					if (!type) {
						continue;
					}
					ref<converter> conv = domain_->converter_for(*type);
					if (!conv) {
						continue;
					}
					candidates.push_back({compiled_wire->from, *in_pin, std::move(conv), m.offered, m.wanted, {}});
				}
			}

			// 2. Without the lock: the converters' settings and the convert nodes (their ports()). A node type that
			// throws in ports() aborts the whole edit; one without single `in` and `out` ports can't convert.
			auto has_port = [](const node_state& n, std::string_view name, bool output) {
				return std::ranges::any_of(n.ports.groups, [&](const port_group& g) {
					return g.count == arity::single && find_decl(g, name, output);
				});
			};
			std::erase_if(candidates, [&](candidate& c) {
				ref<data> settings;
				try {
					settings = c.conv->settings(*c.offered, *c.wanted);
				} catch (...) {
					// A converter that throws can't fix this wire.
				}
				if (!settings) {
					return true;
				}
				settings = settings->clone();
				settings->set_bool("auto-inserted", true);
				c.node = make_node(c.conv->node_type_id(), settings);
				return c.node.missing || !has_port(c.node, "in", false) || !has_port(c.node, "out", true);
			});
			if (candidates.empty()) {
				return {};
			}

			// 3. Under the lock again: skip the wires that changed meanwhile, then apply the rest in one edit.
			std::lock_guard guard(mutex_);
			std::erase_if(candidates, [&](const candidate& c) { return !current_wire(c.from, c.to); });
			std::vector<node_id> inserted;
			inserted.reserve(candidates.size());
			// Nothing below throws for a reason other than running out of memory.
			for (candidate& c : candidates) {
				node_id id = c.node.id;
				insert_node(std::move(c.node));
				const node_state& n = state_.nodes.at(id);
				auto single = [&](std::string_view port, bool output) {
					return *std::ranges::find_if(n.single_pins, [&](pin_id pin) {
						const pin_state& p = n.pins.at(pin);
						return p.port == port && p.output == output;
					});
				};
				pin_id conv_in              = single("in", false);
				pin_id conv_out             = single("out", true);
				*current_wire(c.from, c.to) = {c.from, conv_in};
				state_.wires.push_back({conv_out, c.to});
				inserted.push_back(id);
			}
			if (!inserted.empty()) {
				bump();
			}
			return inserted;
		}

		void graph_impl::disconnect(const endpoint& input)
		{
			std::lock_guard guard(mutex_);
			target          in = resolve(input, mode::connect, false);
			if (!in.pin || !state_.has_wire(*in.pin)) {
				throw error::not_found("graph: input " + input.port + " has no wire");
			}
			settle(drop_wires_of({*in.pin}));
			bump();
		}

		void graph_impl::publish(const endpoint& output, std::string_view name)
		{
			if (!naming::is_valid_key(name)) {
				throw error::invalid_argument("graph: invalid published name: " + std::string(name));
			}
			std::lock_guard guard(mutex_);
			target          out = resolve(output, mode::connect, true);
			if (std::ranges::any_of(state_.published, [&](const published_record& p) { return p.name == name; })) {
				throw error::already_exists("graph: already published: " + std::string(name));
			}
			pin_id pin = materialize(out);
			state_.published.push_back({std::string(name), pin});
			bump();
		}

		void graph_impl::unpublish(std::string_view name)
		{
			std::lock_guard guard(mutex_);
			if (std::erase_if(state_.published, [&](const published_record& p) { return p.name == name; }) == 0) {
				throw error::not_found("graph: not published: " + std::string(name));
			}
			bump();
		}

		std::optional<std::string> graph_impl::port_type(const endpoint& e) const
		{
			std::lock_guard guard(mutex_);
			target          t = resolve(e, mode::connect, std::nullopt);
			if (t.node->missing) {
				return std::nullopt;
			}
			return resolved_type(*t.node, t.type);
		}

		pin_id graph_impl::pin(const endpoint& e) const
		{
			std::lock_guard guard(mutex_);
			return *resolve(e, mode::lookup, std::nullopt).pin;
		}

		endpoint graph_impl::endpoint_of(pin_id id) const
		{
			std::lock_guard guard(mutex_);
			auto            owner = state_.pin_owner.find(id);
			if (owner == state_.pin_owner.end()) {
				throw error::not_found("graph: unknown pin " + id.to_string());
			}
			const node_state& n = state_.nodes.at(owner->second);
			return endpoint{n.id, key_of(n, n.pins.at(id))};
		}

		// --- slots ---

		std::uint32_t graph_impl::slot_count(node_id id, std::string_view group) const
		{
			std::lock_guard guard(mutex_);
			return static_cast<std::uint32_t>(variadic(node(id), group).slots.size());
		}

		std::uint32_t graph_impl::add_slot(node_id id, std::string_view group, std::optional<std::uint32_t> at)
		{
			std::lock_guard   guard(mutex_);
			node_state&       n     = node(id);
			group_state&      gs    = variadic(n, group);
			const port_group* g     = decl_group(n, group);
			if (!g) {
				throw error::invalid_argument("graph: the type of " + id.to_string() + " is missing, so its slots can't change");
			}
			const auto        count = static_cast<std::uint32_t>(gs.slots.size());
			const std::uint32_t pos = at.value_or(count);
			if (pos > count) {
				throw error::out_of_range("graph: slot position " + std::to_string(pos) + " is out of range");
			}
			if (g->max != 0 && count >= g->max) {
				throw error::out_of_range("graph: " + std::string(group) + " has its maximum of " + std::to_string(g->max) + " slots");
			}
			gs.slots.insert(gs.slots.begin() + pos, make_slot(n, *g));
			bump();
			return pos;
		}

		void graph_impl::remove_slot(node_id id, std::string_view group, std::uint32_t slot)
		{
			std::lock_guard   guard(mutex_);
			node_state&       n  = node(id);
			group_state&      gs = variadic(n, group);
			const port_group* g  = decl_group(n, group);
			if (!g) {
				throw error::invalid_argument("graph: the type of " + id.to_string() + " is missing, so its slots can't change");
			}
			if (slot >= gs.slots.size()) {
				throw error::out_of_range("graph: no slot " + std::to_string(slot) + " in " + std::string(group));
			}
			if (gs.slots.size() <= g->min) {
				throw error::invalid_argument("graph: " + std::string(group) + " needs at least " + std::to_string(g->min) + " slots");
			}
			std::vector<pin_id> pins = gs.slots[slot].pins;
			std::set<pin_id>    pin_set(pins.begin(), pins.end());
			std::set<pin_id>    touched = drop_wires_of(pin_set);
			drop_publications_of(pin_set);
			gs.slots.erase(gs.slots.begin() + slot);
			erase_pins(n, pins);
			settle(touched);
			unbind_unused(n, state_);
			bump();
		}

		void graph_impl::move_slot(node_id id, std::string_view group, std::uint32_t from, std::uint32_t to)
		{
			std::lock_guard guard(mutex_);
			group_state&    gs = variadic(node(id), group);
			if (from >= gs.slots.size() || to >= gs.slots.size()) {
				throw error::out_of_range("graph: slot position out of range in " + std::string(group));
			}
			auto first = gs.slots.begin();
			if (from < to) {
				std::rotate(first + from, first + from + 1, first + to + 1);
			} else {
				std::rotate(first + to, first + from, first + from + 1);
			}
			bump();
		}

		ref<data> graph_impl::slot_settings(node_id id, std::string_view group, std::uint32_t slot) const
		{
			std::lock_guard    guard(mutex_);
			const group_state& gs = variadic(node(id), group);
			if (slot >= gs.slots.size()) {
				throw error::out_of_range("graph: no slot " + std::to_string(slot) + " in " + std::string(group));
			}
			return gs.slots[slot].settings->clone();
		}

		void graph_impl::set_slot_settings(node_id id, std::string_view group, std::uint32_t slot, ref<data> settings)
		{
			settings = copy_or_empty(settings);
			std::lock_guard guard(mutex_);
			group_state&    gs = variadic(node(id), group);
			if (slot >= gs.slots.size()) {
				throw error::out_of_range("graph: no slot " + std::to_string(slot) + " in " + std::string(group));
			}
			gs.slots[slot].settings = std::move(settings);
			bump();
		}

		// --- loading ---

		node_state graph_impl::load_node(const node_record& file) const
		{
			if (!naming::is_valid_type_id(file.type_id)) {
				throw error::invalid_argument("graph file: invalid type ID: " + file.type_id);
			}
			node_state n;
			n.id           = file.id;
			n.type_id      = file.type_id;
			n.type_version = file.type_version;
			n.settings     = copy_or_empty(file.settings);

			// The type, if it is there and can take the file's settings; plugin code runs here, outside the lock.
			auto               t  = lock_core()->registry().find(file.type_id);
			ref<node_type>     type;
			ref<data>          settings;
			port_set           ports;
			if (t) {
				auto* nt = dynamic_cast<node_type*>(t.get());
				if (!nt) {
					throw error::invalid_argument("graph file: not a node type: " + file.type_id);
				}
				if (!nt->domain().empty() && nt->domain() != domain_id_) {
					throw error::invalid_argument("graph file: node type " + file.type_id + " is of domain " + std::string(nt->domain())
						+ ", not " + domain_id_);
				}
				if (nt->version() >= file.type_version) {
					const char* stage = "ports";
					try {
						settings = copy_or_empty(file.settings);
						if (nt->version() > file.type_version) {
							stage = "migrate";
							nt->migrate(*settings, file.type_version);
							stage = "ports";
						}
						ports = nt->ports(*settings);
						type  = ref<node_type>::retain(nt);
					} catch (const std::exception& e) {
						type             = {};
						n.missing_reason = std::string(stage)
							+ (stage == std::string_view("migrate") ? " from type version " + std::to_string(file.type_version) : std::string())
							+ " failed: " + e.what();
					}
				} else {
					n.missing_reason = "saved with type version " + std::to_string(file.type_version) + ", newer than the installed "
						+ std::to_string(nt->version());
				}
				if (!n.missing_reason.empty()) {
					if (auto c = core_.lock()) {
						c->logger()->warning("graph: node {} ({}) loads as missing: {}", file.id.to_string(), file.type_id, n.missing_reason);
					}
				}
			}

			// The slots of the file by group, in file order.
			std::map<std::string, std::vector<const slot_record*>, std::less<>> file_slots;
			std::map<slot_id, const slot_record*>                                slot_of;
			for (const slot_record& s : file.slots) {
				file_slots[s.group].push_back(&s);
				slot_of.emplace(s.id, &s);
			}

			if (!type) {
				n.missing = true;
				for (const slot_record& s : file.slots) {
					auto g = std::ranges::find_if(n.groups, [&](const group_state& x) { return x.name == s.group; });
					if (g == n.groups.end()) {
						n.groups.push_back({s.group, {}});
						g = std::prev(n.groups.end());
					}
					g->slots.push_back({s.id, copy_or_empty(s.settings), {}});
				}
				for (const pin_record& p : file.pins) {
					pin_state state{p.id, {}, p.port, false, !p.slot.is_nil(), p.slot, {}};
					if (state.in_slot) {
						state.group = slot_of.at(p.slot)->group;
						for (group_state& g : n.groups) {
							for (slot_state& s : g.slots) {
								if (s.id == p.slot) {
									s.pins.push_back(p.id);
								}
							}
						}
					} else {
						n.single_pins.push_back(p.id);
					}
					n.pins.emplace(p.id, std::move(state));
				}
				return n;
			}

			n.type     = std::move(type);
			n.settings = std::move(settings);
			n.ports    = std::move(ports);
			n.type_version = n.type->version();

			// File pins are taken by port name (and slot), in the order the type lists its ports; whatever the file lacks is
			// made, and whatever the type does not list is dropped.
			std::vector<bool> used(file.pins.size(), false);
			auto              take = [&](std::string_view port, const slot_id& slot) -> pin_id {
                for (std::size_t i = 0; i < file.pins.size(); ++i) {
                    if (!used[i] && file.pins[i].port == port && file.pins[i].slot == slot) {
                        used[i] = true;
                        return file.pins[i].id;
                    }
                }
                return uuid::generate();
			};

			for (const auto& [group, slots] : file_slots) {
				const port_group* g = decl_group(n, group);
				if (!g || g->count != arity::variadic) {
					throw error::invalid_argument("graph file: node " + file.id.to_string() + " has slots of the group " + group
						+ ", which " + file.type_id + " does not have");
				}
				if (g->max != 0 && slots.size() > g->max) {
					throw error::invalid_argument("graph file: node " + file.id.to_string() + " has " + std::to_string(slots.size())
						+ " slots of " + group + ", more than " + std::to_string(g->max));
				}
			}
			for (const port_group& g : n.ports.groups) {
				if (g.count == arity::single) {
					for (bool output : {false, true}) {
						for (const port_decl& d : output ? g.outputs : g.inputs) {
							pin_state p{take(d.name, slot_id()), g.name, d.name, output, false, {}, d.type};
							n.single_pins.push_back(p.id);
							n.pins.emplace(p.id, std::move(p));
						}
					}
					continue;
				}
				group_state gs{g.name, {}};
				auto        found = file_slots.find(g.name);
				std::size_t known = found == file_slots.end() ? 0 : found->second.size();
				for (std::size_t i = 0; i < std::max<std::size_t>(known, g.min); ++i) {
					slot_state s{i < known ? found->second[i]->id : uuid::generate(), i < known ? copy_or_empty(found->second[i]->settings) : data::create(), {}};
					for (bool output : {false, true}) {
						for (const port_decl& d : output ? g.outputs : g.inputs) {
							pin_state p{take(d.name, s.id), g.name, d.name, output, true, s.id, d.type};
							s.pins.push_back(p.id);
							n.pins.emplace(p.id, std::move(p));
						}
					}
					gs.slots.push_back(std::move(s));
				}
				n.groups.push_back(std::move(gs));
			}
			return n;
		}

		void graph_impl::add_node_with_id(const node_record& file)
		{
			node_state n = load_node(file);
			std::lock_guard guard(mutex_);
			auto claimed = [&](const uuid& id) { return state_.nodes.contains(id) || state_.pin_owner.contains(id); };
			if (claimed(n.id) || std::ranges::any_of(n.pins, [&](const auto& p) { return state_.pin_owner.contains(p.first); })) {
				throw error::invalid_argument("graph file: node " + n.id.to_string() + " reuses an ID");
			}
			node_id id = n.id;
			for (const auto& [pin, p] : n.pins) {
				state_.pin_owner[pin] = id;
			}
			state_.nodes.emplace(id, std::move(n));
			state_.order.push_back(id);
			bump();
		}

		void graph_impl::load_links(const std::vector<wire_record>& wires, const std::vector<published_record>& published)
		{
			std::lock_guard guard(mutex_);

			// The direction the file gives each pin of a missing node, by the way it is used.
			std::map<pin_id, bool> given;
			auto                   direct = [&](pin_id pin, bool output, const char* what) {
                node_state& owner = state_.nodes.at(state_.pin_owner.at(pin));
                pin_state&  p     = owner.pins.at(pin);
                if (owner.missing) {
                    auto [it, fresh] = given.emplace(pin, output);
                    if (!fresh && it->second != output) {
                        throw error::invalid_argument("graph file: pin " + pin.to_string() + " is used as both an output and an input");
                    }
                    p.output = output;
                } else if (p.output != output) {
                    throw error::invalid_argument(
                        std::string("graph file: ") + what + " " + pin.to_string() + " is " + (p.output ? "an output" : "an input"));
                }
			};

			std::vector<wire_record> kept;
			std::set<pin_id>         wired;
			for (const wire_record& w : wires) {
				if (!state_.pin_owner.contains(w.from) || !state_.pin_owner.contains(w.to)) {
					continue; // the pin was dropped with a port the type no longer has
				}
				direct(w.from, true, "wire from");
				direct(w.to, false, "wire to");
				if (!wired.insert(w.to).second) {
					throw error::invalid_argument("graph file: pin " + w.to.to_string() + " has more than one wire");
				}
				kept.push_back(w);
			}

			// Binding a type variable can make a wire checkable that was not before, so go round until all are.
			std::vector<bool> done(kept.size(), false);
			for (std::size_t left = kept.size(); left > 0;) {
				std::string  last;
				std::size_t  before = left;
				for (std::size_t i = 0; i < kept.size(); ++i) {
					if (done[i]) {
						continue;
					}
					const wire_record& w    = kept[i];
					node_state&        from = state_.nodes.at(state_.pin_owner.at(w.from));
					node_state&        to   = state_.nodes.at(state_.pin_owner.at(w.to));
					try {
						unify_plan plan = unify(*domain_, from, from.pins.at(w.from).type, to, to.pins.at(w.to).type);
						if (plan.bridge) {
							throw error::invalid_argument("type mismatch: needs a bridge");
						}
						apply(state_, plan);
						done[i] = true;
						--left;
					} catch (const error::invalid_argument& e) {
						last = "graph file: wire " + w.from.to_string() + " to " + w.to.to_string() + ": " + e.what();
					}
				}
				if (left == before) {
					throw error::invalid_argument(last);
				}
			}
			state_.wires = std::move(kept);

			for (const published_record& p : published) {
				if (!naming::is_valid_key(p.name)) {
					throw error::invalid_argument("graph file: invalid published name: " + p.name);
				}
				if (std::ranges::any_of(state_.published, [&](const published_record& r) { return r.name == p.name; })) {
					throw error::invalid_argument("graph file: published twice: " + p.name);
				}
				if (!state_.pin_owner.contains(p.output)) {
					continue;
				}
				direct(p.output, true, "published pin");
				state_.published.push_back(p);
			}
			bump();
		}

		// --- snapshots ---

		ref<knurbs::graph::snapshot> graph_impl::snapshot() const
		{
			auto            s = make<snapshot_impl>();
			std::lock_guard guard(mutex_);
			s->domain_    = domain_id_;
			s->revision_  = revision();
			s->wires_     = state_.wires;
			s->published_ = state_.published;
			s->nodes_.reserve(state_.order.size());
			for (node_id id : state_.order) {
				const node_state& n = state_.nodes.at(id);
				node_record       r{n.id, n.type_id, n.type_version, n.settings->clone(), {}, {}, n.bound, n.missing, n.missing_reason};
				auto add_pin_record = [&](pin_id pin) {
					const pin_state& state = n.pins.at(pin);
					std::string      key   = key_of(n, state);
					s->endpoints_.emplace(pin, endpoint{n.id, key});
					s->pins_.emplace(std::pair{n.id, key}, pin);
					r.pins.push_back(pin_record{pin, std::move(key), state.output, state.port, state.in_slot ? state.slot : slot_id()});
				};
				for (pin_id pin : n.single_pins) {
					add_pin_record(pin);
				}
				for (const group_state& g : n.groups) {
					for (const slot_state& slot : g.slots) {
						r.slots.push_back(slot_record{slot.id, g.name, slot.settings->clone()});
						for (pin_id pin : slot.pins) {
							add_pin_record(pin);
						}
					}
				}
				s->nodes_.push_back(std::move(r));
			}
			return s;
		}

	} // namespace detail

	// --- public forwarding ---

	namespace {

		detail::graph_impl& impl(graph& g) noexcept
		{
			return static_cast<detail::graph_impl&>(g);
		}

		const detail::graph_impl& impl(const graph& g) noexcept
		{
			return static_cast<const detail::graph_impl&>(g);
		}

		const detail::snapshot_impl& impl(const snapshot& s) noexcept
		{
			return static_cast<const detail::snapshot_impl&>(s);
		}

	} // namespace

	std::string_view snapshot::domain() const noexcept
	{
		return impl(*this).domain_;
	}

	std::uint64_t snapshot::revision() const noexcept
	{
		return impl(*this).revision_;
	}

	const std::vector<node_record>& snapshot::nodes() const noexcept
	{
		return impl(*this).nodes_;
	}

	const std::vector<wire_record>& snapshot::wires() const noexcept
	{
		return impl(*this).wires_;
	}

	const std::vector<published_record>& snapshot::published() const noexcept
	{
		return impl(*this).published_;
	}

	std::optional<endpoint> snapshot::endpoint_of(pin_id pin) const
	{
		auto& s  = impl(*this);
		auto  it = s.endpoints_.find(pin);
		if (it == s.endpoints_.end()) {
			return std::nullopt;
		}
		return it->second;
	}

	std::optional<pin_id> snapshot::pin_of(const endpoint& e) const
	{
		auto& s  = impl(*this);
		auto  it = s.pins_.find(std::pair{e.node, e.port});
		if (it == s.pins_.end()) {
			return std::nullopt;
		}
		return it->second;
	}

	ref<graph> graph::create(ref<core> c, std::string_view domain_id)
	{
		if (!c) {
			throw error::invalid_argument("graph: no core");
		}
		auto d = c->graph_domains().find(domain_id);
		if (!d) {
			throw error::not_found("graph: unknown domain " + std::string(domain_id));
		}
		detail::freeze(*d);
		return make<detail::graph_impl>(weak<core>(c), std::move(d));
	}

	node_id graph::add_node(std::string_view type_id, ref<data> settings)
	{
		return impl(*this).add_node(type_id, std::move(settings));
	}

	void graph::remove_node(node_id node)
	{
		impl(*this).remove_node(node);
	}

	void graph::set_settings(node_id node, ref<data> settings)
	{
		impl(*this).set_settings(node, std::move(settings));
	}

	std::uint32_t graph::slot_count(node_id node, std::string_view group) const
	{
		return impl(*this).slot_count(node, group);
	}

	std::uint32_t graph::add_slot(node_id node, std::string_view group, std::optional<std::uint32_t> at)
	{
		return impl(*this).add_slot(node, group, at);
	}

	void graph::remove_slot(node_id node, std::string_view group, std::uint32_t slot)
	{
		impl(*this).remove_slot(node, group, slot);
	}

	void graph::move_slot(node_id node, std::string_view group, std::uint32_t from, std::uint32_t to)
	{
		impl(*this).move_slot(node, group, from, to);
	}

	ref<data> graph::slot_settings(node_id node, std::string_view group, std::uint32_t slot) const
	{
		return impl(*this).slot_settings(node, group, slot);
	}

	void graph::set_slot_settings(node_id node, std::string_view group, std::uint32_t slot, ref<data> settings)
	{
		impl(*this).set_slot_settings(node, group, slot, std::move(settings));
	}

	pin_id graph::pin(const endpoint& e) const
	{
		return impl(*this).pin(e);
	}

	endpoint graph::endpoint_of(pin_id pin) const
	{
		return impl(*this).endpoint_of(pin);
	}

	std::vector<node_id> graph::connect(const endpoint& output, const endpoint& input)
	{
		return impl(*this).connect(output, input);
	}

	void graph::disconnect(const endpoint& input)
	{
		impl(*this).disconnect(input);
	}

	void graph::publish(const endpoint& output, std::string_view name)
	{
		impl(*this).publish(output, name);
	}

	void graph::unpublish(std::string_view name)
	{
		impl(*this).unpublish(name);
	}

	std::vector<node_id> graph::insert_conversions(const plan& compiled)
	{
		return impl(*this).insert_conversions(compiled);
	}

	std::optional<std::string> graph::port_type(const endpoint& e) const
	{
		return impl(*this).port_type(e);
	}

	ref<snapshot> graph::snapshot() const
	{
		return impl(*this).snapshot();
	}

	std::uint64_t graph::revision() const noexcept
	{
		return impl(*this).revision();
	}

} // namespace knurbs::graph
