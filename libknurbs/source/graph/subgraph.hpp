#pragma once

#include <cstddef>
#include <map>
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

	// Everything that expanding one node (a repeat group, a template) into other nodes changes.
	struct expansion {
		std::vector<node_record>              nodes;
		std::vector<wire_record>              wires;
		std::map<pin_id, pin_id>              outputs; // an output pin of the expanded node -> the pin that replaces it
		std::map<pin_id, std::vector<pin_id>> inputs;  // an input pin of the expanded node -> the pins that replace it
		std::size_t                           bytes = 0; // the settings of `nodes` as JSON (see max_expanded_bytes)
	};

	// The nodes, wires and publications of a graph, as the expansion edits them.
	struct graph_parts {
		std::vector<node_record>      nodes;
		std::vector<wire_record>      wires;
		std::vector<published_record> published;
	};

	// Replaces the node `g.nodes[index]` with `e.nodes`, in its place. Its wires and publications move onto the pins
	// that `e` maps its pins to; those of its pins that `e` does not map lose theirs.
	void inline_expansion(graph_parts& g, std::size_t index, expansion e);

	// The snapshot of `parts`, with the domain and revision of `like`.
	ref<snapshot> make_snapshot(const snapshot& like, graph_parts parts);

	// Where the nodes and pins of an expanded snapshot came from in the snapshot that was expanded (the graph the user
	// edits). Only what replaced something of that snapshot is listed; nested expansions are followed through.
	struct expansion_origins {
		std::map<node_id, node_id> nodes;   // a node of the expansion -> the node of the snapshot it was expanded from
		std::map<pin_id, pin_id>   outputs; // an output pin of the snapshot -> the pin that replaces it
		std::map<pin_id, pin_id>   inputs;  // a pin that replaces an input pin of the snapshot -> that input pin
	};

	// Unrolls every repeat node of `snap` (see the node type `com.xaymar.knurbs.graph.repeat`) into copies of its
	// subgraph, and replaces every template node (see template_node_type_id) that `options.templates` can resolve with
	// the inside of its template, until neither is left (a template may hold repeat groups, and a repeat group's
	// subgraph may use templates). Returns the snapshot of the result; empty when nothing was expanded. A template
	// node that cannot be resolved stays.
	//
	// A node that cannot be expanded stays too, and `failed` gets the reason for it ("repeat: ..." or
	// "template <id>: ..."): a repeat node with malformed settings or a count outside 1 to `options.max_repeat_count`,
	// a template that is malformed, of another domain, contains itself (the message lists the template IDs of the
	// cycle) or has a parameter of the wrong type, and an expansion past `options.max_steps` nodes or
	// `options.max_expanded_bytes`. `origins` gets where the expansion's nodes and pins came from.
	ref<snapshot> expand_subgraphs(const snapshot& snap, const registry& types, const compile_options& options, std::map<node_id, std::string>& failed,
		expansion_origins& origins);

} // namespace knurbs::graph::detail
