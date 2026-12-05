#include "knurbs/graph/compiler.hpp"

#include <algorithm>
#include <exception>
#include <functional>
#include <map>
#include <queue>
#include <string>
#include <utility>
#include <vector>

#include "knurbs/error.hpp"
#include "instance-store.hpp"
#include "plan-impl.hpp"

namespace knurbs::graph {

	namespace {

		struct input_info {
			pin_id      pin;
			std::string key;
			bool        required = true;
		};

		struct node_info {
			const node_record*      record = nullptr;
			ref<node_type>          type; // empty for a missing node
			node_flags              flags = node_flags::none;
			std::vector<input_info> inputs;
			std::string             reason; // non-empty once the node is disabled
		};

		struct edge {
			std::size_t from;
			std::size_t to;
			pin_id      to_pin;
		};

		const port_decl* find_input(const port_set& ports, std::string_view key)
		{
			auto ref = parse_port_key(ports, key);
			if (!ref) {
				return nullptr;
			}
			for (auto& g : ports.groups) {
				if (g.name != ref->group) {
					continue;
				}
				for (auto& p : g.inputs) {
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
						bool cyclic = comp.size() > 1 || std::ranges::contains(adj[v], v);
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
			const std::size_t        start = comp.front();
			std::vector<bool>        seen(adj.size(), false);
			std::vector<std::size_t> path;
			std::function<bool(std::size_t)> walk = [&](std::size_t v) {
				path.push_back(v);
				seen[v] = true;
				for (auto w : adj[v]) {
					if (!in_comp[w]) {
						continue;
					}
					if (w == start) {
						return true;
					}
					if (!seen[w] && walk(w)) {
						return true;
					}
				}
				path.pop_back();
				return false;
			};
			walk(start);
			return path;
		}

	} // namespace

	ref<plan> compile(const snapshot& snap, const registry& types, instance_store& store, const compile_options&)
	{
		auto& instances = static_cast<detail::instance_store_impl&>(store);
		auto& nodes     = snap.nodes();

		std::vector<node_info>             info(nodes.size());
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
				ni.reason = "missing node type " + rec.type_id;
				continue;
			}
			ni.type = ref<node_type>::retain(nt);
			try {
				ni.flags = nt->flags();
				auto ports = nt->ports(*rec.settings);
				for (auto& p : rec.pins) {
					if (!p.output) {
						const port_decl* d = find_input(ports, p.key);
						ni.inputs.push_back({p.id, p.key, d ? d->required : true});
					}
				}
				instances.acquire(rec.id, rec.type_id, ni.type, *rec.settings);
			} catch (const std::exception& e) {
				ni.reason = "node type " + rec.type_id + " failed: " + e.what();
			} catch (...) {
				ni.reason = "node type " + rec.type_id + " failed";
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
			edges.push_back({from->second, to->second, w.to});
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

		auto result      = make<detail::plan_impl>();
		result->revision = snap.revision();
		for (std::size_t i = 0; i < nodes.size(); ++i) {
			if (!info[i].reason.empty()) {
				result->disabled.push_back({nodes[i].id, info[i].reason});
			}
		}

		// Order: Kahn's algorithm over the enabled nodes, the earliest node of the snapshot first.
		std::vector<std::size_t>                     indegree(nodes.size(), 0);
		std::vector<std::vector<std::size_t>>        out(nodes.size());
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
			result->order.push_back(nodes[n].id);
			for (auto m : out[n]) {
				if (--indegree[m] == 0) {
					ready.push(m);
				}
			}
		}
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

	std::vector<node_id> plan::order() const
	{
		return static_cast<const detail::plan_impl*>(this)->order;
	}

} // namespace knurbs::graph
