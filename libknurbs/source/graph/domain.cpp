#include "domain-impl.hpp"

#include <mutex>

#include "knurbs/core.hpp"
#include "knurbs/error.hpp"
#include "knurbs/naming.hpp"

namespace knurbs::graph {

	namespace detail {

		namespace {
			// The class of the list types, and the first part of their IDs.
			constexpr std::string_view list_class = "list";
		} // namespace

		void domain_impl::freeze() noexcept
		{
			frozen_.store(true, std::memory_order_release);
		}

		void domain_impl::add_type(std::string_view type_id, std::initializer_list<std::string_view> classes)
		{
			if (!naming::is_valid_key(type_id)) {
				throw error::invalid_argument("domain: invalid type ID: " + std::string(type_id));
			}
			if (type_id == list_class || list_element(type_id)) {
				throw error::invalid_argument("domain: list types are made by the domain: " + std::string(type_id));
			}
			std::set<std::string, std::less<>> class_set;
			for (std::string_view name : classes) {
				if (!naming::is_valid_key(name)) {
					throw error::invalid_argument("domain: invalid class name: " + std::string(name));
				}
				if (name == list_class) {
					throw error::invalid_argument("domain: the class list is for list types only");
				}
				class_set.emplace(name);
			}
			class_set.emplace("any");
			std::string list_id = list_type(type_id);
			if (!naming::is_valid_key(list_id)) {
				throw error::invalid_argument("domain: invalid type ID: " + list_id);
			}
			std::unique_lock lock(mutex_);
			if (frozen_.load(std::memory_order_acquire)) {
				throw error::unsupported("domain: a graph uses the domain: " + id_);
			}
			if (types_.contains(type_id)) {
				throw error::already_exists("domain: type already added: " + std::string(type_id));
			}
			// Every type has its list type (and a list type has none: there are no lists of lists).
			types_.emplace(std::string(type_id), std::move(class_set));
			types_.emplace(std::move(list_id), std::set<std::string, std::less<>>{std::string(list_class), "any"});
		}

		bool domain_impl::has_type(std::string_view type_id) const
		{
			std::shared_lock lock(mutex_);
			return types_.contains(type_id);
		}

		bool domain_impl::in_class(std::string_view type_id, std::string_view class_name) const
		{
			std::shared_lock lock(mutex_);
			auto             t = types_.find(type_id);
			return t != types_.end() && t->second.contains(class_name);
		}

		void domain_impl::set_bridge(std::string_view from_type, std::string_view to_type, std::string_view node_type_id)
		{
			if (!naming::is_valid_type_id(node_type_id)) {
				throw error::invalid_argument("domain: invalid node type ID: " + std::string(node_type_id));
			}
			if (list_element(from_type) || list_element(to_type)) {
				throw error::invalid_argument("domain: lists are not bridged: " + std::string(from_type) + " -> " + std::string(to_type));
			}
			std::unique_lock lock(mutex_);
			if (!types_.contains(from_type) || !types_.contains(to_type)) {
				throw error::invalid_argument("domain: bridge between unknown types: " + std::string(from_type) + " -> " + std::string(to_type));
			}
			bridges_[{std::string(from_type), std::string(to_type)}] = std::string(node_type_id);
		}

		std::optional<std::string> domain_impl::bridge(std::string_view from, std::string_view to) const
		{
			std::shared_lock lock(mutex_);
			auto             b = bridges_.find({std::string(from), std::string(to)});
			if (b == bridges_.end()) {
				return std::nullopt;
			}
			return b->second;
		}

		void domain_impl::set_converter(std::string_view type, ref<converter> conv)
		{
			if (!conv) {
				throw error::invalid_argument("domain: converter is empty");
			}
			std::unique_lock lock(mutex_);
			if (!types_.contains(type)) {
				throw error::invalid_argument("domain: converter for an unknown type: " + std::string(type));
			}
			converters_[std::string(type)] = std::move(conv);
		}

		ref<converter> domain_impl::converter_for(std::string_view type) const
		{
			std::shared_lock lock(mutex_);
			auto             c = converters_.find(type);
			return c == converters_.end() ? ref<converter>() : c->second;
		}

		void domain_registry_impl::add(ref<domain> d)
		{
			core_.check_alive();
			if (!d) {
				throw error::invalid_argument("domain registry: domain is empty");
			}
			const std::string id(d->id());
			std::unique_lock  lock(mutex_);
			core_.check_alive();
			if (domains_.contains(id)) {
				throw error::already_exists("domain registry: domain already registered: " + id);
			}
			domains_.emplace(id, std::move(d));
		}

		ref<domain> domain_registry_impl::find(std::string_view id) const
		{
			core_.check_alive();
			std::shared_lock lock(mutex_);
			auto             d = domains_.find(id);
			return d == domains_.end() ? ref<domain>() : d->second;
		}

		void freeze(domain& d)
		{
			static_cast<domain_impl&>(d).freeze();
		}

		namespace {
			constexpr std::string_view pipeline_id = "com.xaymar.knurbs.graph.pipeline";
		}

		void register_pipeline_domain(domain_registry& registry)
		{
			auto d = domain::create(pipeline_id);
			d->add_type("video-gpu", {"video"});
			d->add_type("video-cpu", {"video"});
			d->add_type("audio");
			d->add_type("packets");
			d->add_type("control");
			registry.add(std::move(d));
		}

	} // namespace detail

	ref<domain> domain::create(std::string_view id)
	{
		if (!naming::is_valid_type_id(id)) {
			throw error::invalid_argument("domain: invalid domain ID: " + std::string(id));
		}
		return make<detail::domain_impl>(id);
	}

	std::string_view domain::id() const noexcept
	{
		return static_cast<const detail::domain_impl*>(this)->id();
	}

	void domain::add_type(std::string_view type_id, std::initializer_list<std::string_view> classes)
	{
		static_cast<detail::domain_impl*>(this)->add_type(type_id, classes);
	}

	bool domain::has_type(std::string_view type_id) const
	{
		return static_cast<const detail::domain_impl*>(this)->has_type(type_id);
	}

	bool domain::in_class(std::string_view type_id, std::string_view class_name) const
	{
		return static_cast<const detail::domain_impl*>(this)->in_class(type_id, class_name);
	}

	void domain::set_bridge(std::string_view from_type, std::string_view to_type, std::string_view node_type_id)
	{
		static_cast<detail::domain_impl*>(this)->set_bridge(from_type, to_type, node_type_id);
	}

	std::optional<std::string> domain::bridge(std::string_view from, std::string_view to) const
	{
		return static_cast<const detail::domain_impl*>(this)->bridge(from, to);
	}

	void domain::set_converter(std::string_view type, ref<converter> conv)
	{
		static_cast<detail::domain_impl*>(this)->set_converter(type, std::move(conv));
	}

	ref<converter> domain::converter_for(std::string_view type) const
	{
		return static_cast<const detail::domain_impl*>(this)->converter_for(type);
	}

	void domain_registry::add(ref<domain> d)
	{
		static_cast<detail::domain_registry_impl*>(this)->add(std::move(d));
	}

	ref<domain> domain_registry::find(std::string_view id) const
	{
		return static_cast<const detail::domain_registry_impl*>(this)->find(id);
	}

	ref<domain> pipeline_domain(core& c)
	{
		auto d = c.graph_domains().find(detail::pipeline_id);
		if (!d) {
			throw error::not_found("domain registry: the pipeline domain is not registered");
		}
		return d;
	}

} // namespace knurbs::graph
