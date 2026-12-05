#include "knurbs/graph/compiler.hpp"

#include <algorithm>
#include <exception>
#include <functional>
#include <map>
#include <queue>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../registry-impl.hpp"
#include "core-nodes.hpp"
#include "instance-store.hpp"
#include "knurbs/core.hpp"
#include "knurbs/error.hpp"
#include "plan-impl.hpp"
#include "subgraph.hpp"
#include "templates-impl.hpp"
#include "typing.hpp"

namespace knurbs::graph {

	namespace {

		struct input_info {
			pin_id      pin;
			std::string key;
			bool        required = true;
		};

		struct output_info {
			pin_id      pin;
			std::string key;
			std::string type; // the port's fixed or bound type; empty while a variable is unbound
		};

		struct node_info {
			const node_record*      record = nullptr;
			ref<node_type>          type; // empty for a missing node
			node_flags              flags = node_flags::none;
			std::vector<input_info>  inputs;
			std::vector<output_info> outputs;
			std::string             reason; // non-empty once the node is disabled
			rate                    clock{0, 1}; // of a clock root
		};

		struct edge {
			std::size_t from;
			std::size_t to;
			pin_id      from_pin;
			pin_id      to_pin;
		};

		const port_decl* find_port(const port_set& ports, std::string_view key, bool output)
		{
			auto ref = parse_port_key(ports, key);
			if (!ref) {
				return nullptr;
			}
			for (auto& g : ports.groups) {
				if (g.name != ref->group) {
					continue;
				}
				for (auto& p : output ? g.outputs : g.inputs) {
					if (p.name == ref->port) {
						return &p;
					}
				}
			}
			return nullptr;
		}

		// Tarjan's strongly connected components over `adj`; returns the components with a cycle in them (more than one
		// node, or a self-loop), each in ascending node order, ordered by their first node.
		std::vector<std::vector<std::size_t>> cyclic_components(const std::vector<std::vector<std::size_t>>& adj)
		{
			const std::size_t n = adj.size();
			constexpr auto    unvisited = static_cast<std::size_t>(-1);

			std::vector<std::size_t> index(n, unvisited);
			std::vector<std::size_t> low(n, 0);
			std::vector<bool>        on_stack(n, false);
			std::vector<std::size_t> stack;
			std::size_t              counter = 0;
			std::vector<std::vector<std::size_t>> result;

			struct frame {
				std::size_t node;
				std::size_t next;
			};

			for (std::size_t root = 0; root < n; ++root) {
				if (index[root] != unvisited) {
					continue;
				}
				std::vector<frame> work{{root, 0}};
				index[root] = low[root] = counter++;
				stack.push_back(root);
				on_stack[root] = true;
				while (!work.empty()) {
					auto& f = work.back();
					if (f.next < adj[f.node].size()) {
						std::size_t w = adj[f.node][f.next++];
						if (index[w] == unvisited) {
							index[w] = low[w] = counter++;
							stack.push_back(w);
							on_stack[w] = true;
							work.push_back({w, 0});
						} else if (on_stack[w]) {
							low[f.node] = std::min(low[f.node], index[w]);
						}
						continue;
					}
					std::size_t v = f.node;
					if (low[v] == index[v]) {
						std::vector<std::size_t> comp;
						std::size_t              w;
						do {
							w = stack.back();
							stack.pop_back();
							on_stack[w] = false;
							comp.push_back(w);
						} while (w != v);
						bool cyclic = comp.size() > 1 || std::ranges::find(adj[v], v) != adj[v].end();
						if (cyclic) {
							std::ranges::sort(comp);
							result.push_back(std::move(comp));
						}
					}
					work.pop_back();
					if (!work.empty()) {
						auto& parent = work.back();
						low[parent.node] = std::min(low[parent.node], low[v]);
					}
				}
			}
			std::ranges::sort(result, [](auto& a, auto& b) { return a.front() < b.front(); });
			return result;
		}

