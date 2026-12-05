#include "typing.hpp"

#include <algorithm>

#include "knurbs/error.hpp"

namespace knurbs::graph::detail {

	std::optional<std::string> resolved_type(const node_state& n, const type_expr& t)
	{
		if (!t.type.empty()) {
			return t.type;
		}
		if (t.variable.empty()) {
			return std::nullopt;
		}
		auto it = n.bound.find(t.variable);
		if (it == n.bound.end()) {
			return std::nullopt;
		}
		return it->second;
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

		binding bind_variable(const domain& d, const node_state& n, const std::string& variable, const std::string& type)
		{
			for (const std::string& c : variable_classes(n, variable)) {
				if (!d.in_class(type, c)) {
					throw error::invalid_argument(type + " is not " + c);
				}
			}
			return binding{n.id, variable, type};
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
		if (a && b) {
			if (*a != *b) {
				plan.bridge = d.bridge(*a, *b);
				if (!plan.bridge) {
					throw error::invalid_argument("type mismatch: " + *a + " vs " + *b);
				}
			}
		} else if (a) {
			plan.bindings.push_back(bind_variable(d, in_node, in_type.variable, *a));
		} else if (b) {
			plan.bindings.push_back(bind_variable(d, out_node, out_type.variable, *b));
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
