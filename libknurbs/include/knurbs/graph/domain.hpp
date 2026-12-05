#pragma once

#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

#include "knurbs/data.hpp"
#include "knurbs/export.hpp"
#include "knurbs/graph/types.hpp"
#include "knurbs/object.hpp"
#include "knurbs/ref.hpp"

namespace knurbs {
	class core;
}

namespace knurbs::graph {

	class domain;

	namespace detail {
		class domain_impl;
		class domain_registry_impl;

		// Freezes `d`: add_type throws from then on. Called when a graph is created on the domain.
		KNURBS_API void freeze(domain& d);
	} // namespace detail

	// Makes a node that converts between two formats of one port type (a converter node of the domain). Implemented
	// by the layer that owns the type.
	class KNURBS_API converter : public object {
		public:
		// The ID of the node type to insert.
		virtual std::string node_type_id() const = 0;
		// The settings of that node for converting `from` to `to`; empty when this pair can't be converted.
		virtual ref<data> settings(const format& from, const format& to) const = 0;
	};

	// A domain names the port types of one kind of graph (pipeline, shader, ...) and the classes they belong to.
	// Everything else about graphs is shared. Thread-safe.
	class KNURBS_API domain : public object {
		// Only created by create().
		domain() noexcept = default;
		friend class detail::domain_impl;

		public:
		// `id` must be a valid type ID (reverse-DNS), else error::invalid_argument.
		static ref<domain> create(std::string_view id);

		std::string_view id() const noexcept;

		// Adds a port type, and its list type list_type(type_id) (in the classes "list" and "any" only). Type IDs and
		// class names are valid keys (naming::is_valid_key), else error::invalid_argument; every type is also in the
		// class "any". A list type ("list.<element>") can't be added and the class "list" can't be given
		// (error::invalid_argument): list types are only made here, so there are no lists of lists. Throws
		// error::already_exists for a type that is already there, and error::unsupported once a graph uses the domain.
		void add_type(std::string_view type_id, std::initializer_list<std::string_view> classes = {});
		bool has_type(std::string_view type_id) const;
		// True when the type is in the class (every known type is in "any"); false for an unknown type.
		bool in_class(std::string_view type_id, std::string_view class_name) const;

		// The next four may be called after the domain is frozen.
		//
		// Registers the node type that converts `from_type` to `to_type` (a node with one input `in` of `from_type`
		// and one output `out` of `to_type`). Both types must be known (error::invalid_argument) and the node type ID
		// a valid type ID, and neither type a list type: lists are never bridged. Replaces an earlier bridge for the
		// pair.
		void                       set_bridge(std::string_view from_type, std::string_view to_type, std::string_view node_type_id);
		std::optional<std::string> bridge(std::string_view from, std::string_view to) const;
		// Sets the converter between formats of `type`, a known type. Replaces an earlier one.
		void         set_converter(std::string_view type, ref<converter> conv);
		ref<converter> converter_for(std::string_view type) const;
	};

	// The domains of a core. Owned by core (core::graph_domains()); it cannot be created or copied. Thread-safe.
	class KNURBS_API domain_registry {
		// Only created by core.
		domain_registry() noexcept = default;
		friend class detail::domain_registry_impl;

		public:
		domain_registry(const domain_registry&)            = delete;
		domain_registry& operator=(const domain_registry&) = delete;

		// Throws error::invalid_argument for an empty ref and error::already_exists for a duplicate ID.
		void add(ref<domain> d);
		// The domain with this ID; empty if there is none.
		ref<domain> find(std::string_view id) const;
	};

	// The pipeline domain, registered when the core is created: the types video-gpu and video-cpu (both in the class
	// "video"), audio, packets and control, and the list type of each (list.video-gpu, ...).
	KNURBS_API ref<domain> pipeline_domain(core& c);

} // namespace knurbs::graph
