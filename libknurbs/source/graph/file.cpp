#include "knurbs/graph/file.hpp"

#include <set>
#include <string>
#include <utility>

#include "graph-impl.hpp"
#include "graph-parse.hpp"
#include "knurbs/core.hpp"
#include "knurbs/error.hpp"

namespace knurbs::graph {

	namespace {

		using detail::bad;
		using detail::read_array;
		using detail::read_id;
		using detail::read_int;
		using detail::read_string;

		void check_format(const data& file)
		{
			auto format = read_int(file, "format", "graph file");
			if (format > file_format) {
				throw error::version_mismatch("graph file: format " + std::to_string(format) + " is newer than the supported format "
					+ std::to_string(file_format));
			}
			if (format < 1) {
				bad("graph file", "format " + std::to_string(format) + " is not valid");
			}
		}

		std::string optional_string(const data& d, std::string_view key, const std::string& what)
		{
			return d.has(key) ? read_string(d, key, what) : std::string();
		}

		std::vector<exposed_port> read_ports(const data& file, std::string_view key)
		{
			std::vector<exposed_port> result;
			std::set<std::string>     names;
			const std::string         what = "graph file " + std::string(key);
			for (auto& e : read_array(file, key, what)) {
				exposed_port p{read_string(*e, "name", what), read_string(*e, "type", what), read_id(*e, "pin", what)};
				if (!names.insert(p.name).second) {
					bad(what, p.name + " is listed twice");
				}
				result.push_back(std::move(p));
			}
			return result;
		}

		ref<data_array> write_ports(const std::vector<exposed_port>& ports)
		{
			auto array = data_array::create();
			for (auto& p : ports) {
				auto d = data::create();
				d->set_string("name", p.name);
				d->set_string("type", p.type);
				d->set_string("pin", p.target.to_string());
				array->push_back(d);
			}
			return array;
		}

	} // namespace

	ref<data> to_data(const snapshot& snap, const template_header& header)
	{
		auto file = data::create();
		file->set_int("format", file_format);
		file->set_string("id", header.id);
		file->set_string("name", header.name);
		file->set_string("author", header.author);
		file->set_int("version", header.version);
		file->set_string("domain", snap.domain());
		file->set_array("inputs", write_ports(header.inputs));
		file->set_array("outputs", write_ports(header.outputs));

		auto parameters = data_array::create();
		for (auto& p : header.parameters) {
			auto d = data::create();
			d->set_string("name", p.name);
			d->set_string("node", p.node.to_string());
			d->set_string("key", p.key);
			parameters->push_back(d);
		}
		file->set_array("parameters", parameters);

		auto nodes = data_array::create();
		for (const node_record& n : snap.nodes()) {
			auto d = data::create();
			d->set_string("id", n.id.to_string());
			d->set_string("type", n.type_id);
			d->set_int("type-version", n.type_version);
			d->set_object("settings", n.settings->clone());
			auto slots = data_array::create();
			for (const slot_record& s : n.slots) {
				auto sd = data::create();
				sd->set_string("id", s.id.to_string());
				sd->set_string("group", s.group);
				sd->set_object("settings", s.settings->clone());
				slots->push_back(sd);
			}
			d->set_array("slots", slots);
			auto pins = data_array::create();
			for (const pin_record& p : n.pins) {
				auto pd = data::create();
				pd->set_string("id", p.id.to_string());
				pd->set_string("port", p.port.empty() ? p.key : p.port);
				if (!p.slot.is_nil()) {
					pd->set_string("slot", p.slot.to_string());
				}
				pins->push_back(pd);
			}
			d->set_array("pins", pins);
			nodes->push_back(d);
		}
		file->set_array("nodes", nodes);

		auto wires = data_array::create();
		for (const wire_record& w : snap.wires()) {
			auto d = data::create();
			d->set_string("from", w.from.to_string());
			d->set_string("to", w.to.to_string());
			wires->push_back(d);
		}
		file->set_array("wires", wires);

		auto published = data_array::create();
		for (const published_record& p : snap.published()) {
			auto d = data::create();
			d->set_string("name", p.name);
			d->set_string("pin", p.output.to_string());
			published->push_back(d);
		}
		file->set_array("published", published);
		return file;
	}

	template_header read_header(const data& file)
	{
		check_format(file);
		template_header header;
		header.id     = optional_string(file, "id", "graph file");
		header.name   = optional_string(file, "name", "graph file");
		header.author = optional_string(file, "author", "graph file");
		if (file.has("version")) {
			auto v = read_int(file, "version", "graph file");
			if (v < 0 || v > UINT32_MAX) {
				bad("graph file", "version is out of range");
			}
			header.version = static_cast<std::uint32_t>(v);
		}
		header.inputs  = read_ports(file, "inputs");
		header.outputs = read_ports(file, "outputs");
		for (auto& e : read_array(file, "parameters", "graph file parameters")) {
			const std::string what = "graph file parameters";
			header.parameters.push_back({read_string(*e, "name", what), read_id(*e, "node", what), read_string(*e, "key", what)});
		}
		return header;
	}

	ref<graph> from_data(ref<core> c, const data& file)
	{
		template_header header = read_header(file);
		auto            domain = read_string(file, "domain", "graph file");
		auto            parsed = detail::parse_graph(file, detail::graph_shape::file);

		std::set<uuid> nodes;
		std::set<uuid> pins;
		for (const node_record& n : parsed.nodes) {
			nodes.insert(n.id);
			for (const pin_record& p : n.pins) {
				pins.insert(p.id);
			}
		}
		for (auto& p : header.inputs) {
			if (!pins.contains(p.target)) {
				bad("graph file inputs", p.name + " names a pin that no node has");
			}
		}
		for (auto& p : header.outputs) {
			if (!pins.contains(p.target)) {
				bad("graph file outputs", p.name + " names a pin that no node has");
			}
		}
		for (auto& p : header.parameters) {
			if (!nodes.contains(p.node)) {
				bad("graph file parameters", p.name + " names a node that does not exist");
			}
		}

		std::vector<published_record> published;
		for (auto& e : read_array(file, "published", "graph file")) {
			const std::string what = "graph file published";
			published.push_back({read_string(*e, "name", what), read_id(*e, "pin", what)});
			if (!pins.contains(published.back().output)) {
				bad(what, published.back().name + " names a pin that no node has");
			}
		}

		auto  g    = graph::create(std::move(c), domain);
		auto& impl = static_cast<detail::graph_impl&>(*g);
		for (const node_record& n : parsed.nodes) {
			impl.add_node_with_id(n);
		}
		impl.load_links(parsed.wires, published);
		return g;
	}

} // namespace knurbs::graph
