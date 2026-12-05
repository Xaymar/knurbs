// A failed allocation anywhere in a tick leaves the executor usable: the tick may throw std::bad_alloc, but no result
// stays claimed (a later tick for the same time would wait for it forever), and no node stays counted as in use.
//
// The test replaces the global operator new of this executable, so that the N-th allocation the ticking thread makes
// after arming fails, once. Not with sanitizers (they bring their own allocator) or on Windows (the library is a DLL
// with its own allocator there).

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <thread>
#include <utility>
#include <vector>

#include "knurbs/core.hpp"
#include "knurbs/data.hpp"
#include "knurbs/graph/compiler.hpp"
#include "knurbs/graph/executor.hpp"
#include "knurbs/graph/graph.hpp"

#include "graph-fakes.hpp"
#include "test.hpp"

#if !defined(_WIN32) && !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
#define KNURBS_TEST_ALLOC_FAILURES 1

namespace {
	// Allocations of this thread until one fails; 0: none fails.
	thread_local std::int64_t fail_countdown = 0;
	// Set once the armed allocation failed.
	thread_local bool failed_once = false;
} // namespace

void* operator new(std::size_t size)
{
	if (fail_countdown > 0 && --fail_countdown == 0) {
		failed_once = true;
		throw std::bad_alloc();
	}
	if (void* p = std::malloc(size ? size : 1)) {
		return p;
	}
	throw std::bad_alloc();
}

void operator delete(void* p) noexcept
{
	std::free(p);
}

void operator delete(void* p, std::size_t) noexcept
{
	std::free(p);
}
#endif

using knurbs::core;
using knurbs::data;
using knurbs::ref;
using namespace knurbs::graph;

namespace {

	constexpr const char* source_id         = "com.example.fake.source";
	constexpr const char* sink_id           = "com.example.fake.sink";
	constexpr const char* previous_frame_id = "com.xaymar.knurbs.graph.previous-frame";
	constexpr const char* mix_id            = "com.example.fake.mix";
	constexpr const char* switch_id         = "com.example.fake.switch";

	struct fixture {
		ref<core>           c = core::create(core::options{"config", "cache"});
		ref<graph>          g;
		ref<instance_store> store = instance_store::create();
		ref<executor>       exec;

		fixture()
		{
			register_fakes(*c);
			g = graph::create(c, fakes_detail::pipeline_id);
			executor::options o;
			o.workers = 1;
			exec      = executor::create(c, store, std::move(o));
		}

		void compile_now()
		{
			auto p = compile(*g->snapshot(), c->registry(), *store);
			assert_true(p->disabled().empty());
			exec->set_plan(p);
		}
	};

	timestamp at(std::int64_t k)
	{
		return tick_time(rate{60, 1}, k);
	}

	// Runs exec->tick(root, t) on another thread; false when it did not return within 5 s.
	bool tick_returns(const ref<executor>& exec, node_id root, timestamp t)
	{
		auto done = std::make_shared<std::atomic<bool>>(false);
		std::thread([exec, root, t, done] {
			try {
				exec->tick(root, t);
			} catch (...) {
			}
			done->store(true);
		}).detach();
		auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!done->load() && std::chrono::steady_clock::now() < limit) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return done->load();
	}

} // namespace

// source -> previous-frame -> sink: every allocation of a tick in turn fails, once.
static void test_failed_allocation_leaves_no_claimed_result(void**)
{
#if KNURBS_TEST_ALLOC_FAILURES
	for (std::int64_t n = 1;; ++n) {
		fixture f;
		auto    src = f.g->add_node(source_id, data::create());
		auto    pfs = data::create();
		pfs->set_string("type", "video-cpu");
		auto prev = f.g->add_node(previous_frame_id, pfs);
		auto snk  = f.g->add_node(sink_id, data::create());
		f.g->connect({src, "out"}, {prev, "in"});
		f.g->connect({prev, "out"}, {snk, "in"});
		f.compile_now();
		f.exec->tick(snk, at(0));

		failed_once    = false;
		fail_countdown = n;
		try {
			f.exec->tick(snk, at(1));
		} catch (const std::bad_alloc&) {
		}
		fail_countdown = 0;
		if (!failed_once) {
			break; // the tick needed fewer than n allocations: every one of them was tried
		}
		if (!tick_returns(f.exec, snk, at(1)) || !tick_returns(f.exec, snk, at(2))) {
			fail_msg("a tick hung after allocation %lld of a tick failed", static_cast<long long>(n));
		}
	}
#endif
}

// source -> switch a, mix (no inputs) -> switch b, switch -> sink. Whatever allocation of a tick fails, the source is
// not counted as in use afterwards: once the switch picks b, it idles and is deactivated.
static void test_failed_allocation_leaves_no_user(void**)
{
#if KNURBS_TEST_ALLOC_FAILURES
	for (std::int64_t n = 1;; ++n) {
		fixture f;
		auto    src  = f.g->add_node(source_id, data::create());
		auto    mix  = f.g->add_node(mix_id, data::create());
		auto    pick = data::create();
		pick->set_string("pick", "a");
		auto sw  = f.g->add_node(switch_id, pick);
		auto snk = f.g->add_node(sink_id, data::create());
		f.g->connect({src, "out"}, {sw, "a"});
		f.g->connect({mix, "out"}, {sw, "b"});
		f.g->connect({sw, "out"}, {snk, "in"});
		f.compile_now();
		f.exec->tick(snk, at(0));

		failed_once    = false;
		fail_countdown = n;
		try {
			f.exec->tick(snk, at(1));
		} catch (const std::bad_alloc&) {
		}
		fail_countdown = 0;
		if (!failed_once) {
			break;
		}

		pick = data::create();
		pick->set_string("pick", "b");
		f.g->set_settings(sw, pick);
		f.compile_now();
		for (std::int64_t k = 60; k < 66; ++k) {
			f.exec->tick(snk, at(k));
		}
		bool failed = false;
		for (auto& d : f.exec->disabled()) {
			failed = failed || d.node == src;
		}
		auto& stats = *dynamic_cast<fakes_detail::fake_type&>(*f.c->registry().find(source_id)).stats;
		if (!failed && stats.activate.load() != stats.deactivate.load()) {
			fail_msg("the source stayed in use after allocation %lld of a tick failed", static_cast<long long>(n));
		}
	}
#endif
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_failed_allocation_leaves_no_claimed_result),
		cmocka_unit_test(test_failed_allocation_leaves_no_user),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
