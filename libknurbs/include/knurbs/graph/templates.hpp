#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/export.hpp"
#include "knurbs/graph/file.hpp"
#include "knurbs/object.hpp"
#include "knurbs/ref.hpp"

namespace knurbs {
	class core;
}

namespace knurbs::graph {

	namespace detail {
		class template_library_impl;
	}

	// The type ID of the node that uses a template (domain-agnostic, like repeat). Its settings are `template-id`,
	// `template-version`, `template-signature` (of the version it was saved with), `template-ports` (an array of
	// objects with `name`, `direction` ("input" or "output") and `type`: the ports of that version) and one value per
	// exposed parameter, under the parameter's name. Its ports are the entries of `template-ports`.
	//
	// The compiler replaces the node with the inside of the template (see compile_options::templates): the newest
	// version with the saved signature, else exactly the saved version. When neither is in the library, the node is
	// disabled with "missing template <id> <version>" and keeps its wires.
	inline constexpr const char* template_node_type_id = "com.xaymar.knurbs.graph.template";

	// The canonical text of the interface a template exposes: the inputs, the outputs and the parameters, each sorted
	// by name and joined with `;`, the three lists joined with `|`. An input or output is `name:type`, a parameter is
	// its name: `in:video|out:video|radius`. Two versions of a template are compatible when their signatures are equal.
	KNURBS_API std::string signature(const template_header& header);

	// The settings of a new template node for the template `header`: the ID, version, signature and ports. Parameters
	// have no value (the template's own setting applies).
	KNURBS_API ref<data> template_node_settings(const template_header& header);
	// The same for the template file `file`, with the current value of every exposed parameter. Throws like
	// read_header.
	KNURBS_API ref<data> template_node_settings(const data& file);

	// The templates a frontend knows: bundled ones and those of the user's template folder. A template is a graph file
	// (see to_data) with a header that has an ID. Thread-safe.
	class KNURBS_API template_library : public object {
		// Only created by create().
		template_library() noexcept = default;
		friend class detail::template_library_impl;

		public:
		// Holds `c`'s logger, for the files that add_directory skips.
		static ref<template_library> create(ref<core> c);

		// Adds every file of `directory` whose name ends in `.knurbs-graph.json` (not looking into subfolders), in order
		// of name. A file that is not valid JSON, not a graph file or has no template ID is logged as a warning and
		// skipped. Throws error::not_found when `directory` is not a directory.
		void add_directory(const std::filesystem::path& directory);
		// Adds a copy of `file`; a template with the same ID and version is replaced (this is how a frontend installs
		// one). Throws error::invalid_argument for a file that is not a graph file (see read_header) or has no template
		// ID, and error::version_mismatch for a newer `format`.
		void add(ref<data> file);

		// The headers of every template, sorted by ID, then by version.
		std::vector<template_header> list() const;
		// The file of exactly this version; empty when there is none. The library's own: not to be changed.
		ref<data> find(std::string_view id, std::uint32_t version) const;
		// The file of the highest version of `id` whose signature is `signature`; empty when there is none.
		ref<data> newest_compatible(std::string_view id, std::string_view signature) const;
	};

	// A scene collection ready to share: `{ "graph": <graph file of snap>, "templates": [<template file>, ...] }`, with
	// copies of the template files of every template `snap` uses that is not one of `bundled_ids` (the IDs of the
	// templates that ship with the application), the ones those use too. A used template is the version a compile
	// would run (see template_node_type_id); one that is not in `library` is left out. Bundled templates are not looked
	// into.
	KNURBS_API ref<data> export_collection(const snapshot& snap, const template_library& library, const std::vector<std::string>& bundled_ids);

	// Adds copies of the `templates` of a collection to `library`, all or none, and never changes what is installed:
	// a template whose ID is one of `bundled_ids` is skipped (the application's own is used), and one with the ID and
	// version of an installed template is skipped when its content is the same. Throws, adding nothing, what
	// template_library::add throws for a file, what from_data throws for one whose graph does not load, and
	// error::already_exists for a template with the ID and version of an installed one (or of another one of the
	// collection) but other content. A newer version of an installed template is added, and graphs that use the
	// template take it when it is compatible (see template_node_type_id). The `graph` is for from_data.
	KNURBS_API void import_collection(const data& collection, template_library& library, const std::vector<std::string>& bundled_ids);

} // namespace knurbs::graph
