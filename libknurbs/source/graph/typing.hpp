#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "graph-impl.hpp"

// Type variables: unification on connect, unbinding once no wire uses a variable.
namespace knurbs::graph::detail {

	using bound_map = std::map<std::string, std::string, std::less<>>;

	// The fixed type, the bound type of the variable, or empty while the variable is unbound (and for the ports of a
	// missing node); for a list port (type_expr::list) the list type of that.
	std::optional<std::string> resolved_type(const bound_map& bound, const type_expr& t);
	std::optional<std::string> resolved_type(const node_state& n, const type_expr& t);

	// The classes a variable of `n` must stay within: the constraints of every port that uses it.
	std::vector<std::string> variable_classes(const node_state& n, std::string_view variable);

	struct binding {
		node_id     node;
		std::string variable;
		std::string type;
	};

	struct unify_plan {
		std::vector<binding>       bindings;
		std::optional<std::string> bridge; // the node type ID of the bridge to insert
	};

	// Checks a wire from a port of `out_type` on `out_node` to one of `in_type` on `in_node`, without changing
	// anything. Throws error::invalid_argument for a mismatch without a bridge (lists are never bridged), a type
	// outside a variable's class, a list type the domain does not have (a list of lists), a list bound to a variable
	// that a list port of its node uses, or two unbound variables.
	unify_plan unify(const domain& d, const node_state& out_node, const type_expr& out_type, const node_state& in_node,
		const type_expr& in_type);

	void apply(graph_state& g, const unify_plan& plan);

	// Unbinds the variables of `n` that no wired port uses any more.
	void unbind_unused(node_state& n, const graph_state& g);

} // namespace knurbs::graph::detail
