#include "core-nodes.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/node.hpp"
#include "subgraph.hpp"
#include "templates-impl.hpp"

namespace knurbs::graph::detail {

	namespace {

		// The slot of the key of an item of a collect node ("items.<slot>"); empty for another key.
		std::optional<std::uint64_t> item_slot(std::string_view key)
		{
			if (!key.starts_with("items.")) {
				return std::nullopt;
			}
			key.remove_prefix(6);
			std::uint64_t slot = 0;
			auto [end, ec]     = std::from_chars(key.data(), key.data() + key.size(), slot);
			if (ec != std::errc() || end != key.data() + key.size()) {
				return std::nullopt;
			}
			return slot;
		}

		// The position an index node with `settings` picks; throws error::invalid_argument for an unknown mode.
		std::int64_t index_position(const data& settings)
		{
			std::int64_t index     = settings.has("index") ? settings.get_int("index") : 0;
			std::string  mode      = settings.has("mode") ? settings.get_string("mode") : "absolute";
			std::int64_t iteration = settings.has("repeat-iteration") ? settings.get_int("repeat-iteration") : 0;
			std::int64_t count     = settings.has("repeat-count") ? settings.get_int("repeat-count") : 1;
			if (mode == "iteration") {
				return index + iteration;
			}
			if (mode == "reverse-iteration") {
				return index + count - 1 - iteration;
			}
			if (mode != "absolute") {
				throw error::invalid_argument("index: unknown mode " + mode);
			}
			return index;
		}

		// Holds the value of its input from the previous frame (the executor gives it that meaning), which is what
		// lets a graph have a cycle. One input `in` and one output `out` of the type in the setting `type`.
		class previous_frame_type final : public node_type {
			class instance final : public node_instance {
				public:
				format_map output_formats(const format_map& inputs, const data&) override
				{
					auto it = inputs.find("in");
					if (it == inputs.end()) {
						return {};
					}
					return {{"out", it->second}};
				}
				// The executor gives a node that breaks cycles its inputs as they were at their latest evaluation before
				// this tick (none on the first tick), so passing `in` on outputs the previous frame.
				value_map process(process_context& ctx) override
				{
					auto it = ctx.inputs().find("in");
					if (it == ctx.inputs().end()) {
						return {};
					}
					return {{"out", it->second}};
				}
			};

			public:
			std::string_view id() const noexcept override
			{
				return "com.xaymar.knurbs.graph.previous-frame";
			}
			std::string_view domain() const noexcept override
			{
				return {};
			}
			std::string_view category() const noexcept override
			{
				return "Flow";
			}
			node_flags flags() const noexcept override
			{
				return node_flags::breaks_cycles;
			}
			port_set ports(const data& settings) const override
			{
				std::string type = settings.has("type") ? settings.get_string("type") : std::string();
				port_group  g;
				g.name    = "ports";
				g.count   = arity::single;
				g.inputs  = {port_decl{"in", type_expr{type, {}, {}}, true}};
				g.outputs = {port_decl{"out", type_expr{type, {}, {}}, true}};
				return {{g}};
			}
			ref<node_instance> create(const data&) const override
			{
				return make<instance>();
			}
		};

		// A repeat group: its settings hold a subgraph that the compiler unrolls into `count` copies (see
		// expand_subgraphs), so the node itself never runs. Its ports are the entries of the settings `inputs`, `outputs`,
		// `carried` and `collect`.
		class repeat_type final : public node_type {
			class instance final : public node_instance {
				public:
				format_map output_formats(const format_map&, const data&) override
				{
					return {};
				}
				value_map process(process_context&) override
				{
					return {};
				}
			};

			public:
			std::string_view id() const noexcept override
			{
				return repeat_type_id;
			}
			std::string_view domain() const noexcept override
			{
				return {};
			}
			std::string_view category() const noexcept override
			{
				return "Flow";
			}
			port_set ports(const data& settings) const override
			{
				repeat_spec spec = parse_repeat_ports(settings);
				port_group  g;
				g.name  = "ports";
				g.count = arity::single;
				auto decl = [](const std::string& name, const std::string& type) { return port_decl{name, type_expr{type, {}, {}}, true}; };
				for (auto& p : spec.inputs) {
					g.inputs.push_back(decl(p.name, p.type));
				}
				for (auto& c : spec.carried) {
					g.inputs.push_back(decl(c.name, c.type));
				}
				for (auto& p : spec.outputs) {
					g.outputs.push_back(decl(p.name, p.type));
				}
				for (auto& c : spec.carried) {
					g.outputs.push_back(decl(c.name, c.type));
				}
				for (auto& p : spec.collect) {
					g.outputs.push_back(decl(p.name, "video-list"));
				}
				return {{g}};
			}
			ref<node_instance> create(const data&) const override
			{
				return make<instance>();
			}
		};

		// A use of a template: the compiler replaces it with the inside of the template (see expand_subgraphs), so the node
		// itself never runs, except as a disabled one when the template is not installed. Its ports are the entries of the
		// setting `template-ports`.
		class template_type final : public node_type {
			class instance final : public node_instance {
				public:
				format_map output_formats(const format_map&, const data&) override
				{
					return {};
				}
				value_map process(process_context&) override
				{
					return {};
				}
			};

