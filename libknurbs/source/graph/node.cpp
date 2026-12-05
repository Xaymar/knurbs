#include "knurbs/graph/node.hpp"

#include <utility>

#include "knurbs/error.hpp"

namespace knurbs::graph {

	process_context::process_context(timestamp time, const value_map& inputs, slot_settings_lookup lookup) noexcept
		: time_(time), inputs_(&inputs), lookup_(std::move(lookup))
	{}

	process_context::~process_context() = default;

	timestamp process_context::time() const noexcept
	{
		return time_;
	}

	const value_map& process_context::inputs() const noexcept
	{
		return *inputs_;
	}

	const data& process_context::slot_settings(std::string_view group, std::uint32_t slot) const
	{
		const data* d = lookup_ ? lookup_(group, slot) : nullptr;
		if (!d) {
			throw error::not_found("process_context: no settings for this slot");
		}
		return *d;
	}

	void process_context::report_format_change() noexcept
	{
		format_changed_ = true;
	}

	bool process_context::format_change_reported() const noexcept
	{
		return format_changed_;
	}

	type_kind node_type::kind() const noexcept
	{
		return type_kind::node;
	}

	std::vector<std::string> node_instance::active_inputs(const tick_info&) const
	{
		return {};
	}

} // namespace knurbs::graph
