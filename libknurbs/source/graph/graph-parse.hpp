#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/ref.hpp"
#include "knurbs/uuid.hpp"

// The one parser of the node/slot/pin/wire shape that graph files and the inner graphs of repeat nodes share.
namespace knurbs::graph::detail {

	// Throws error::invalid_argument("<what>: <why>").
	[[noreturn]] void bad(const std::string& what, const std::string& why);

	// The getters of data throw whatever data throws for a missing or wrongly typed key; these make it
	// error::invalid_argument with the place in the message.
	std::string read_string(const data& d, std::string_view key, const std::string& what);
	std::int64_t read_int(const data& d, std::string_view key, const std::string& what);
	bool         read_bool(const data& d, std::string_view key, const std::string& what);
	ref<data>    read_object(const data& d, std::string_view key, const std::string& what);
	// An absent array is an empty one.
	std::vector<ref<data>> read_array(const data& d, std::string_view key, const std::string& what);
	// A canonical UUID string that is not nil.
	uuid read_id(const data& d, std::string_view key, const std::string& what);

	// The two spellings of the shape:
	//   file:  node `type-version`; pins have `id`, `port` and, for the port of a slot, `slot`. A pin's direction is not
	//          written (it is `output` = false here, for the loader to settle).
	//   inner: node `version` and `bound` (type variable -> type ID); pins have `id`, `key` (the port key) and `output`.
	enum class graph_shape {
		file,
		inner,
	};

	// The nodes and wires of a graph, as records. Every ID of a node, slot and pin is valid and used once; every wire
	// names pins that exist (in the inner shape, an output and an input one). `missing` is never set: whether a type
	// is registered is for the caller to find out.
	struct parsed_graph {
		std::vector<node_record> nodes;
		std::vector<wire_record> wires;
	};

	// Throws error::invalid_argument for anything malformed.
	parsed_graph parse_graph(const data& graph, graph_shape shape);

} // namespace knurbs::graph::detail
