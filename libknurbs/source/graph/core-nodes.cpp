#include "core-nodes.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/error.hpp"
#include "knurbs/graph/node.hpp"
#include "domain-impl.hpp"
#include "subgraph.hpp"
#include "templates-impl.hpp"

namespace knurbs::graph::detail {

	namespace {

		// The slot of `key` when it is a key of the variadic group `group` ("<group>.<slot>"); empty for another key.
		std::optional<std::uint64_t> slot_of(std::string_view group, std::string_view key)
		{
			if (!key.starts_with(group) || key.size() <= group.size() + 1 || key[group.size()] != '.') {
				return std::nullopt;
			}
			key.remove_prefix(group.size() + 1);
			std::uint64_t slot = 0;
			auto [end, ec]     = std::from_chars(key.data(), key.data() + key.size(), slot);
			if (ec != std::errc() || end != key.data() + key.size()) {
				return std::nullopt;
			}
			return slot;
		}

		// The entries of `m` whose keys are keys of `group`, in slot order.
		template<class T>
		std::vector<T> in_slot_order(std::string_view group, const std::map<std::string, T, std::less<>>& m)
		{
			std::vector<std::pair<std::uint64_t, const T*>> found;
			for (auto& [key, v] : m) {
				if (auto slot = slot_of(group, key)) {
					found.emplace_back(*slot, &v);
				}
			}
			std::ranges::sort(found, {}, &std::pair<std::uint64_t, const T*>::first);
			std::vector<T> result;
			result.reserve(found.size());
			for (auto& [slot, v] : found) {
				result.push_back(*v);
			}
			return result;
		}

		// The slots of `group` among `keys`, sorted.
		std::vector<std::uint64_t> slots_of(std::string_view group, const std::vector<std::string>& keys)
		{
			std::vector<std::uint64_t> slots;
			for (auto& key : keys) {
				if (auto slot = slot_of(group, key)) {
					slots.push_back(*slot);
				}
			}
			std::ranges::sort(slots);
			return slots;
		}

		port_decl decl(std::string name, type_expr type)
		{
			return port_decl{std::move(name), std::move(type), true};
		}

		// A port of the element type t, and one of a list of t.
		type_expr element_t()
		{
			return type_expr{{}, "t", {}};
		}
		type_expr list_of_t()
		{
			return type_expr{{}, "t", {}, true};
		}

		// A node type of any domain in the category Lists.
		class list_node_type : public node_type {
			public:
			std::string_view domain() const noexcept override
			{
				return {};
			}
			std::string_view category() const noexcept override
			{
				return "Lists";
			}
		};

		// The position a get node with `settings` picks; throws error::invalid_argument for an unknown mode.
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
				throw error::invalid_argument("get: unknown mode " + mode);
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
					g.outputs.push_back(decl(p.name, list_type(p.type)));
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

		// Gathers the items of the slots of its group `items` (of type t) into `out`, a list of t, in slot order. The
		// list has an item per slot, the fallback value of an item included, so its length is known when the graph is
		// compiled. make-list is the one users add; collect is made by repeat expansion for the collected outputs.
		class gather_type final : public list_node_type {
			class instance final : public node_instance, public list_node {
				public:
				list_resolution resolve(const format_map& offered, const list_resolve& what, const data&) override
				{
					std::vector<ref<format>> items;
					for (auto slot : slots_of("items", what.inputs)) {
						auto f = offered.find("items." + std::to_string(slot));
						items.push_back(f != offered.end() ? f->second : ref<format>());
					}
					std::string type = what.out_type;
					if (type.empty()) {
						auto first = std::ranges::find_if(items, [](const ref<format>& f) { return static_cast<bool>(f); });
						if (first == items.end()) {
							return {};
						}
						type = list_type((*first)->type());
					}
					return {{{"out", list_format::create(std::move(type), std::move(items))}}, {}};
				}
				// Without the compiler's help, the items that report a format are all it knows of.
				format_map output_formats(const format_map& inputs, const data& settings) override
				{
					std::vector<std::string> keys;
					for (auto& [key, f] : inputs) {
						keys.push_back(key);
					}
					return resolve(inputs, {std::move(keys), {}}, settings).formats;
				}
				// Every slot's input is required, so each one is among the inputs (the list is as long as the slots
				// are, whatever the settings say).
				value_map process(process_context& ctx) override
				{
					return {{"out", value{value_list::create(in_slot_order("items", ctx.inputs())), {}}}};
				}
			};

