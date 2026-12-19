#include "knurbs/graph/templates.hpp"

#include <algorithm>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <utility>

#include "knurbs/core.hpp"
#include "knurbs/error.hpp"
#include "knurbs/log.hpp"
#include "graph-parse.hpp"
#include "subgraph.hpp"
#include "templates-impl.hpp"

namespace knurbs::graph {

	namespace detail {

		class template_library_impl final : public template_library {
			struct entry {
				template_header header;
				std::string     signature;
				ref<data>       file;
			};

			mutable std::mutex                                    mutex_;
			std::map<std::pair<std::string, std::uint32_t>, entry> entries_;
			weak<core>                                            core_;

			public:
			explicit template_library_impl(weak<core> c) : core_(std::move(c)) {}

			ref<graph> open(const data& file) const
			{
				auto c = core_.lock();
				if (!c) {
					throw error::core_gone("the core of the template library is gone");
				}
				return from_data(std::move(c), file);
			}

			void add_directory(const std::filesystem::path& directory)
			{
				std::error_code ec;
				if (!std::filesystem::is_directory(directory, ec)) {
					throw error::not_found("template folder " + directory.string() + " is not a directory");
				}
				std::vector<std::filesystem::path> files;
				for (auto& e : std::filesystem::directory_iterator(directory, ec)) {
					if (e.is_regular_file() && e.path().filename().string().ends_with(".knurbs-graph.json")) {
						files.push_back(e.path());
					}
				}
				std::ranges::sort(files);
				for (auto& path : files) {
					try {
						std::ifstream in(path, std::ios::binary);
						if (!in) {
							throw error::io("cannot read " + path.string());
						}
						std::ostringstream text;
						text << in.rdbuf();
						add(data::from_json(text.str()));
					} catch (const std::exception& e) {
						if (auto c = core_.lock()) {
							c->logger()->warning("skipping template {}: {}", path.string(), e.what());
						}
					}
				}
			}

			// A copy of `file`, checked to be a template file; throws like add().
			static entry make_entry(const data& file)
			{
				entry e;
				e.file   = file.clone();
				e.header = read_header(*e.file);
				if (e.header.id.empty()) {
					throw error::invalid_argument("graph file has no template ID");
				}
				e.signature = knurbs::graph::signature(e.header);
				return e;
			}

			void add(ref<data> file)
			{
				if (!file) {
					throw error::invalid_argument("template file is empty");
				}
				entry           e = make_entry(*file);
				std::lock_guard guard(mutex_);
				auto            key = std::pair{e.header.id, e.header.version};
				entries_.insert_or_assign(std::move(key), std::move(e));
			}

			void import(const std::vector<ref<data>>& files, const std::vector<std::string>& bundled_ids)
			{
				// Everything is checked before anything is added: the files, and that none of them would replace an
				// installed template with other content.
				std::vector<entry> fresh;
				for (auto& file : files) {
					entry e = make_entry(*file);
					if (std::ranges::find(bundled_ids, e.header.id) != bundled_ids.end()) {
						continue; // the application's own
					}
					open(*e.file); // loads, as a compile will
					fresh.push_back(std::move(e));
				}
				auto conflict = [](const entry& e) {
					return error::already_exists("template " + e.header.id + " version " + std::to_string(e.header.version)
						+ " is installed with other content");
				};
				for (std::size_t i = 0; i < fresh.size(); ++i) {
					for (std::size_t j = 0; j < i; ++j) {
						if (fresh[j].header.id == fresh[i].header.id && fresh[j].header.version == fresh[i].header.version
							&& fresh[j].file->to_json() != fresh[i].file->to_json()) {
							throw conflict(fresh[i]);
						}
					}
				}
				std::lock_guard guard(mutex_);
				for (auto& e : fresh) {
					auto it = entries_.find(std::pair{e.header.id, e.header.version});
					if (it != entries_.end() && it->second.file->to_json() != e.file->to_json()) {
						throw conflict(e);
					}
				}
				for (auto& e : fresh) {
					auto key = std::pair{e.header.id, e.header.version};
					if (!entries_.contains(key)) {
						entries_.emplace(std::move(key), std::move(e));
					}
				}
			}

			std::vector<template_header> list() const
			{
				std::lock_guard              guard(mutex_);
				std::vector<template_header> result;
				for (auto& [key, e] : entries_) {
					result.push_back(e.header);
				}
				return result;
			}

			ref<data> find(std::string_view id, std::uint32_t version) const
			{
				std::lock_guard guard(mutex_);
				auto            it = entries_.find(std::pair{std::string(id), version});
				return it == entries_.end() ? ref<data>() : it->second.file;
			}

			ref<data> newest_compatible(std::string_view id, std::string_view sig) const
			{
				std::lock_guard guard(mutex_);
				ref<data>       best;
				for (auto& [key, e] : entries_) { // ascending versions per ID
					if (key.first == id && e.signature == sig) {
						best = e.file;
					}
				}
				return best;
			}
		};

	} // namespace detail

