#pragma once

#include <cstddef>
#include <cstdint>

#include "knurbs/export.hpp"
#include "knurbs/graph/graph.hpp"
#include "knurbs/graph/node.hpp"
#include "knurbs/graph/plan.hpp"
#include "knurbs/graph/templates.hpp"
#include "knurbs/object.hpp"
#include "knurbs/ref.hpp"
#include "knurbs/registry.hpp"

namespace knurbs::graph {

	namespace detail {
		class instance_store_impl;
	}

	// The node instances of a graph, kept across compiles so that nodes keep their state when the graph is edited.
	// Shared by the compiler and the executor. Thread-safe.
	class KNURBS_API instance_store : public object {
		// Only created by create().
		instance_store() noexcept = default;
		friend class detail::instance_store_impl;

		public:
		static ref<instance_store> create();

		// The instance kept for `node`; empty when there is none.
		ref<node_instance> find(node_id node) const;
	};

	struct compile_options {
		std::uint32_t max_repeat_count = 64;
		std::size_t   max_steps        = 4096;
		// The settings of the nodes that expanding repeat groups and templates makes, as JSON, add up to at most this
		// many bytes (a nested repeat group's settings hold its whole inner graph, and every copy has them).
		std::size_t max_expanded_bytes = 64 * 1024 * 1024;
		// Where template nodes find their templates; without one, every template node is missing.
		ref<template_library> templates;
	};

	// Compiles `snap` into a plan. Instances are taken from `store` (and created in it for new nodes); the plan holds the
	// instances of its enabled nodes, and the store forgets the instances of nodes that are not in `snap` any more.
	// Whichever thread lets go of an instance last (for example by dropping the last reference to a plan), the instance
	// is released on the destruction queue of the core `types` belongs to, after a deactivate() if it is still
	// activated. An existing instance is never update()d here, since a running plan may be calling it: the plan carries
	// the settings, and the executor update()s the instance when a plan with other settings reaches it. Format
	// resolution passes the settings of `snap` to output_formats and wanted_format instead.
	//
	// Nodes whose type is missing, whose required input is unconnected or fed only by disabled nodes, or whose type
	// throws while being asked for its ports or instance, are disabled with a diagnostic; that propagates downstream
	// through required inputs. Instances are created for every node whose type is registered, enabled or not, since a
	// node that is disabled for its inputs may be enabled by the next edit.
	//
	// Formats are resolved along plan::order(): each enabled input is offered its producer's format, and a consumer
	// whose wanted_format differs is disabled (plan::mismatches, graph::insert_conversions). A throw from the
	// instance's wanted_format or output_formats disables the node, as does a format of another type than its port's.
	//
	// Repeat groups and template nodes are expanded first (see template_node_type_id), nested ones too, and
	// `max_steps` bounds the nodes of the result. A template node whose template is not in `options.templates` is
	// disabled with "missing template <id> <version>" and keeps its wires. A node that cannot be expanded is disabled
	// the same way, with the reason ("repeat: ..." or "template <id>: ..."): a repeat node with malformed settings or a
	// count outside 1 to `max_repeat_count`, a template that is malformed, of another domain, contains itself (the
	// message lists the template IDs of the cycle) or has a parameter whose value is of another type than the setting
	// it overrides, and an expansion past `max_steps` nodes or `max_expanded_bytes`.
	//
	// Throws error::invalid_argument for a cycle that no `breaks_cycles` node breaks (the message lists the IDs of the
	// nodes of the cycle, in order).
	KNURBS_API ref<plan> compile(const snapshot& snap, const registry& types, instance_store& store, const compile_options& options = {});

} // namespace knurbs::graph