		// The nodes of the component in the order of one cycle through it, starting at its first node.
		std::vector<std::size_t> cycle_in(const std::vector<std::vector<std::size_t>>& adj, const std::vector<std::size_t>& comp)
		{
			std::vector<bool> in_comp(adj.size(), false);
			for (auto c : comp) {
				in_comp[c] = true;
			}
			// A depth-first walk with its own stack (a cycle may be as long as the graph): the walk's path, when it gets
			// back to the start, is the cycle.
			const std::size_t start = comp.front();
			struct frame {
				std::size_t node;
				std::size_t next;
			};
			std::vector<bool>  seen(adj.size(), false);
			std::vector<frame> work{{start, 0}};
			seen[start] = true;
			while (!work.empty()) {
				auto& f = work.back();
				if (f.next == adj[f.node].size()) {
					work.pop_back();
					continue;
				}
				std::size_t w = adj[f.node][f.next++];
				if (!in_comp[w]) {
					continue;
				}
				if (w == start) {
					std::vector<std::size_t> path;
					for (auto& p : work) {
						path.push_back(p.node);
					}
					return path;
				}
				if (!seen[w]) {
					seen[w] = true;
					work.push_back({w, 0});
				}
			}
			return {start}; // not reached: a component with a cycle has one through every node of it
		}

	} // namespace