			std::string_view id_;
			std::uint32_t    min_;
			bool             shrink_;

			public:
			gather_type(std::string_view id, std::uint32_t min, bool shrink) : id_(id), min_(min), shrink_(shrink) {}
			std::string_view id() const noexcept override
			{
				return id_;
			}
			port_set ports(const data&) const override
			{
				port_group items;
				items.name        = "items";
				items.count       = arity::variadic;
				items.min         = min_;
				items.auto_shrink = shrink_;
				items.inputs      = {decl("items", element_t())};
				port_group out;
				out.name    = "ports";
				out.count   = arity::single;
				out.outputs = {decl("out", list_of_t())};
				return {{items, out}};
			}
			ref<node_instance> create(const data&) const override
			{
				return make<instance>();
			}
		};

		// Picks one item out of `list` (a list of t) into `out` (t). The setting `index` (default 0) is used as it is in
		// the mode `absolute` (the default); `iteration` adds the iteration of the enclosing repeat group,
		// `reverse-iteration` counts back from its last one. An index outside the list gives the fallback value; the
		// compile warns about it when the list's length is known. The output has the format of the item picked.
		class get_type final : public list_node_type {
			class instance final : public node_instance, public list_node {
				std::int64_t at_ = 0;

				public:
				void update(const data& settings) override
				{
					at_ = index_position(settings);
				}
				list_resolution resolve(const format_map& offered, const list_resolve&, const data& settings) override
				{
					auto  it   = offered.find("list");
					auto* list = it != offered.end() ? dynamic_cast<const list_format*>(it->second.get()) : nullptr;
					auto  at   = index_position(settings);
					if (!list) {
						return {};
					}
					auto& items = list->items();
					if (at < 0 || static_cast<std::uint64_t>(at) >= items.size()) {
						return {{}, "get: index " + std::to_string(at) + " is out of range (the list has " + std::to_string(items.size()) + " items)"};
					}
					auto& item = items[static_cast<std::size_t>(at)];
					if (!item) {
						return {};
					}
					return {{{"out", item}}, {}};
				}
				format_map output_formats(const format_map& inputs, const data& settings) override
				{
					return resolve(inputs, {}, settings).formats;
				}
				value_map process(process_context& ctx) override
				{
					std::int64_t at   = at_;
					auto         it   = ctx.inputs().find("list");
					auto*        list = it != ctx.inputs().end() ? dynamic_cast<value_list*>(it->second.payload.get()) : nullptr;
					if (!list || at < 0 || static_cast<std::uint64_t>(at) >= list->size()) {
						return {{"out", value{}}};
					}
					return {{"out", list->at(static_cast<std::size_t>(at))}};
				}
			};

			public:
			std::string_view id() const noexcept override
			{
				return "com.xaymar.knurbs.graph.get";
			}
			port_set ports(const data&) const override
			{
				port_group g;
				g.name    = "ports";
				g.count   = arity::single;
				g.inputs  = {decl("list", list_of_t())};
				g.outputs = {decl("out", element_t())};
				return {{g}};
			}
			ref<node_instance> create(const data& settings) const override
			{
				auto inst = make<instance>();
				inst->update(settings);
				return inst;
			}
		};

		// The length of `list` (a list of t) as a control value on `out`: a data payload with the int `value`. Of the
		// pipeline domain, the one with the type control.
		class length_type final : public list_node_type {
			class instance final : public node_instance {
				public:
				format_map output_formats(const format_map&, const data&) override
				{
					return {};
				}
				value_map process(process_context& ctx) override
				{
					auto  it   = ctx.inputs().find("list");
					auto* list = it != ctx.inputs().end() ? dynamic_cast<value_list*>(it->second.payload.get()) : nullptr;
					auto  out  = data::create();
					out->set_int("value", list ? static_cast<std::int64_t>(list->size()) : 0);
					return {{"out", value{std::move(out), {}}}};
				}
			};