			public:
			std::string_view id() const noexcept override
			{
				return template_node_type_id;
			}
			std::string_view domain() const noexcept override
			{
				return {};
			}
			std::string_view category() const noexcept override
			{
				return "Flow";
			}
			port_set ports(const data& settings) const override
			{
				port_group g;
				g.name  = "ports";
				g.count = arity::single;
				for (auto& p : read_template_ports(settings)) {
					(p.output ? g.outputs : g.inputs).push_back(port_decl{p.name, type_expr{p.type, {}, {}}, true});
				}
				return {{g}};
			}
			ref<node_instance> create(const data&) const override
			{
				return make<instance>();
			}
		};

		// Gathers the items of the slots of its group `items` into a list, in slot order. Made by repeat expansion for
		// the collected outputs; the setting `type` is the type of the items.
		class collect_type final : public node_type {
			class instance final : public node_instance {
				public:
				// The list format of the items' formats, in slot order (an item without one has none).
				format_map output_formats(const format_map& inputs, const data&) override
				{
					std::vector<std::pair<std::uint64_t, ref<format>>> found;
					for (auto& [key, f] : inputs) {
						if (auto slot = item_slot(key)) {
							found.emplace_back(*slot, f);
						}
					}
					if (found.empty()) {
						return {};
					}
					std::ranges::sort(found, {}, &std::pair<std::uint64_t, ref<format>>::first);
					std::vector<ref<format>> items;
					for (auto& [slot, f] : found) {
						items.push_back(f);
					}
					return {{"out", list_format::create("video-list", std::move(items))}};
				}
				// One item per slot: every slot's input is required, so each one is among the inputs (the list is as
				// long as the slots are, whatever the settings say).
				value_map process(process_context& ctx) override
				{
					std::vector<std::pair<std::uint64_t, value>> found;
					for (auto& [key, v] : ctx.inputs()) {
						if (auto slot = item_slot(key)) {
							found.emplace_back(*slot, v);
						}
					}
					std::ranges::sort(found, {}, &std::pair<std::uint64_t, value>::first);
					std::vector<value> items;
					items.reserve(found.size());
					for (auto& [slot, v] : found) {
						items.push_back(std::move(v));
					}
					return {{"out", value{value_list::create(std::move(items)), {}}}};
				}
			};

			public:
			std::string_view id() const noexcept override
			{
				return collect_type_id;
			}
			std::string_view domain() const noexcept override
			{
				return {};
			}
			std::string_view category() const noexcept override
			{
				return "Flow";
			}
			port_set ports(const data& settings) const override
			{
				std::string type = settings.has("type") ? settings.get_string("type") : std::string();
				port_group  items;
				items.name   = "items";
				items.count  = arity::variadic;
				items.min    = 1;
				items.inputs = {port_decl{"items", type_expr{type, {}, {}}, true}};
				port_group out;
				out.name    = "ports";
				out.count   = arity::single;
				out.outputs = {port_decl{"out", type_expr{"video-list", {}, {}}, true}};
				return {{items, out}};
			}
			ref<node_instance> create(const data&) const override
			{
				return make<instance>();
			}
		};

		// Picks one frame out of a list. `absolute` uses `index` as it is, `iteration` adds the iteration of the
		// enclosing repeat group, `reverse-iteration` counts back from its last one. An index outside the list gives the
		// fallback value. The output is of the class video (bound by its wire), and has the format of the item picked.
		class index_type final : public node_type {
			class instance final : public node_instance {
				std::int64_t at_ = 0;

				public:
				void update(const data& settings) override
				{
					at_ = index_position(settings);
				}
				format_map output_formats(const format_map& inputs, const data& settings) override
				{
					auto it   = inputs.find("list");
					auto* list = it != inputs.end() ? dynamic_cast<const list_format*>(it->second.get()) : nullptr;
					auto  at   = index_position(settings);
					if (!list || at < 0 || static_cast<std::uint64_t>(at) >= list->items().size() || !list->items()[static_cast<std::size_t>(at)]) {
						return {};
					}
					return {{"out", list->items()[static_cast<std::size_t>(at)]}};
				}
				value_map process(process_context& ctx) override
				{
					std::int64_t at = at_;
					auto it = ctx.inputs().find("list");
					auto* list = it != ctx.inputs().end() ? dynamic_cast<value_list*>(it->second.payload.get()) : nullptr;
					if (!list || at < 0 || static_cast<std::uint64_t>(at) >= list->size()) {
						return {{"out", value{}}};
					}
					return {{"out", list->at(static_cast<std::size_t>(at))}};
				}
			};

			public:
			std::string_view id() const noexcept override
			{
				return "com.xaymar.knurbs.graph.index";
			}
			std::string_view domain() const noexcept override
			{
				return "com.xaymar.knurbs.graph.pipeline";
			}
			std::string_view category() const noexcept override
			{
				return "Flow";
			}
			port_set ports(const data&) const override
			{
				port_group g;
				g.name    = "ports";
				g.count   = arity::single;
				g.inputs  = {port_decl{"list", type_expr{"video-list", {}, {}}, true}};
				g.outputs = {port_decl{"out", type_expr{{}, "t", "video"}, true}};
				return {{g}};
			}
			ref<node_instance> create(const data& settings) const override
			{
				auto inst = make<instance>();
				inst->update(settings);
				return inst;
			}
		};

	} // namespace

	void register_core_node_types(registry& r)
	{
		r.add(make<previous_frame_type>());
		r.add(make<repeat_type>());
		r.add(make<template_type>());
		r.add(make<collect_type>());
		r.add(make<index_type>());
	}

} // namespace knurbs::graph::detail