	std::string signature(const template_header& header)
	{
		auto ports = [](const std::vector<exposed_port>& list) {
			std::vector<std::string> items;
			for (auto& p : list) {
				items.push_back(p.name + ":" + p.type);
			}
			std::ranges::sort(items);
			return items;
		};
		std::vector<std::string> parameters;
		for (auto& p : header.parameters) {
			parameters.push_back(p.name);
		}
		std::ranges::sort(parameters);

		std::string result;
		auto        join = [&](const std::vector<std::string>& items) {
            for (std::size_t i = 0; i < items.size(); ++i) {
                result += (i ? ";" : "") + items[i];
            }
		};
		join(ports(header.inputs));
		result += '|';
		join(ports(header.outputs));
		result += '|';
		join(parameters);
		return result;
	}

	ref<template_library> template_library::create(ref<core> c)
	{
		if (!c) {
			throw error::invalid_argument("template library needs a core");
		}
		return make<detail::template_library_impl>(weak<core>(c));
	}

	void template_library::add_directory(const std::filesystem::path& directory)
	{
		static_cast<detail::template_library_impl*>(this)->add_directory(directory);
	}

	void template_library::add(ref<data> file)
	{
		static_cast<detail::template_library_impl*>(this)->add(std::move(file));
	}

	std::vector<template_header> template_library::list() const
	{
		return static_cast<const detail::template_library_impl*>(this)->list();
	}

	ref<data> template_library::find(std::string_view id, std::uint32_t version) const
	{
		return static_cast<const detail::template_library_impl*>(this)->find(id, version);
	}

	ref<data> template_library::newest_compatible(std::string_view id, std::string_view signature) const
	{
		return static_cast<const detail::template_library_impl*>(this)->newest_compatible(id, signature);
	}

	namespace detail {

		std::vector<template_port> read_template_ports(const data& settings)
		{
			std::vector<template_port> result;
			for (auto& e : read_array(settings, "template-ports", "template node")) {
				const std::string what      = "template node template-ports";
				auto              direction = read_string(*e, "direction", what);
				if (direction != "input" && direction != "output") {
					bad(what, "direction " + direction + " is neither input nor output");
				}
				result.push_back({read_string(*e, "name", what), direction == "output", read_string(*e, "type", what)});
			}
			return result;
		}

		template_use read_template_use(const data& settings)
		{
			template_use use;
			try {
				use.id        = settings.has("template-id") ? settings.get_string("template-id") : std::string();
				use.signature = settings.has("template-signature") ? settings.get_string("template-signature") : std::string();
				if (settings.has("template-version")) {
					auto v = settings.get_int("template-version");
					use.version = v < 0 || v > UINT32_MAX ? 0 : static_cast<std::uint32_t>(v);
				}
			} catch (const error::exception&) {
				// A wrongly typed setting reads as missing.
			}
			return use;
		}

		resolved_template resolve_template(const template_library* library, const data& settings)
		{
			if (!library) {
				return {};
			}
			template_use use = read_template_use(settings);

			auto ports_match = [&](const template_header& header) {
				std::vector<template_port> saved;
				try {
					saved = read_template_ports(settings);
				} catch (const error::invalid_argument&) {
					return false;
				}
				std::vector<template_port> found;
				for (auto& p : header.inputs) {
					found.push_back({p.name, false, p.type});
				}
				for (auto& p : header.outputs) {
					found.push_back({p.name, true, p.type});
				}
				auto key = [](const template_port& a, const template_port& b) {
					return std::tie(a.output, a.name) < std::tie(b.output, b.name);
				};
				std::ranges::sort(saved, key);
				std::ranges::sort(found, key);
				return saved == found;
			};

			if (!use.signature.empty()) {
				if (auto file = library->newest_compatible(use.id, use.signature)) {
					template_header header = read_header(*file);
					if (ports_match(header)) {
						return {file, std::move(header)};
					}
				}
			}
			if (auto file = library->find(use.id, use.version)) {
				return {file, read_header(*file)};
			}
			return {};
		}

		value_kind value_kind_of(const data& d, std::string_view key)
		{
			if (!d.has(key)) {
				return value_kind::none;
			}
			// The getters throw error::invalid_argument for a value of another type; get_double takes an integer too, so
			// integers are asked for first.
			auto is = [](auto get) {
				try {
					get();
					return true;
				} catch (const error::invalid_argument&) {
					return false;
				}
			};
			if (is([&] { d.get_bool(key); })) {
				return value_kind::boolean;
			}
			if (is([&] { d.get_int(key); })) {
				return value_kind::integer;
			}
			if (is([&] { d.get_double(key); })) {
				return value_kind::real;
			}
			if (is([&] { d.get_string(key); })) {
				return value_kind::string;
			}
			if (is([&] { d.get_object(key); })) {
				return value_kind::object;
			}
			return value_kind::array;
		}

		std::string describe_kind(value_kind kind)
		{
			switch (kind) {
			case value_kind::none:
				return "nothing";
			case value_kind::boolean:
				return "a bool";
			case value_kind::integer:
				return "an integer";
			case value_kind::real:
				return "a number";
			case value_kind::string:
				return "a string";
			case value_kind::object:
				return "an object";
			case value_kind::array:
				return "an array";
			}
			return "a value";
		}

