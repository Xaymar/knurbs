#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/graph/file.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/templates.hpp"
#include "knurbs/ref.hpp"

namespace knurbs::graph::detail {

	// An entry of the setting `template-ports` of a template node.
	struct template_port {
		std::string name;
		bool        output;
		std::string type;

		bool operator==(const template_port&) const = default;
	};

	// The ports in the settings of a template node; none when the setting is missing. Throws error::invalid_argument for
	// an entry that is malformed.
	std::vector<template_port> read_template_ports(const data& settings);

	// What a template node says about the template it uses. Missing settings read as empty.
	struct template_use {
		std::string   id;
		std::uint32_t version = 0;
		std::string   signature;
	};
	template_use read_template_use(const data& settings);

	// The template a node with `settings` uses: the newest version with the signature it was saved with (when its ports
	// are those the node has), else exactly the version it was saved with. Empty when neither is in `library` (or
	// `library` is empty).
	struct resolved_template {
		ref<data>       file;
		template_header header;
	};
	resolved_template resolve_template(const template_library* library, const data& settings);

	// The type of a value of a settings tree.
	enum class value_kind : std::uint8_t {
		none, // no value
		boolean,
		integer,
		real,
		string,
		object,
		array,
	};
	value_kind value_kind_of(const data& d, std::string_view key);
	// "a bool", "an integer", ... for messages.
	std::string describe_kind(value_kind kind);

	// Copies the value of `from_key` of `from` (of whatever type) to `to_key` of `to`; false when `from` has none.
	bool copy_value(const data& from, std::string_view from_key, data& to, std::string_view to_key);

	// The graph of a template file, loaded like any graph file on the core of `library`. Throws like from_data.
	ref<graph> open_template(const template_library& library, const data& file);

} // namespace knurbs::graph::detail
