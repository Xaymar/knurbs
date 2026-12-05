#include "knurbs/graph/templates.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <sstream>
#include <utility>

#include "knurbs/core.hpp"
#include "knurbs/error.hpp"
#include "knurbs/log.hpp"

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

			void add(ref<data> file)
			{
				if (!file) {
					throw error::invalid_argument("template file is empty");
				}
				entry e;
				e.header = read_header(*file);
				if (e.header.id.empty()) {
					throw error::invalid_argument("graph file has no template ID");
				}
				e.signature = knurbs::graph::signature(e.header);
				e.file      = std::move(file);
				std::lock_guard guard(mutex_);
				auto key = std::pair{e.header.id, e.header.version};
				entries_.insert_or_assign(std::move(key), std::move(e));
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

} // namespace knurbs::graph
