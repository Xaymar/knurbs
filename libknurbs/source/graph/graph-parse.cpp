#include "graph-parse.hpp"

#include <cstdint>
#include <map>
#include <set>

#include "knurbs/error.hpp"

namespace knurbs::graph::detail {

	namespace {

		template<typename T, typename Get>
		T read(const data& d, std::string_view key, const std::string& what, Get get)
		{
			if (!d.has(key)) {
				bad(what, "missing " + std::string(key));
			}
			try {
				return get(d, key);
			} catch (const error::exception&) {
				bad(what, "wrong type of " + std::string(key));
			}
		}

	} // namespace

	void bad(const std::string& what, const std::string& why)
	{
		throw error::invalid_argument(what + ": " + why);
	}

	std::string read_string(const data& d, std::string_view key, const std::string& what)
	{
		return read<std::string>(d, key, what, [](const data& x, std::string_view k) { return x.get_string(k); });
	}

	std::int64_t read_int(const data& d, std::string_view key, const std::string& what)
	{
		return read<std::int64_t>(d, key, what, [](const data& x, std::string_view k) { return x.get_int(k); });
	}

	bool read_bool(const data& d, std::string_view key, const std::string& what)
	{
		return read<bool>(d, key, what, [](const data& x, std::string_view k) { return x.get_bool(k); });
	}

	ref<data> read_object(const data& d, std::string_view key, const std::string& what)
	{
		return read<ref<data>>(d, key, what, [](const data& x, std::string_view k) { return x.get_object(k); });
	}

	std::vector<ref<data>> read_array(const data& d, std::string_view key, const std::string& what)
	{
		std::vector<ref<data>> result;
		if (!d.has(key)) {
			return result;
		}
		auto array = read<ref<data_array>>(d, key, what, [](const data& x, std::string_view k) { return x.get_array(k); });
		for (std::size_t i = 0; i < array->size(); ++i) {
			result.push_back(array->at(i));
		}
		return result;
	}

	uuid read_id(const data& d, std::string_view key, const std::string& what)
	{
		auto id = uuid::parse(read_string(d, key, what));
		if (!id || id->is_nil()) {
			bad(what, std::string(key) + " is not a valid UUID");
		}
		return *id;
	}

	parsed_graph parse_graph(const data& graph, graph_shape shape)
	{
		const bool     file = shape == graph_shape::file;
		parsed_graph   result;
		std::set<uuid> seen;
		auto           claim = [&](const uuid& id, const std::string& what) {
            if (!seen.insert(id).second) {
                bad(what, "ID " + id.to_string() + " is used twice");
            }
		};
		std::map<pin_id, bool> pins; // pin -> is an output

		for (auto& n : read_array(graph, "nodes", "graph")) {
			node_record r;
			r.id = read_id(*n, "id", "graph node");
			claim(r.id, "graph node");
			std::string what = "graph node " + r.id.to_string();
			r.type_id        = read_string(*n, "type", what);
			const char* version_key = file ? "type-version" : "version";
			if (n->has(version_key)) {
				auto v = read_int(*n, version_key, what);
				if (v < 0 || v > UINT32_MAX) {
					bad(what, std::string(version_key) + " is out of range");
				}
				r.type_version = static_cast<std::uint32_t>(v);
			} else {
				r.type_version = 0;
			}
			r.settings = n->has("settings") ? read_object(*n, "settings", what)->clone() : data::create();
			r.missing  = false;
			if (!file && n->has("bound")) {
				auto bound = read_object(*n, "bound", what);
				for (auto& k : bound->keys()) {
					r.bound_types.emplace(k, read_string(*bound, k, what));
				}
			}
			std::set<slot_id> slots;
			for (auto& s : read_array(*n, "slots", what)) {
				slot_id id = read_id(*s, "id", what + " slot");
				claim(id, what + " slot");
				slots.insert(id);
				r.slots.push_back({id, read_string(*s, "group", what + " slot"),
								   s->has("settings") ? read_object(*s, "settings", what + " slot")->clone() : data::create()});
			}
			for (auto& p : read_array(*n, "pins", what)) {
				std::string pin_what = what + " pin";
				pin_id      id       = read_id(*p, "id", pin_what);
				claim(id, pin_what);
				pin_record pin{id, {}, false, {}, {}};
				if (file) {
					pin.port = read_string(*p, "port", pin_what);
					pin.key  = pin.port;
					if (p->has("slot")) {
						pin.slot = read_id(*p, "slot", pin_what);
						if (!slots.contains(pin.slot)) {
							bad(pin_what, "slot " + pin.slot.to_string() + " is not a slot of the node");
						}
					}
				} else {
					pin.key    = read_string(*p, "key", pin_what);
					pin.output = read_bool(*p, "output", pin_what);
					pin.port   = pin.key;
				}
				pins.emplace(id, pin.output);
				r.pins.push_back(std::move(pin));
			}
			result.nodes.push_back(std::move(r));
		}

		for (auto& w : read_array(graph, "wires", "graph")) {
			wire_record r{read_id(*w, "from", "graph wire"), read_id(*w, "to", "graph wire")};
			auto        from = pins.find(r.from);
			auto        to   = pins.find(r.to);
			if (from == pins.end() || to == pins.end()) {
				bad("graph wire", r.from.to_string() + " to " + r.to.to_string() + " names a pin that no node has");
			}
			if (!file && (!from->second || to->second)) {
				bad("graph wire", r.from.to_string() + " to " + r.to.to_string() + " does not connect an output pin to an input pin");
			}
			result.wires.push_back(r);
		}
		return result;
	}

} // namespace knurbs::graph::detail
