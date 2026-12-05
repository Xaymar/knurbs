#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/export.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/ref.hpp"

namespace knurbs {
	class core;
}

namespace knurbs::graph {

	// The version of the file format written by to_data. Files with a higher `format` are refused.
	inline constexpr std::int64_t file_format = 1;

	// An input or output a template exposes: `target` is a pin inside the graph.
	struct exposed_port {
		std::string name;
		std::string type;
		pin_id      target;
	};

	// A setting a template exposes: the key `key` of the settings of node `node`.
	struct exposed_parameter {
		std::string name;
		node_id     node;
		std::string key;
	};

	// What makes a graph file a template. A root graph has an empty `id` and nothing exposed.
	struct template_header {
		std::string                    id;
		std::string                    name;
		std::string                    author;
		std::uint32_t                  version = 0;
		std::vector<exposed_port>      inputs;
		std::vector<exposed_port>      outputs;
		std::vector<exposed_parameter> parameters;
	};

	// Writes `snap` as a graph file (see the design doc, "Templates"). Keys are written sorted, so equal graphs give equal
	// JSON. Every ID is written as it is; a missing node is written as it was loaded.
	KNURBS_API ref<data> to_data(const snapshot& snap, const template_header& header = {});

	// Reads a graph file into a new graph of the file's domain on `c`; every node, slot and pin keeps its ID, and a node
	// added afterwards gets a new one.
	//
	// A node whose type is not registered (or whose type-version is newer than the registered type's, or that throws while
	// being migrated) is kept as a missing node, with its type ID, type-version, settings, slots and pins as loaded and its
	// wires attached. For a type with a newer version() than the file's, node_type::migrate is called once with the
	// settings and the saved type-version. Ports the installed type no longer has lose their pins, and their wires.
	//
	// Throws error::invalid_argument for a malformed file (a missing or wrongly typed key, an ID that is invalid or used
	// twice, a wire or publication naming a pin that does not exist, a wire that does not agree with the port types, ...),
	// error::version_mismatch for a `format` newer than file_format and error::not_found for an unknown domain.
	KNURBS_API ref<graph> from_data(ref<core> c, const data& file);

	// Only the template header of a graph file. Throws like from_data for a malformed header.
	KNURBS_API template_header read_header(const data& file);

} // namespace knurbs::graph