	ref<plan> compile(const snapshot& source, const registry& types, instance_store& store, const compile_options& options)
	{
		std::map<node_id, std::string> expansion_failures; // nodes that stay unexpanded, with the reason
		detail::expansion_origins      origins;
		ref<snapshot>   expanded  = detail::expand_subgraphs(source, types, options, expansion_failures, origins);
		const snapshot& snap      = expanded ? *expanded : source;
		auto&           instances = static_cast<detail::instance_store_impl&>(store);
		auto& nodes     = snap.nodes();
		// Instances are retired on the core's destruction queue.
		const core&             owner  = static_cast<const knurbs::detail::registry_impl&>(types).owner();
		ref<thread::task_queue> queue  = owner.destruction_queue();
		ref<log::logger>        logger = owner.logger();

		std::vector<node_info>             info(nodes.size());
		std::vector<ref<detail::instance_holder>> holders(nodes.size()); // of the nodes whose type is registered
		std::map<node_id, std::size_t>     index_of;
		std::map<pin_id, std::size_t>      owner_of;
		std::map<pin_id, bool>             pin_is_output;

		// Types, ports and instances.
		for (std::size_t i = 0; i < nodes.size(); ++i) {
			auto& rec = nodes[i];
			auto& ni  = info[i];
			ni.record = &rec;
			index_of.emplace(rec.id, i);
			for (auto& p : rec.pins) {
				owner_of.emplace(p.id, i);
				pin_is_output.emplace(p.id, p.output);
			}

			ref<type> t = rec.missing ? ref<type>() : types.find(rec.type_id);
			auto*     nt = dynamic_cast<node_type*>(t.get());
			if (!nt) {
				ni.reason = "missing node type " + rec.type_id + (rec.missing_reason.empty() ? std::string() : ": " + rec.missing_reason);
				continue;
			}
			ni.type = ref<node_type>::retain(nt);
			try {
				ni.flags = nt->flags();
				if ((ni.flags & node_flags::clock_root) == node_flags::clock_root) {
					auto r     = nt->clock_rate(*rec.settings);
					bool valid = false;
					if (r) {
						// Checked as tick_time() checks it; a period that does not fit a timestamp is not valid either.
						try {
							tick_time(*r, 1);
							valid = true;
						} catch (const error::exception&) {
						}
					}
					if (!valid) {
						throw error::invalid_argument("clock root without a valid rate");
					}
					ni.clock = *r;
				}
				auto ports = nt->ports(*rec.settings);
				for (auto& p : rec.pins) {
					const port_decl* d = find_port(ports, p.key, p.output);
					if (!p.output) {
						ni.inputs.push_back({p.id, p.key, d ? d->required : true});
					} else {
						std::string type;
						if (d) {
							type = detail::resolved_type(rec.bound_types, d->type).value_or(std::string());
						}
						ni.outputs.push_back({p.id, p.key, std::move(type)});
					}
				}
				holders[i] = instances.acquire(rec.id, rec.type_id, ni.type, *rec.settings, queue, logger);
			} catch (const std::exception& e) {
				ni.reason = "node type " + rec.type_id + " failed: " + e.what();
			} catch (...) {
				ni.reason = "node type " + rec.type_id + " failed";
			}
			// A repeat or template node that is still here could not be expanded, or (a template) was not found in the
			// library.
			if (auto failure = expansion_failures.find(rec.id); failure != expansion_failures.end()) {
				ni.reason = failure->second;
			} else if (ni.reason.empty() && rec.type_id == template_node_type_id) {
				auto use  = detail::read_template_use(*rec.settings);
				ni.reason = "missing template " + use.id + " " + std::to_string(use.version);
			}
		}

		// Wires as edges between nodes.
		std::vector<edge>                          edges;
		std::map<pin_id, std::vector<std::size_t>> producers; // input pin -> producing nodes
		for (auto& w : snap.wires()) {
			auto from = owner_of.find(w.from);
			auto to   = owner_of.find(w.to);
			if (from == owner_of.end() || to == owner_of.end()) {
				continue;
			}
			edges.push_back({from->second, to->second, w.from, w.to});
			producers[w.to].push_back(from->second);
		}

		// Cycles: edges out of nodes that break them don't count.
		auto breaks = [&](std::size_t n) { return (info[n].flags & node_flags::breaks_cycles) == node_flags::breaks_cycles; };
		std::vector<std::vector<std::size_t>> adj(nodes.size());
		for (auto& e : edges) {
			if (!breaks(e.from)) {
				adj[e.from].push_back(e.to);
			}
		}
		for (auto& a : adj) {
			std::ranges::sort(a);
			a.erase(std::unique(a.begin(), a.end()), a.end());
		}
		auto cycles = cyclic_components(adj);
		if (!cycles.empty()) {
			std::string msg = "graph: cycle through";
			for (auto n : cycle_in(adj, cycles.front())) {
				msg += ' ' + nodes[n].id.to_string();
			}
			throw error::invalid_argument(msg);
		}

		// Disabling: missing nodes, then required inputs that have no enabled producer, until nothing changes.
		auto disable_fixpoint = [&] {
			for (bool changed = true; changed;) {
			changed = false;
			for (std::size_t i = 0; i < nodes.size(); ++i) {
				if (!info[i].reason.empty()) {
					continue;
				}
				for (auto& in : info[i].inputs) {
					if (!in.required) {
						continue;
					}
					auto it = producers.find(in.pin);
					if (it == producers.end() || it->second.empty()) {
						info[i].reason = "required input " + in.key + " unconnected";
					} else if (std::ranges::all_of(it->second, [&](std::size_t p) { return !info[p].reason.empty(); })) {
						info[i].reason = "required input " + in.key + " fed by a disabled node";
					}
					if (!info[i].reason.empty()) {
						changed = true;
						break;
					}
				}
			}
		}
		};
		disable_fixpoint();

		// Order: Kahn's algorithm over the enabled nodes, the earliest node of the snapshot first.
		auto order_of = [&] {
			std::vector<std::size_t>              result;
			std::vector<std::size_t>              indegree(nodes.size(), 0);
			std::vector<std::vector<std::size_t>> out(nodes.size());
			for (auto& e : edges) {
				if (breaks(e.from) || !info[e.from].reason.empty() || !info[e.to].reason.empty()) {
					continue;
				}
				out[e.from].push_back(e.to);
				++indegree[e.to];
			}
			std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
			for (std::size_t i = 0; i < nodes.size(); ++i) {
				if (info[i].reason.empty() && indegree[i] == 0) {
					ready.push(i);
				}
			}
			while (!ready.empty()) {
				auto n = ready.top();
				ready.pop();
				result.push_back(n);
				for (auto m : out[n]) {
					if (--indegree[m] == 0) {
						ready.push(m);
					}
				}
			}
			return result;
		};

		// Formats: what each node reports is what its consumers are asked about. Disabling a node here goes through the
		// same fixpoint as above, so the nodes it feeds are skipped when their turn comes.
		std::map<pin_id, ref<format>> output_fmt;
		std::vector<format_mismatch>  mismatches;
		std::vector<std::pair<std::size_t, std::string>> warnings; // (node, message) of enabled nodes
		std::map<pin_id, pin_id>      producer_pin; // input pin -> the output pin wired to it
		for (auto& e : edges) {
			producer_pin.emplace(e.to_pin, e.from_pin);
		}
		// What a node that breaks cycles reported in the previous pass: the seed for a cycle through it.
		std::map<pin_id, ref<format>> seed_fmt;
		auto disable = [&](std::size_t n, std::string reason) {
			info[n].reason = std::move(reason);
			disable_fixpoint();
		};
		auto failed = [](const char* what, const std::exception* e) {
			return std::string(what) + " failed" + (e ? std::string(": ") + e->what() : std::string());
		};
		auto resolve_node = [&](std::size_t n) {
			if (!info[n].reason.empty()) {
				return;
			}
			ref<node_instance> inst = holders[n] ? holders[n]->instance : ref<node_instance>();
			if (!inst) {
				return;
			}
			format_map offered;
			for (auto& in : info[n].inputs) {
				auto from = producer_pin.find(in.pin);
				if (from == producer_pin.end()) {
					continue;
				}
				ref<format> fmt;
				if (auto f = output_fmt.find(from->second); f != output_fmt.end()) {
					fmt = f->second;
				} else if (auto seed = seed_fmt.find(from->second); seed != seed_fmt.end()) {
					fmt = seed->second; // only breakers have seeds
				}
				if (fmt) {
					offered.emplace(in.key, std::move(fmt));
				}
			}

			std::vector<format_mismatch> found;
			std::string                  error;
			std::string                  mismatch;
			const char*                  stage = "wanted_format";
			try {
				for (auto& [key, fmt] : offered) {
					ref<format> wanted = inst->wanted_format(key, fmt, *nodes[n].settings);
					if (wanted && !wanted->equals(*fmt)) {
						found.push_back({endpoint{nodes[n].id, key}, fmt, wanted});
					}
				}
				if (!found.empty()) {
					stage    = "describe";
					mismatch = "format mismatch on " + found.front().input.port + ": " + found.front().offered->describe()
						+ " vs " + found.front().wanted->describe();
				}
			} catch (const std::exception& e) {
				error = failed(stage, &e);
			} catch (...) {
				error = failed(stage, nullptr);
			}
			if (!error.empty()) {
				disable(n, std::move(error));
				return;
			}
			if (!found.empty()) {
				disable(n, std::move(mismatch));
				mismatches.insert(mismatches.end(), found.begin(), found.end());
				return;
			}

			format_map produced;
			try {
				// A core list node is told its inputs and its output type too, which give its list's length.
				if (auto* list = dynamic_cast<detail::list_node*>(inst.get())) {
					detail::list_resolve what;
					for (auto& in : info[n].inputs) {
						what.inputs.push_back(in.key);
					}
					if (auto o = std::ranges::find(info[n].outputs, std::string_view("out"), &output_info::key); o != info[n].outputs.end()) {
						what.out_type = o->type;
					}
					auto resolved = list->resolve(offered, what, *nodes[n].settings);
					produced      = std::move(resolved.formats);
					if (!resolved.warning.empty()) {
						warnings.emplace_back(n, std::move(resolved.warning));
					}
				} else {
					produced = inst->output_formats(offered, *nodes[n].settings);
				}
				for (auto& [key, fmt] : produced) {
					auto o = std::ranges::find(info[n].outputs, key, &output_info::key);
					if (o == info[n].outputs.end() || !fmt || o->type.empty() || fmt->type() == o->type) {
						continue;
					}
					error = "reported format of type " + std::string(fmt->type()) + " on a " + o->type + " port";
					break;
				}
			} catch (const std::exception& e) {
				error = failed("output_formats", &e);
			} catch (...) {
				error = failed("output_formats", nullptr);
			}
			if (!error.empty()) {
				disable(n, std::move(error));
				return;
			}
			for (auto& [key, fmt] : produced) {
				auto o = std::ranges::find(info[n].outputs, key, &output_info::key);
				if (o != info[n].outputs.end() && fmt) {
					output_fmt[o->pin] = fmt;
				}
			}
		};

		// One pass resolves every node once its producers have been resolved, the ones that break cycles included (a
		// consumer of a previous-frame node may come before that node's producers in the order), so no node is asked
		// with an input whose format is still to come. Only a cycle through a node that breaks it leaves nothing to
		// resolve: then the first waiting node in the order goes ahead with what the breakers of the cycle reported in
		// the previous pass (nothing in the first). Every pass starts over, so nothing of a pass with a guessed seed
		// stays: while seeds were used, passes repeat until the breakers report what they were seeded with (or a pass
		// per breaker, plus one, was made). run_pass returns whether it used a seed.
		std::vector<std::string> baseline;
		for (auto& ni : info) {
			baseline.push_back(ni.reason);
		}
		std::vector<std::vector<std::size_t>> producers_of(nodes.size());
		for (auto& e : edges) {
			producers_of[e.to].push_back(e.from);
		}
		auto run_pass = [&] {
			for (std::size_t i = 0; i < info.size(); ++i) {
				info[i].reason = baseline[i];
			}
			output_fmt.clear();
			mismatches.clear();
			warnings.clear();
			std::vector<bool>        resolved(nodes.size(), false);
			std::vector<std::size_t> pending = order_of();
			bool                     seeded  = false;
			auto                     ready   = [&](std::size_t n) {
				return std::ranges::all_of(producers_of[n], [&](std::size_t p) { return resolved[p] || !info[p].reason.empty(); });
			};
			while (!pending.empty()) {
				std::vector<std::size_t> waiting;
				bool                     progress = false;
				for (auto n : pending) {
					if (!info[n].reason.empty()) {
						continue;
					}
					if (!ready(n)) {
						waiting.push_back(n);
						continue;
					}
					resolve_node(n);
					resolved[n] = true;
					progress    = true;
				}
				if (!progress && !waiting.empty()) {
					resolve_node(waiting.front());
					resolved[waiting.front()] = true;
					waiting.erase(waiting.begin());
					seeded = true;
				}
				pending = std::move(waiting);
			}
			return seeded;
		};
		auto breaker_formats = [&] {
			std::map<pin_id, ref<format>> result;
			for (std::size_t i = 0; i < nodes.size(); ++i) {
				if (!breaks(i)) {
					continue;
				}
				for (auto& o : info[i].outputs) {
					if (auto f = output_fmt.find(o.pin); f != output_fmt.end()) {
						result.emplace(o.pin, f->second);
					}
				}
			}
			return result;
		};
		auto same_formats = [](const std::map<pin_id, ref<format>>& a, const std::map<pin_id, ref<format>>& b) {
			return std::ranges::equal(a, b, [](auto& x, auto& y) { return x.first == y.first && x.second->equals(*y.second); });
		};
		std::size_t extra_passes = 1;
		for (std::size_t i = 0; i < nodes.size(); ++i) {
			extra_passes += breaks(i) ? 1 : 0;
		}
		bool seeded = run_pass();
		for (std::size_t pass = 0; seeded && pass < extra_passes; ++pass) {
			// A breaker that reports nothing now (it was disabled with its cycle) keeps the seed that led there.
			auto next = seed_fmt;
			for (auto& [pin, fmt] : breaker_formats()) {
				next.insert_or_assign(pin, fmt);
			}
			if (same_formats(next, seed_fmt)) {
				break;
			}
			seed_fmt = std::move(next);
			seeded   = run_pass();
		}

		auto result      = make<detail::plan_impl>();
		result->revision = snap.revision();
		result->snap     = ref<snapshot>::retain(const_cast<snapshot*>(&snap));
		result->source   = ref<snapshot>::retain(const_cast<snapshot*>(&source));
		// What the plan reports is about the graph the user edits: a node inside a template or repeat group reports on
		// the node it was expanded from, and the outputs of that node resolve to the inner outputs that replaced them.
		for (auto& rec : source.nodes()) {
			for (auto& p : rec.pins) {
				if (auto by = origins.outputs.find(p.id); p.output && by != origins.outputs.end()) {
					if (auto inner = snap.endpoint_of(by->second)) {
						result->expanded_outputs.insert_or_assign({rec.id, p.key}, *inner);
					}
				}
			}
		}
		detail::diagnostics_builder disabled(origins);
		for (std::size_t i = 0; i < nodes.size(); ++i) {
			if (!info[i].reason.empty()) {
				disabled.add(nodes[i].id, nodes[i].type_id, info[i].reason);
				continue;
			}
			result->instances.emplace(nodes[i].id, holders[i]);
			if (breaks(i)) {
				result->breakers.insert(nodes[i].id);
			}
			for (auto& o : info[i].outputs) {
				if (auto f = output_fmt.find(o.pin); f != output_fmt.end()) {
					result->formats[{nodes[i].id, o.key}] = f->second;
				}
			}
		}
		for (auto& w : snap.wires()) {
			auto from = snap.endpoint_of(w.from);
			auto to   = snap.endpoint_of(w.to);
			if (!from || !to) {
				continue;
			}
			auto f = result->formats.find({from->node, from->port});
			result->wire_list.push_back({*from, *to, f != result->formats.end() ? f->second : ref<format>()});
		}
		result->disabled = std::move(disabled).finish();
		detail::diagnostics_builder warned(origins);
		std::ranges::stable_sort(warnings, {}, &std::pair<std::size_t, std::string>::first);
		for (auto& [n, message] : warnings) {
			if (info[n].reason.empty()) {
				warned.add(nodes[n].id, nodes[n].type_id, message);
			}
		}
		result->warnings = std::move(warned).finish();
		// A mismatch on an input that replaced an input of an expanded node is that node's (once per input), so that
		// insert_conversions puts the convert node on the user's wire. One between two inner nodes is not the graph's to
		// fix: the expanded node reports it (see disabled).
		std::set<pin_id> mapped_inputs;
		for (auto& m : mismatches) {
			auto& consumer = info[index_of.at(m.input.node)];
			auto  in       = std::ranges::find(consumer.inputs, m.input.port, &input_info::key);
			if (in != consumer.inputs.end()) {
				if (auto outer = origins.inputs.find(in->pin); outer != origins.inputs.end()) {
					auto e = source.endpoint_of(outer->second);
					if (e && mapped_inputs.insert(outer->second).second) {
						result->mismatch_list.push_back({*e, m.offered, m.wanted});
					}
					continue;
				}
			}
			if (!origins.nodes.contains(m.input.node)) {
				result->mismatch_list.push_back(std::move(m));
			}
		}
		result->origins = std::move(origins);
		for (auto n : order_of()) {
			result->order.push_back(nodes[n].id);
		}
		// Clock roots and their schedules.
		{
			const std::size_t n = nodes.size();
			auto              enabled = [&](std::size_t i) { return info[i].reason.empty(); };
			std::vector<std::vector<std::size_t>> producers_of(n); // enabled producers of each enabled node
			for (auto& e : edges) {
				if (enabled(e.from) && enabled(e.to)) {
					producers_of[e.to].push_back(e.from);
				}
			}
			auto by_id = [&](std::size_t a, std::size_t b) { return nodes[a].id < nodes[b].id; };

			std::vector<std::size_t> roots;
			for (std::size_t i = 0; i < n; ++i) {
				if (enabled(i) && (info[i].flags & node_flags::clock_root) == node_flags::clock_root) {
					roots.push_back(i);
				}
			}
			std::ranges::sort(roots, by_id);

			std::vector<std::size_t> rank(n, 0); // position in the plan order
			std::vector<std::size_t> topo;
			for (auto& id : result->order) {
				rank[index_of.at(id)] = topo.size();
				topo.push_back(index_of.at(id));
			}

			for (auto root : roots) {
				result->root_list.push_back({nodes[root].id, info[root].clock});

				// Main section: everything the root needs this tick; the inputs of a breaker are not needed.
				std::vector<bool>        in_main(n, false);
				std::vector<std::size_t> work{root};
				in_main[root] = true;
				while (!work.empty()) {
					auto v = work.back();
					work.pop_back();
					if (breaks(v)) {
						continue;
					}
					for (auto p : producers_of[v]) {
						if (!in_main[p]) {
							in_main[p] = true;
							work.push_back(p);
						}
					}
				}
				// Deferred section: what the inputs of the breakers of the main section need.
				std::vector<bool> in_deferred(n, false);
				for (std::size_t b = 0; b < n; ++b) {
					if (in_main[b] && breaks(b)) {
						for (auto p : producers_of[b]) {
							if (!in_main[p] && !in_deferred[p]) {
								in_deferred[p] = true;
								work.push_back(p);
							}
						}
					}
				}
				while (!work.empty()) {
					auto v = work.back();
					work.pop_back();
					for (auto p : producers_of[v]) {
						if (!in_main[p] && !in_deferred[p]) {
							in_deferred[p] = true;
							work.push_back(p);
						}
					}
				}

				detail::root_schedule sched;
				for (auto v : topo) {
					if (in_main[v]) {
						sched.nodes.push_back(nodes[v].id);
					}
				}
				sched.deferred = sched.nodes.size();
				for (auto v : topo) {
					if (in_deferred[v]) {
						sched.nodes.push_back(nodes[v].id);
					}
				}

				// Levels, per section: one past the deepest producer of the same section. What a breaker produces
				// comes from the previous tick, so the edges out of breakers don't count (as in the order).
				std::vector<std::size_t>              level(n, 0);
				std::vector<std::vector<std::size_t>> main_levels;
				std::vector<std::vector<std::size_t>> deferred_levels;
				for (auto v : topo) {
					if (!in_main[v] && !in_deferred[v]) {
						continue;
					}
					for (auto p : producers_of[v]) {
						if (breaks(p) || in_main[p] != in_main[v]) {
							continue;
						}
						level[v] = std::max(level[v], level[p] + 1);
					}
					auto& levels = in_main[v] ? main_levels : deferred_levels;
					if (levels.size() <= level[v]) {
						levels.resize(level[v] + 1);
					}
					levels[level[v]].push_back(v);
				}
				for (auto* levels : {&main_levels, &deferred_levels}) {
					for (auto& l : *levels) {
						std::ranges::sort(l, by_id);
						auto& group = sched.groups.emplace_back();
						for (auto v : l) {
							group.push_back(nodes[v].id);
						}
					}
				}
				result->schedules.emplace(nodes[root].id, std::move(sched));
			}
		}

		// Nodes that left the graph lose their instances in the store (the plans that run them still hold them).
		std::set<node_id> present;
		for (auto& rec : nodes) {
			present.insert(rec.id);
		}
		instances.retain_only(present);
		return result;
	}

