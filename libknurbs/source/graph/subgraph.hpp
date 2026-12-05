#pragma once

#include <string>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/ref.hpp"
#include "knurbs/registry.hpp"

namespace knurbs::graph::detail {

	inline constexpr const char* repeat_type_id  = "com.xaymar.knurbs.graph.repeat";
	inline constexpr const char* collect_type_id = "com.xaymar.knurbs.graph.collect";

	// A graph held as data, in the shape of the graph files (see graph-parse.hpp, graph_shape::inner): `nodes` (objects
	// with `id`, `type`, `version`, `settings`, `bound` (type variable -> type ID), `slots` (objects with `id`, `group`,
	// `settings`) and `pins` (objects with `id`, `key`, `output`)) and `wires` (objects with `from` and `to`, both pin
	// IDs). IDs are canonical UUID strings.
	struct subgraph {
		std::vector<node_record> nodes;
		std::vector<wire_record> wires;
	};

	// Throws error::invalid_argument for anything malformed: a missing or wrongly typed key, an invalid or repeated ID, or
	// a wire to a pin that no node has.
	subgraph parse_subgraph(const data& graph);

	// An entry of the settings `inputs`, `outputs` or `collect` of a repeat node.
	struct repeat_port {
		std::string name;
		pin_id      pin; // the pin inside the subgraph
		std::string type;
	};

	// An entry of the settings `carried`.
	struct repeat_carried {
		std::string name;
		pin_id      input_pin;  // an input pin inside the subgraph
		pin_id      output_pin; // an output pin inside the subgraph
		std::string type;
	};

	struct repeat_spec {
		std::vector<repeat_port>    inputs;
		std::vector<repeat_port>    outputs;
		std::vector<repeat_carried> carried;
		std::vector<repeat_port>    collect;
	};

	// The ports of a repeat node's settings; the arrays may be missing. Throws error::invalid_argument.
	repeat_spec parse_repeat_ports(const data& settings);

	// Unrolls every repeat node of `snap` (see the node type `com.xaymar.knurbs.graph.repeat`) into copies of its
	// subgraph, and returns the snapshot of the result; empty when `snap` has no repeat node. Throws
	// error::invalid_argument for a repeat node with malformed settings, a count outside 1 to
	// `options.max_repeat_count`, or when the nodes of the result would exceed `options.max_steps`; the message names
	// the repeat node.
	ref<snapshot> expand_subgraphs(const snapshot& snap, const registry& types, const compile_options& options);

} // namespace knurbs::graph::detail
