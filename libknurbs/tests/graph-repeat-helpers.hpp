#pragma once

// Builders for the settings of repeat groups (the graph file shape of their inner graph), shared by the graph tests.

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "knurbs/data.hpp"
#include "knurbs/ref.hpp"
#include "knurbs/uuid.hpp"

namespace repeat_helpers {

	using knurbs::data;
	using knurbs::data_array;
	using knurbs::ref;
	using knurbs::uuid;

	// The graph file shape of a node with an `in` and an `out` pin, or other pins.
	struct pin {
		uuid        id = uuid::generate();
		std::string key;
		bool        output;
	};

	struct inner_node {
		uuid                 id = uuid::generate();
		std::string          type;
		ref<data>            settings = data::create();
		std::vector<pin>     pins;

		const pin& in(const std::string& key = "in") const
		{
			return *std::ranges::find_if(pins, [&](const pin& p) { return !p.output && p.key == key; });
		}
		const pin& out(const std::string& key = "out") const
		{
			return *std::ranges::find_if(pins, [&](const pin& p) { return p.output && p.key == key; });
		}
	};

	inline inner_node pass_node(const char* type, ref<data> settings = data::create())
	{
		return {uuid::generate(), type, std::move(settings), {{uuid::generate(), "in", false}, {uuid::generate(), "out", true}}};
	}

	inline ref<data> graph_data(const std::vector<inner_node>& nodes, const std::vector<std::pair<uuid, uuid>>& wires = {})
	{
		auto result     = data::create();
		auto node_array = data_array::create();
		for (auto& n : nodes) {
			auto d = data::create();
			d->set_string("id", n.id.to_string());
			d->set_string("type", n.type);
			d->set_object("settings", n.settings);
			auto pins = data_array::create();
			for (auto& p : n.pins) {
				auto pd = data::create();
				pd->set_string("id", p.id.to_string());
				pd->set_string("key", p.key);
				pd->set_bool("output", p.output);
				pins->push_back(pd);
			}
			d->set_array("pins", pins);
			node_array->push_back(d);
		}
		auto wire_array = data_array::create();
		for (auto& [from, to] : wires) {
			auto d = data::create();
			d->set_string("from", from.to_string());
			d->set_string("to", to.to_string());
			wire_array->push_back(d);
		}
		result->set_array("nodes", node_array);
		result->set_array("wires", wire_array);
		return result;
	}

	struct entry {
		std::string name;
		uuid        pin;
		std::string type;
	};

	struct carried {
		std::string name;
		uuid        input_pin;
		uuid        output_pin;
		std::string type;
	};

	struct repeat_def {
		std::int64_t         count = 4;
		ref<data>            graph = graph_data({});
		std::vector<entry>   inputs;
		std::vector<entry>   outputs;
		std::vector<carried> carry;
		std::vector<entry>   collect;

		ref<data> settings() const
		{
			auto d = data::create();
			d->set_int("count", count);
			d->set_object("graph", graph);
			auto list = [&](const char* key, const std::vector<entry>& entries) {
				auto a = data_array::create();
				for (auto& e : entries) {
					auto x = data::create();
					x->set_string("name", e.name);
					x->set_string("pin", e.pin.to_string());
					x->set_string("type", e.type);
					a->push_back(x);
				}
				d->set_array(key, a);
			};
			list("inputs", inputs);
			list("outputs", outputs);
			list("collect", collect);
			auto a = data_array::create();
			for (auto& c : carry) {
				auto x = data::create();
				x->set_string("name", c.name);
				x->set_string("input-pin", c.input_pin.to_string());
				x->set_string("output-pin", c.output_pin.to_string());
				x->set_string("type", c.type);
				a->push_back(x);
			}
			d->set_array("carried", a);
			return d;
		}
	};

	// One node wired carried in to out, repeated `count` times.
	inline repeat_def carried_chain(const inner_node& n, std::int64_t count)
	{
		repeat_def r;
		r.count = count;
		r.graph = graph_data({n});
		r.carry = {{"v", n.in().id, n.out().id, "video-cpu"}};
		return r;
	}

	// The node of iteration `i` of the repeat node `rep` that is `inner` in its graph.
	inline uuid expanded(const uuid& rep, int i, const uuid& inner)
	{
		return uuid::derive(rep, std::to_string(i) + "/" + inner.to_string());
	}

} // namespace repeat_helpers