	std::uint64_t plan::graph_revision() const noexcept
	{
		return static_cast<const detail::plan_impl*>(this)->revision;
	}

	const std::vector<diagnostic>& plan::disabled() const noexcept
	{
		return static_cast<const detail::plan_impl*>(this)->disabled;
	}

	const std::vector<diagnostic>& plan::warnings() const noexcept
	{
		return static_cast<const detail::plan_impl*>(this)->warnings;
	}

	std::vector<node_id> plan::order() const
	{
		return static_cast<const detail::plan_impl*>(this)->order;
	}

	std::vector<wire_info> plan::wires() const
	{
		return static_cast<const detail::plan_impl*>(this)->wire_list;
	}

	ref<format> plan::output_format(const endpoint& e) const
	{
		auto& impl    = *static_cast<const detail::plan_impl*>(this);
		auto  inner   = impl.inner_output(e);
		auto  it      = impl.formats.find({inner.node, inner.port});
		auto& formats = impl.formats;
		return it != formats.end() ? it->second : ref<format>();
	}

	std::vector<format_mismatch> plan::mismatches() const
	{
		return static_cast<const detail::plan_impl*>(this)->mismatch_list;
	}

	namespace {

		const detail::root_schedule& schedule_of(const plan& p, node_id root)
		{
			auto& all = static_cast<const detail::plan_impl&>(p).schedules;
			auto  it  = all.find(root);
			if (it == all.end()) {
				throw error::invalid_argument("plan: " + root.to_string() + " is not a clock root");
			}
			return it->second;
		}

	} // namespace

	std::vector<root_info> plan::roots() const
	{
		return static_cast<const detail::plan_impl*>(this)->root_list;
	}

	std::vector<node_id> plan::schedule(node_id root) const
	{
		return schedule_of(*this, root).nodes;
	}

	std::size_t plan::deferred_start(node_id root) const
	{
		return schedule_of(*this, root).deferred;
	}

	std::vector<std::vector<node_id>> plan::independent_groups(node_id root) const
	{
		return schedule_of(*this, root).groups;
	}

} // namespace knurbs::graph
