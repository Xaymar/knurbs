#pragma once

#include <cstdint>
#include <exception>
#include <format>
#include <string>
#include <optional>
#include <type_traits>
#include <utility>

#include "executor-impl.hpp"
#include "knurbs/platform.hpp"

namespace knurbs::graph::detail {

	// What dispatch() returns: true for a call to a void function that returned, else the result; empty (false) when
	// the call threw or was skipped.
	template<class R>
	using dispatch_result = std::conditional_t<std::is_void_v<R>, bool, std::optional<R>>;

	// Disables the node and logs it, once per failure, at level::error; its instance is deactivated once no call is in
	// flight (see instance_holder::mark_failed). No executor lock may be held.
	inline void fail_node(exec_node& n, const char* what) noexcept
	{
		if (!n.state->fail(what, n.settings_gen)) {
			return;
		}
		if (n.holder && n.holder->mark_failed()) {
			n.holder->retire();
		}
		if (n.logger) {
			try {
				n.logger->write(log::level::error, std::format("graph: node {} ({}) disabled: {}", n.id.to_string(), n.type_id, what ? what : ""));
			} catch (...) {
			}
		}
	}

	// Every call into a node instance goes through here: `f(instance)` runs with strong references to the node and its
	// instance held for the call, and with no executor lock held (the caller's duty). A throw is caught and disables the
	// node; calls into a disabled node, or a node without an instance, are skipped. With `timed`, the wall time of a
	// call that returned is recorded as one run of the node.
	template<class F>
	auto dispatch(const ref<exec_node>& node, F&& f, bool timed = false)
		-> dispatch_result<std::invoke_result_t<F&, node_instance&>>
	{
		using R      = std::invoke_result_t<F&, node_instance&>;
		using result = dispatch_result<R>;

		ref<exec_node>     keep     = node;
		ref<node_instance> instance = keep ? keep->instance : ref<node_instance>();
		if (!instance || keep->state->is_failed()) {
			return result{};
		}
		const auto start = timed ? platform::now_ns() : 0;
		auto       done  = [&] {
			if (timed) {
				keep->state->record_run(static_cast<std::int64_t>(platform::now_ns() - start));
			}
		};
		try {
			if constexpr (std::is_void_v<R>) {
				f(*instance);
				done();
				return true;
			} else {
				result r{f(*instance)};
				done();
				return r;
			}
		} catch (const std::exception& e) {
			fail_node(*keep, e.what());
		} catch (...) {
			fail_node(*keep, "unknown exception");
		}
		return result{};
	}

} // namespace knurbs::graph::detail