		// Copies the value of `key` of `from` to `to`, whatever its type.
		bool copy_value(const data& from, std::string_view from_key, data& to, std::string_view key)
		{
			switch (value_kind_of(from, from_key)) {
			case value_kind::none:
				return false;
			case value_kind::boolean:
				to.set_bool(key, from.get_bool(from_key));
				break;
			case value_kind::integer:
				to.set_int(key, from.get_int(from_key));
				break;
			case value_kind::real:
				to.set_double(key, from.get_double(from_key));
				break;
			case value_kind::string:
				to.set_string(key, from.get_string(from_key));
				break;
			case value_kind::object:
				to.set_object(key, from.get_object(from_key)->clone());
				break;
			case value_kind::array: {
				auto copy  = data_array::create();
				auto array = from.get_array(from_key);
				for (std::size_t i = 0; i < array->size(); ++i) {
					copy->push_back(array->at(i)->clone());
				}
				to.set_array(key, copy);
				break;
			}
			}
			return true;
		}

		ref<graph> open_template(const template_library& library, const data& file)
		{
			return static_cast<const template_library_impl&>(library).open(file);
		}

	} // namespace detail

	namespace {

		ref<data_array> ports_array(const template_header& header)
		{
			auto array = data_array::create();
			for (bool output : {false, true}) {
				for (auto& p : output ? header.outputs : header.inputs) {
					auto d = data::create();
					d->set_string("name", p.name);
					d->set_string("direction", output ? "output" : "input");
					d->set_string("type", p.type);
					array->push_back(d);
				}
			}
			return array;
		}

	} // namespace

	ref<data> template_node_settings(const template_header& header)
	{
		auto settings = data::create();
		settings->set_string("template-id", header.id);
		settings->set_int("template-version", header.version);
		settings->set_string("template-signature", signature(header));
		settings->set_array("template-ports", ports_array(header));
		return settings;
	}

	ref<data> template_node_settings(const data& file)
	{
		template_header header   = read_header(file);
		auto            settings = template_node_settings(header);
		// The default of a parameter is what the template has for it now.
		for (auto& p : header.parameters) {
			for (auto& n : detail::read_array(file, "nodes", "graph file")) {
				if (detail::read_string(*n, "id", "graph node") == p.node.to_string() && n->has("settings")) {
					detail::copy_value(*n->get_object("settings"), p.key, *settings, p.name);
				}
			}
		}
		return settings;
	}

	namespace {

		// Calls `visit` with the settings of every template node among the `nodes` of a graph (a graph file, or the inner
		// graph of a repeat node), the ones inside repeat nodes too.
		void scan_nodes(const data& graph, const std::function<void(const data&)>& visit)
		{
			for (auto& n : detail::read_array(graph, "nodes", "graph")) {
				if (!n->has("type") || !n->has("settings")) {
					continue;
				}
				auto type     = n->get_string("type");
				auto settings = n->get_object("settings");
				if (type == template_node_type_id) {
					visit(*settings);
				} else if (type == detail::repeat_type_id && settings->has("graph")) {
					scan_nodes(*settings->get_object("graph"), visit);
				}
			}
		}

	} // namespace

	ref<data> export_collection(const snapshot& snap, const template_library& library, const std::vector<std::string>& bundled_ids)
	{
		auto                              templates = data_array::create();
		std::set<std::pair<std::string, std::uint32_t>> packed;
		std::vector<ref<data>>            pending; // settings of template nodes still to resolve

		auto resolve = [&](const data& settings) {
			auto resolved = detail::resolve_template(&library, settings);
			if (!resolved.file || std::ranges::find(bundled_ids, resolved.header.id) != bundled_ids.end()) {
				return; // not installed (the node shows as missing), or shipped with the application
			}
			if (!packed.insert({resolved.header.id, resolved.header.version}).second) {
				return;
			}
			templates->push_back(resolved.file->clone()); // the library's own stays as it is
			scan_nodes(*resolved.file, [&](const data& s) { pending.push_back(s.clone()); });
		};
		for (const node_record& n : snap.nodes()) {
			if (n.missing) {
				continue;
			}
			if (n.type_id == template_node_type_id) {
				pending.push_back(n.settings);
			} else if (n.type_id == detail::repeat_type_id && n.settings->has("graph")) {
				scan_nodes(*n.settings->get_object("graph"), [&](const data& s) { pending.push_back(s.clone()); });
			}
		}
		// Templates in the order they are found, so that the result does not depend on anything but the graph.
		for (std::size_t i = 0; i < pending.size(); ++i) {
			resolve(*pending[i]);
		}

		auto result = data::create();
		result->set_object("graph", to_data(snap));
		result->set_array("templates", templates);
		return result;
	}

	void import_collection(const data& collection, template_library& library, const std::vector<std::string>& bundled_ids)
	{
		static_cast<detail::template_library_impl&>(library).import(detail::read_array(collection, "templates", "collection"), bundled_ids);
	}

} // namespace knurbs::graph
