#pragma once

#include "knurbs/registry.hpp"

namespace knurbs::graph::detail {

	// Registers the structural node types every core has (previous-frame, repeat, collect, index).
	void register_core_node_types(registry& r);

} // namespace knurbs::graph::detail
