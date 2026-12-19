#pragma once

#include <atomic>
#include <map>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>

#include "knurbs/core.hpp"
#include "knurbs/graph/domain.hpp"

namespace knurbs::graph::detail {

	// The ID of the pipeline domain (see pipeline_domain()).
	inline constexpr std::string_view pipeline_domain_id = "com.xaymar.knurbs.graph.pipeline";

	class domain_impl final : public domain {
		const std::string                                 id_;
		std::atomic<bool>                                 frozen_{false};
		mutable std::shared_mutex                         mutex_;
		std::map<std::string, std::set<std::string, std::less<>>, std::less<>> types_;
		std::map<std::pair<std::string, std::string>, std::string> bridges_;
		std::map<std::string, ref<converter>, std::less<>> converters_;

		public:
		explicit domain_impl(std::string_view id) : id_(id) {}

		std::string_view id() const noexcept
		{
			return id_;
		}
		void                       freeze() noexcept;
		void                       add_type(std::string_view type_id, std::initializer_list<std::string_view> classes);
		bool                       has_type(std::string_view type_id) const;
		bool                       in_class(std::string_view type_id, std::string_view class_name) const;
		void                       set_bridge(std::string_view from_type, std::string_view to_type, std::string_view node_type_id);
		std::optional<std::string> bridge(std::string_view from, std::string_view to) const;
		void                       set_converter(std::string_view type, ref<converter> conv);
		ref<converter>             converter_for(std::string_view type) const;
	};

	class domain_registry_impl final : public domain_registry {
		const core&                                  core_;
		mutable std::shared_mutex                    mutex_;
		std::map<std::string, ref<domain>, std::less<>> domains_;

		public:
		explicit domain_registry_impl(const core& c) noexcept : core_(c) {}

		void        add(ref<domain> d);
		ref<domain> find(std::string_view id) const;
	};

	// Registers the pipeline domain; called by core::create.
	void register_pipeline_domain(domain_registry& registry);

} // namespace knurbs::graph::detail