			public:
			std::string_view id() const noexcept override
			{
				return "com.xaymar.knurbs.graph.length";
			}
			std::string_view domain() const noexcept override
			{
				return pipeline_domain_id;
			}
			port_set ports(const data&) const override
			{
				port_group g;
				g.name    = "ports";
				g.count   = arity::single;
				g.inputs  = {decl("list", list_of_t())};
				g.outputs = {decl("out", type_expr{"control", {}, {}})};
				return {{g}};
			}
			ref<node_instance> create(const data&) const override
			{
				return make<instance>();
			}
		};

		// Joins the lists of the slots of its group `lists` (each a list of t) into `out`, in slot order. A list input
		// with the fallback value adds as many fallback items as the compile counted for it (the executor gives the
		// fallback value the format of its wire), so the items behind it keep their positions.
		class concat_type final : public list_node_type {
			class instance final : public node_instance, public list_node {
				public:
				// Known when every input's length is.
				list_resolution resolve(const format_map& offered, const list_resolve& what, const data&) override
				{
					std::vector<ref<format>> items;
					std::string              type = what.out_type;
					for (auto slot : slots_of("lists", what.inputs)) {
						auto  f    = offered.find("lists." + std::to_string(slot));
						auto* list = f != offered.end() ? dynamic_cast<const list_format*>(f->second.get()) : nullptr;
						if (!list) {
							return {};
						}
						items.insert(items.end(), list->items().begin(), list->items().end());
						if (type.empty()) {
							type = std::string(list->type());
						}
					}
					if (type.empty()) {
						return {};
					}
					return {{{"out", list_format::create(std::move(type), std::move(items))}}, {}};
				}
				format_map output_formats(const format_map& inputs, const data& settings) override
				{
					std::vector<std::string> keys;
					for (auto& [key, f] : inputs) {
						keys.push_back(key);
					}
					return resolve(inputs, {std::move(keys), {}}, settings).formats;
				}
				value_map process(process_context& ctx) override
				{
					std::vector<value> items;
					for (auto& v : in_slot_order("lists", ctx.inputs())) {
						if (auto* list = dynamic_cast<value_list*>(v.payload.get())) {
							for (std::size_t i = 0; i < list->size(); ++i) {
								items.push_back(list->at(i));
							}
						} else if (auto* known = dynamic_cast<const list_format*>(v.fmt.get())) {
							// The fallback value stands for the list the compile counted: as many fallback items.
							items.resize(items.size() + known->items().size());
						}
					}
					return {{"out", value{value_list::create(std::move(items)), {}}}};
				}
			};

			public:
			std::string_view id() const noexcept override
			{
				return "com.xaymar.knurbs.graph.concat";
			}
			port_set ports(const data&) const override
			{
				port_group lists;
				lists.name        = "lists";
				lists.count       = arity::variadic;
				lists.auto_shrink = true;
				lists.inputs      = {decl("lists", list_of_t())};
				port_group out;
				out.name    = "ports";
				out.count   = arity::single;
				out.outputs = {decl("out", list_of_t())};
				return {{lists, out}};
			}
			ref<node_instance> create(const data&) const override
			{
				return make<instance>();
			}
		};

	} // namespace

	void register_core_node_types(registry& r)
	{
		r.add(make<previous_frame_type>());
		r.add(make<repeat_type>());
		r.add(make<template_type>());
		r.add(make<gather_type>(collect_type_id, 1, false));
		r.add(make<gather_type>("com.xaymar.knurbs.graph.make-list", 0, true));
		r.add(make<get_type>());
		r.add(make<length_type>());
		r.add(make<concat_type>());
	}

} // namespace knurbs::graph::detail
