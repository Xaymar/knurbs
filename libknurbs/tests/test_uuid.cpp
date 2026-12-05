#include <algorithm>
#include <chrono>
#include <cstdint>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "knurbs/uuid.hpp"

#include "test.hpp"

using knurbs::uuid;

namespace {

	int version_of(const uuid& u)
	{
		return u.bytes()[6] >> 4;
	}

	int variant_of(const uuid& u)
	{
		return u.bytes()[8] >> 6;
	}

	std::int64_t unix_ms_of(const uuid& u)
	{
		std::int64_t ms = 0;
		for (int i = 0; i < 6; ++i) {
			ms = (ms << 8) | u.bytes()[i];
		}
		return ms;
	}

} // namespace

static void test_generate_v7_fields(void**)
{
	auto u   = uuid::generate();
	auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	assert_int_equal(version_of(u), 7);
	assert_int_equal(variant_of(u), 2);
	assert_true(unix_ms_of(u) >= now - 1000 && unix_ms_of(u) <= now + 1000);
	assert_false(u.is_nil());
	assert_true(uuid{}.is_nil());
}

static void test_generate_unique_and_increasing(void**)
{
	std::vector<uuid> ids;
	ids.reserve(100'000);
	for (int i = 0; i < 100'000; ++i) {
		ids.push_back(uuid::generate());
	}
	for (std::size_t i = 1; i < ids.size(); ++i) {
		assert_true(ids[i - 1] < ids[i]);
	}

	std::vector<std::vector<uuid>> per_thread(4);
	std::vector<std::thread>       threads;
	for (auto& v : per_thread) {
		threads.emplace_back([&v] {
			v.reserve(25'000);
			for (int i = 0; i < 25'000; ++i) {
				v.push_back(uuid::generate());
			}
		});
	}
	for (auto& t : threads) {
		t.join();
	}
	std::set<uuid> all;
	for (auto& v : per_thread) {
		all.insert(v.begin(), v.end());
	}
	assert_int_equal(all.size(), 100'000);
}

static void test_derive_deterministic(void**)
{
	auto p = uuid::generate();
	auto q = uuid::generate();
	auto a = uuid::derive(p, "3/abc");
	assert_true(a == uuid::derive(p, "3/abc"));
	assert_true(a != uuid::derive(p, "3/abd"));
	assert_true(a != uuid::derive(q, "3/abc"));
	assert_int_equal(version_of(a), 8);
	assert_int_equal(variant_of(a), 2);

	// Fixed across platforms and runs.
	auto fixed = uuid::parse("01890a5d-ac96-774b-bcce-b302099a8057");
	assert_true(fixed.has_value());
	assert_true(uuid::derive(*fixed, "x") == uuid::derive(*fixed, "x"));
	// Golden values (also computed by an independent implementation of the algorithm), so that every platform derives
	// the same IDs for the nodes of an expanded template or repeat group.
	assert_string_equal(uuid::derive(*fixed, "x").to_string().c_str(), "3f10d545-5746-8060-ad6c-f5ea3499437b");
	assert_string_equal(uuid::derive(*fixed, "3/abc").to_string().c_str(), "7dc2faa1-9300-8266-bee1-cb1888195003");
	assert_string_equal(uuid::derive(*fixed, "").to_string().c_str(), "9e562b1c-cba9-83d3-b67f-61f1ed38cb0d");
	assert_true(std::hash<uuid>{}(a) == std::hash<uuid>{}(uuid::derive(p, "3/abc")));
}

static void test_parse_round_trip(void**)
{
	auto u = uuid::generate();
	auto s = u.to_string();
	assert_int_equal(s.size(), 36);
	assert_true(uuid::parse(s) == u);
	std::string upper = s;
	std::transform(upper.begin(), upper.end(), upper.begin(), [](char c) { return static_cast<char>(c >= 'a' && c <= 'f' ? c - 32 : c); });
	assert_true(uuid::parse(upper) == u);
	assert_true(uuid::parse("01890A5D-AC96-774B-BCCE-B302099A8057")->to_string() == "01890a5d-ac96-774b-bcce-b302099a8057");

	assert_false(uuid::parse("not-a-uuid").has_value());
	assert_false(uuid::parse(s.substr(0, 35)).has_value());
	std::string bad = s;
	bad[0]          = 'g';
	assert_false(uuid::parse(bad).has_value());
	std::string no_dash = s;
	no_dash[8]          = '0';
	assert_false(uuid::parse(no_dash).has_value());
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_generate_v7_fields),
		cmocka_unit_test(test_generate_unique_and_increasing),
		cmocka_unit_test(test_derive_deterministic),
		cmocka_unit_test(test_parse_round_trip),
	};
	return cmocka_run_group_tests(tests, nullptr, nullptr);
}
