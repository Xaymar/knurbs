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

	// The canonical text of the interface a template exposes: the inputs, the outputs and the parameters, each sorted
	// by name and joined with `;`, the three lists joined with `|`. An input or output is `name:type`, a parameter is
	// its name: `in:video|out:video|radius`. Two versions of a template are compatible when their signatures are equal.
	KNURBS_API std::string signature(const template_header& header);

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
		// Adds `file`; a template with the same ID and version is replaced. Throws error::invalid_argument for a file
		// that is not a graph file (see read_header) or has no template ID, and error::version_mismatch for a newer
		// `format`.
		void add(ref<data> file);

		// The headers of every template, sorted by ID, then by version.
		std::vector<template_header> list() const;
		// The file of exactly this version; empty when there is none.
		ref<data> find(std::string_view id, std::uint32_t version) const;
		// The file of the highest version of `id` whose signature is `signature`; empty when there is none.
		ref<data> newest_compatible(std::string_view id, std::string_view signature) const;
	};

} // namespace knurbs::graph
