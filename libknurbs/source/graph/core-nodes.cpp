#include "core-nodes.hpp"

#include <string>
#include <string_view>

#include "knurbs/data.hpp"
#include "knurbs/graph/node.hpp"

namespace knurbs::graph::detail {

	namespace {

		// Holds the value of its input from the previous frame (the executor gives it that meaning), which is what
		// lets a graph have a cycle. One input `in` and one output `out` of the type in the setting `type`.
		class previous_frame_type final : public node_type {
			class instance final : public node_instance {
				public:
				format_map output_formats(const format_map& inputs) override
				{
					auto it = inputs.find("in");
					if (it == inputs.end()) {
						return {};
					}
					return {{"out", it->second}};
				}
				value_map process(process_context&) override
				{
					return {};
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

	} // namespace

	void register_core_node_types(registry& r)
	{
		r.add(make<previous_frame_type>());
	}

} // namespace knurbs::graph::detail
