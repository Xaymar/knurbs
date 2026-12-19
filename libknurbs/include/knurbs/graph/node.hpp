#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/export.hpp"
#include "knurbs/graph/types.hpp"
#include "knurbs/object.hpp"
#include "knurbs/ref.hpp"
#include "knurbs/registry.hpp"

namespace knurbs::graph {

	enum class node_flags : std::uint32_t {
		none         = 0,
		breaks_cycles = 1,
		clock_root   = 2,
	};

	constexpr node_flags operator|(node_flags a, node_flags b) noexcept
	{
		return static_cast<node_flags>(static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b));
	}

	constexpr node_flags operator&(node_flags a, node_flags b) noexcept
	{
		return static_cast<node_flags>(static_cast<std::uint32_t>(a) & static_cast<std::uint32_t>(b));
	}

	// Formats and values keyed by port key (see port_key).
	using format_map = std::map<std::string, ref<format>, std::less<>>;
	using value_map  = std::map<std::string, value, std::less<>>;

	// What a node is told about the tick it may be asked to take part in.
	struct tick_info {
		timestamp time;
		rate      root_rate;
	};

	// Shown as a warning in the editor (upload, download and CPU conversions are expensive).
	struct cost_hint {
		bool        expensive = false;
		std::string reason;
	};

	// What a node sees during process(). Passed by reference and only valid for that call; not storable.
	class KNURBS_API process_context {
		public:
		// Returns the settings of slot `slot` of the variadic group `group`, or null when there are none.
		using slot_settings_lookup = std::function<const data*(std::string_view group, std::uint32_t slot)>;

		// `inputs` and whatever `lookup` refers to must outlive the context.
		process_context(timestamp time, const value_map& inputs, slot_settings_lookup lookup = {}) noexcept;
		~process_context();
		process_context(const process_context&)            = delete;
		process_context& operator=(const process_context&) = delete;

		timestamp       time() const noexcept;
		const value_map& inputs() const noexcept;
		// Throws error::not_found when the slot has no settings.
		const data& slot_settings(std::string_view group, std::uint32_t slot) const;
		// Tells the executor that the output formats changed and have to be negotiated again.
		void report_format_change() noexcept;
		// True once report_format_change was called (for the executor).
		bool format_change_reported() const noexcept;

		private:
		timestamp            time_;
		const value_map*     inputs_;
		slot_settings_lookup lookup_;
		bool                 format_changed_ = false;
	};

	class node_instance;

	// A kind of node. This is a plugin interface: virtual functions are only ever appended.
	class KNURBS_API node_type : public knurbs::type {
		public:
		type_kind kind() const noexcept final;

		// The ID of the domain a graph must have for this node to be added to it; empty means any domain.
		virtual std::string_view domain() const noexcept = 0;
		// For menus only.
		virtual std::string_view category() const noexcept = 0;
		virtual port_set         ports(const data& settings) const = 0;
		virtual node_flags       flags() const noexcept
		{
			return node_flags::none;
		}
		virtual cost_hint cost(const data& /*settings*/) const
		{
			return {};
		}
		// Only for nodes with the clock_root flag.
		virtual std::optional<rate> clock_rate(const data& /*settings*/) const
		{
			return std::nullopt;
		}
		virtual ref<node_instance> create(const data& settings) const = 0;
		virtual void               migrate(data& /*settings*/, std::uint32_t /*from_version*/) const {}
	};

	// The running state of one node of a graph.
	class KNURBS_API node_instance : public object {
		public:
		// The instance runs with `settings` from now on (create() got the first ones). Called by the executor when a plan
		// with other settings first reaches the instance (lazily, on the first tick of that plan that runs it, or asks it
		// for active_inputs()), never while another call into it is in flight.
		virtual void update(const data& /*settings*/) {}
		// Format resolution while a plan is compiled, for the settings of that plan: the instance may still run under
		// an older plan meanwhile (with other settings), so these must not change its state.
		virtual format_map  output_formats(const format_map& inputs, const data& settings) = 0;
		virtual ref<format> wanted_format(std::string_view /*input*/, const ref<format>& offered, const data& /*settings*/)
		{
			return offered;
		}
		// The inputs needed for this tick; empty means all connected inputs. May be called before activate(), and on
		// another thread while process() runs.
		virtual std::vector<std::string> active_inputs(const tick_info& tick) const;
		virtual void                     activate() {}
		virtual void                     deactivate() {}
		// Never called twice at once for one instance; calls for different timestamps (ticks of different roots) come
		// in the order the threads get to the instance, not necessarily in timestamp order.
		virtual value_map process(process_context& ctx) = 0;
	};

} // namespace knurbs::graph
