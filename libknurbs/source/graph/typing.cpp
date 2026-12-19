#include "typing.hpp"

#include <algorithm>

#include "knurbs/error.hpp"

namespace knurbs::graph::detail {

	std::optional<std::string> resolved_type(const bound_map& bound, const type_expr& t)
	{
		std::string type = t.type;
		if (type.empty()) {
			auto it = t.variable.empty() ? bound.end() : bound.find(t.variable);
			if (it == bound.end()) {
				return std::nullopt;
			}
			type = it->second;
		}
		return t.list ? list_type(type) : type;
	}

	std::optional<std::string> resolved_type(const node_state& n, const type_expr& t)
	{
		return resolved_type(n.bound, t);
	}

	std::vector<std::string> variable_classes(const node_state& n, std::string_view variable)
	{
		std::vector<std::string> classes;
		auto collect = [&](const std::vector<port_decl>& decls) {
			for (const port_decl& p : decls) {
				if (p.type.variable == variable && !p.type.constraint.empty()
					&& std::ranges::find(classes, p.type.constraint) == classes.end()) {
					classes.push_back(p.type.constraint);
				}
			}
		};
		for (const port_group& g : n.ports.groups) {
			collect(g.inputs);
			collect(g.outputs);
		}
		return classes;
	}

	namespace {

		// True when a port of `n` is a list of `variable`.
		bool listed(const node_state& n, std::string_view variable)
		{
			for (const port_group& g : n.ports.groups) {
				for (const auto* decls : {&g.inputs, &g.outputs}) {
					if (std::ranges::any_of(*decls, [&](const port_decl& p) { return p.type.list && p.type.variable == variable; })) {
						return true;
					}
				}
			}
			return false;
		}

		binding bind_variable(const domain& d, const node_state& n, const std::string& variable, const std::string& type)
		{
			for (const std::string& c : variable_classes(n, variable)) {
				if (!d.in_class(type, c)) {
					throw error::invalid_argument(type + " is not " + c);
				}
			}
			if (list_element(type) && listed(n, variable)) {
				throw error::invalid_argument("a list of lists: " + type);
			}
			return binding{n.id, variable, type};
		}

		// Binds the variable of the port `t` of `n` so that the port has the type `type`: to its element for a list
		// port.
		binding bind_port(const domain& d, const node_state& n, const type_expr& t, const std::string& type)
		{
			if (!t.list) {
				return bind_variable(d, n, t.variable, type);
			}
			auto element = list_element(type);
			if (!element) {
				throw error::invalid_argument("type mismatch: " + type + " vs a list");
			}
			return bind_variable(d, n, t.variable, *element);
		}

		// A list type must be one the domain has: that rules out lists of lists.
		void check_list(const domain& d, const std::string& type)
		{
			if (list_element(type) && !d.has_type(type)) {
				throw error::invalid_argument("not a type: " + type);
			}
		}

	} // namespace

	unify_plan unify(const domain& d, const node_state& out_node, const type_expr& out_type, const node_state& in_node,
		const type_expr& in_type)
	{
		unify_plan plan;
		if (out_node.missing || in_node.missing) {
			return plan;
		}
		auto a = resolved_type(out_node, out_type);
		auto b = resolved_type(in_node, in_type);
		for (const auto* t : {&a, &b}) {
			if (*t) {
				check_list(d, **t);
			}
		}
		if (a && b) {
			if (*a != *b) {
				if (!list_element(*a) && !list_element(*b)) {
					plan.bridge = d.bridge(*a, *b);
				}
				if (!plan.bridge) {
					throw error::invalid_argument("type mismatch: " + *a + " vs " + *b);
				}
			}
		} else if (a) {
			plan.bindings.push_back(bind_port(d, in_node, in_type, *a));
		} else if (b) {
			plan.bindings.push_back(bind_port(d, out_node, out_type, *b));
		} else {
			throw error::invalid_argument("both ports have an unbound type variable: connect a typed port first");
		}
		return plan;
	}

	void apply(graph_state& g, const unify_plan& plan)
	{
		for (const binding& b : plan.bindings) {
			g.nodes.at(b.node).bound[b.variable] = b.type;
		}
	}

	void unbind_unused(node_state& n, const graph_state& g)
	{
		for (auto it = n.bound.begin(); it != n.bound.end();) {
			bool used = false;
			for (const auto& [id, p] : n.pins) {
				if (p.type.variable == it->first && g.has_wire(id)) {
					used = true;
					break;
				}
			}
			it = used ? std::next(it) : n.bound.erase(it);
		}
	}

} // namespace knurbs::graph::detail
