// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>
#include <cerrno>
#include <unistd.h>

#include "btop_tools.hpp"
#include "btop_menu.hpp"
#include "btop_shared.hpp"
#include "btop_config.hpp"
#ifdef __linux__
	#include "linux/btop_cgroup.hpp"
#endif

TEST(tools, string_split) {
	EXPECT_EQ(Tools::ssplit(""), std::vector<std::string> {});
	EXPECT_EQ(Tools::ssplit("foo"), std::vector<std::string> { "foo" });
	{
		auto actual = Tools::ssplit("foo       bar         baz    ");
		auto expected = std::vector<std::string> { "foo", "bar", "baz" };
		EXPECT_EQ(actual, expected);
	}

	{
		auto actual = Tools::ssplit("foobo  oho  barbo  bo  bazbo", 'o');
		auto expected = std::vector<std::string> { "f", "b", "  ", "h", "  barb", "  b", "  bazb" };
		EXPECT_EQ(actual, expected);
	}
}


struct HumanizerCase {
	bool base10_sizes;
	std::string base10_bitrate;
	uint64_t value;
	bool shorten;
	size_t start;
	bool bit;
	bool per_second;
	std::string expected;
};

// Avoid GoogleTest's raw-object byte printer: struct padding is intentionally
// uninitialized and otherwise produces Valgrind false positives when a test
// parameter is printed in a failure message.
void PrintTo(const HumanizerCase& value, std::ostream* output) {
	*output << "HumanizerCase{" << std::boolalpha
		<< "base10_sizes=" << value.base10_sizes
		<< ", base10_bitrate=" << value.base10_bitrate
		<< ", value=" << value.value
		<< ", shorten=" << value.shorten
		<< ", start=" << value.start
		<< ", bit=" << value.bit
		<< ", per_second=" << value.per_second
		<< ", expected=" << value.expected << '}';
}

class FloatingHumanizerTest : public testing::TestWithParam<HumanizerCase> {
protected:
	bool old_base10_sizes;
	std::string old_base10_bitrate;

	void SetUp() override {
		old_base10_sizes = Config::getB("base_10_sizes");
		old_base10_bitrate = Config::getS("base_10_bitrate");
	}

	void TearDown() override {
		Config::set("base_10_sizes", old_base10_sizes);
		Config::set("base_10_bitrate", old_base10_bitrate);
	}
};

TEST_P(FloatingHumanizerTest, FormatsValue) {
	const auto& test = GetParam();
	Config::set("base_10_sizes", test.base10_sizes);
	Config::set("base_10_bitrate", test.base10_bitrate);

	const auto actual = Tools::floating_humanizer(
		test.value, test.shorten, test.start, test.bit, test.per_second);
	std::cout << "floating_humanizer(value=" << test.value
				<< ", shorten=" << std::boolalpha << test.shorten
				<< ", start=" << test.start
				<< ", bit=" << test.bit
				<< ", per_second=" << test.per_second
				<< ") -> \"" << actual << '"' << std::endl;

	EXPECT_EQ(actual, test.expected);
}

INSTANTIATE_TEST_SUITE_P(
	Branches,
	FloatingHumanizerTest,
	testing::Values(
		HumanizerCase{false,  "Auto",     0, false, 0, false, false, "0.00 Byte"},
		HumanizerCase{false,  "Auto",  1024, false, 0, false, false, "1.00 KiB"},
		HumanizerCase{true ,  "Auto",  1000, false, 0, false, false, "1.00 kB"},
		HumanizerCase{false,  "Auto",     1,  true, 0, false, false, "1.0B"},
		HumanizerCase{false,  "Auto", 10240,  true, 0, false, false, "10K"},
		HumanizerCase{false,  "Auto",     0, false, 2, false, false, "0.00 MiB"},
		HumanizerCase{false,  "True",   125, false, 0,  true,  true, "1.00 kbps"},
		HumanizerCase{true , "False",   128, false, 0,  true,  true, "1.00 Kibps"},
		HumanizerCase{false,  "Auto",  1024, false, 0, false,  true, "1.00 KiB/s"})
);

struct HumanizerRoundingPoint {
	uint64_t hundredths;
	const string full;
	const string shortened;
};

const std::array humanizer_rounding_points{
	HumanizerRoundingPoint{  104,   "1.04",   "1.0"},
	HumanizerRoundingPoint{  106,   "1.06",   "1.1"},
	HumanizerRoundingPoint{  114,   "1.14",   "1.1"},
	HumanizerRoundingPoint{  116,   "1.16",   "1.2"},
	HumanizerRoundingPoint{  149,   "1.49",   "1.5"},
	HumanizerRoundingPoint{  150,   "1.50",   "1.5"},
	HumanizerRoundingPoint{  994,   "9.94",   "9.9"},
	HumanizerRoundingPoint{  996,   "9.96",  "10"  },
	HumanizerRoundingPoint{  999,   "9.99",  "10"  },
	HumanizerRoundingPoint{ 1000,  "10.0" ,  "10"  },
	HumanizerRoundingPoint{ 1004,  "10.0" ,  "10"  },
	HumanizerRoundingPoint{ 1005,  "10.1" ,  "10"  },
	HumanizerRoundingPoint{ 1010,  "10.1" ,  "10"  },
	HumanizerRoundingPoint{ 1049,  "10.5" ,  "10"  },
	HumanizerRoundingPoint{ 1051,  "10.5" ,  "11"  },
	HumanizerRoundingPoint{ 1494,  "14.9" ,  "15"  },
	HumanizerRoundingPoint{ 1496,  "15.0" ,  "15"  },
	HumanizerRoundingPoint{ 1994,  "19.9" ,  "20"  },
	HumanizerRoundingPoint{ 1996,  "20.0" ,  "20"  },
	HumanizerRoundingPoint{ 9984,  "99.8" , "100"  },
	HumanizerRoundingPoint{ 9986,  "99.9" , "100"  },
	HumanizerRoundingPoint{ 9994,  "99.9" , "100"  },
	HumanizerRoundingPoint{ 9996, "100"   , "100"  },
	HumanizerRoundingPoint{49949, "499"   , "499"  },
	HumanizerRoundingPoint{49951, "500"   , "500"  },
	HumanizerRoundingPoint{99949, "999"   , "999"  },
	HumanizerRoundingPoint{99951,   "1.00",   "1.0"},
};

std::vector<HumanizerCase> make_humanizer_rounding_cases() {
	constexpr std::array<uint64_t, 5> unit_scales{
		1, 1000, 1000000, 1000000000, 1000000000000
	};
	constexpr std::array<const char*, 6> byte_units{
		"Byte", "kB", "MB", "GB", "TB", "PB"
	};
	constexpr std::array<const char*, 6> short_byte_units{
		"B", "k", "M", "G", "T", "P"
	};

	std::vector<HumanizerCase> cases;
	for (size_t magnitude = 0; magnitude < unit_scales.size(); ++magnitude) {
		for (const auto& point : humanizer_rounding_points) {
			const uint64_t nominator = point.hundredths * unit_scales[magnitude];
			const uint64_t denominator = 100;

			if (nominator % denominator != 0) continue;

			const uint64_t value = nominator / denominator;

			const bool is_lower_unit = (magnitude > 0) and (point.hundredths < 100);
			if ((magnitude >= unit_scales.size() - 1) and (point.hundredths >= 99950)) continue;
			const bool is_higher_unit = (magnitude < unit_scales.size() - 1) and (point.hundredths >= 99950);
			const size_t actual_magnitude = is_lower_unit ? magnitude - 1 : (is_higher_unit ? magnitude + 1 : magnitude);

			for (const bool shorten : {false, true}) {
				const string expected = shorten
					? point.shortened + short_byte_units[actual_magnitude]
					: point.full + " " + byte_units[actual_magnitude];

				cases.push_back(HumanizerCase{
					true,
					"Auto",
					value,
					shorten,
					0,
					false,
					false,
					expected
				});
			}
		}
	}
	return cases;
}

const std::vector<HumanizerCase> humanizer_rounding_cases = make_humanizer_rounding_cases();

INSTANTIATE_TEST_SUITE_P(
		Rounding,
		FloatingHumanizerTest,
		testing::ValuesIn(humanizer_rounding_cases)
);


TEST(tools, terminal_control_sequences_are_removed) {
	EXPECT_EQ(Tools::replace_terminal_control("plain\x1B[31mred\x1B[0m!"), "plainred!");
	EXPECT_EQ(Tools::replace_terminal_control("left\x1B]52;c;clipboard\a" "right"), "leftright");
	EXPECT_EQ(Tools::replace_terminal_control("left\x1BP1;2|private-data\x1B\\" "right"), "leftright");
	EXPECT_EQ(Tools::replace_terminal_control("left\xC2\x9B" "2Jright"), "leftright");
	EXPECT_EQ(Tools::replace_terminal_control("left\xC2\x9D" "52;c;clipboard\xC2\x9C" "right"), "leftright");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xE2\x80\xAE" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xE2\x80\x8B" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xE2\x81\xA0" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xEF\xBB\xBF" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xC2\xAD" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xE1\xA0\x8E" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xE2\x81\xA1" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xE2\x81\xA2\xE2\x81\xA3\xE2\x81\xA4\xE2\x81\xA5" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xEF\xBF\xB9" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xEF\xBF\xBA\xEF\xBF\xBB" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xF3\xA0\x80\x81" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xF3\xA0\x80\xA0\xF3\xA0\x81\xBF" "hidden"), "safehidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xE2\x80\xA8" "hidden"), "safe hidden");
	EXPECT_EQ(Tools::replace_terminal_control("safe\xE2\x80\xA9" "hidden"), "safe hidden");
	EXPECT_EQ(Tools::replace_terminal_control("left\x1B(Bright"), "leftright");
	EXPECT_EQ(Tools::replace_terminal_control("safe\ntext"), "safe text");

	std::string invalid_utf8 = "before";
	invalid_utf8.push_back(static_cast<char>(0xFF));
	invalid_utf8 += "after";
	EXPECT_EQ(Tools::replace_terminal_control(invalid_utf8), "before after");
	EXPECT_EQ(Tools::replace_terminal_control(std::string("a\xE0\x80\x80" "b", 5)), "a   b");
	EXPECT_EQ(Tools::replace_terminal_control(std::string("a\xF4\x90\x80\x80" "b", 6)), "a    b");
	EXPECT_EQ(Tools::replace_terminal_control(std::string("a\xE2\x82" "Xb", 5)), "a  Xb");
	EXPECT_EQ(Tools::replace_terminal_control(std::string("left\x1B(\xFF" "right", 12)), "leftright");

	EXPECT_EQ(Tools::replace_terminal_control("safe\x1B[31m", '\n'), "safe");
	for (int value = 0x80; value <= 0x9f; ++value) {
		std::string encoded{static_cast<char>(0xc2), static_cast<char>(value)};
		const auto sanitized = Tools::replace_terminal_control(encoded);
		if (value == 0x90 || value == 0x98 || value == 0x9b || value == 0x9c
			|| value == 0x9d || value == 0x9e || value == 0x9f)
			EXPECT_TRUE(sanitized.empty()) << value;
		else
			EXPECT_EQ(sanitized, " ") << value;
	}
}

TEST(menu, signal_name_lookup_rejects_out_of_range_signal_numbers) {
	EXPECT_TRUE(Menu::signal_name(-1).empty());
	EXPECT_TRUE(Menu::signal_name(0).empty());
	EXPECT_FALSE(Menu::signal_name(31).empty());
	EXPECT_TRUE(Menu::signal_name(32).empty());
	EXPECT_TRUE(Menu::signal_name(64).empty());
}

TEST(proc, process_actions_require_the_cached_process_start_identity) {
	const auto start_id = Proc::read_start_id(getpid());
	ASSERT_TRUE(start_id.has_value());
	ASSERT_NE(*start_id, 0U);

	{
		std::lock_guard lock{Proc::selected_identity_mutex};
		Proc::selected_process_pid = getpid();
		Proc::selected_process_start_id = *start_id;
	}
	const auto identity = Proc::cached_identity(getpid());
	ASSERT_TRUE(identity.has_value());
	EXPECT_EQ(identity->start_id, *start_id);
	EXPECT_FALSE(Proc::cached_identity(getpid() + 1).has_value());
	const int signal_result = Proc::send_signal(*identity, 0);
	EXPECT_TRUE(signal_result == 0 || signal_result == ENOSYS);

	const Proc::ProcessIdentity stale_identity{getpid(), *start_id + 1};
	EXPECT_EQ(Proc::send_signal(stale_identity, 0), ESTALE);
	EXPECT_EQ(Proc::set_priority(stale_identity, 0), ESTALE);
	const Proc::ProcessIdentity invalid_identity{getpid(), 0};
	EXPECT_EQ(Proc::send_signal(invalid_identity, 0), ESTALE);
	EXPECT_EQ(Proc::set_priority(invalid_identity, 0), ESTALE);

	{
		std::lock_guard lock{Proc::selected_identity_mutex};
		Proc::selected_process_pid = 0;
		Proc::selected_process_start_id = 0;
	}
}

#ifdef __linux__
TEST(proc, linux_stat_parser_handles_parentheses_and_rejects_malformed_tokens) {
	uint64_t start_id{};
	std::string prefix = "123 (worker ) with spaces) S";
	for (int field = 1; field < 19; ++field) prefix += " " + std::to_string(field);
	const std::string valid = prefix + " 424242";
	ASSERT_TRUE(Proc::parse_linux_start_id(valid, start_id));
	EXPECT_EQ(start_id, 424242U);

	const std::string zero = prefix + " 0";
	EXPECT_FALSE(Proc::parse_linux_start_id(zero, start_id));
	const std::string truncated = prefix;
	EXPECT_FALSE(Proc::parse_linux_start_id(truncated, start_id));
	const std::string missing_close = "123 (worker S 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 424242";
	EXPECT_FALSE(Proc::parse_linux_start_id(missing_close, start_id));
}
#endif

TEST(proc, reset_identity_cache_discards_pid_keyed_metadata) {
	Proc::proc_info process{};
	process.pid = 123;
	process.name = "old process";
	process.cmd = "old command";
	process.user = "old user";
	process.prefix = "tree prefix";
	process.start_id = 1;
	process.start_id_valid = true;
	process.cpu_s = 2;
	process.cpu_t = 3;
	process.death_time = 4;
	process.depth = 5;
	process.tree_index = 6;
	process.collapsed = true;
	process.filtered = true;

	Proc::reset_identity_cache(process, 99);

	EXPECT_EQ(process.pid, 123U);
	EXPECT_TRUE(process.name.empty());
	EXPECT_TRUE(process.cmd.empty());
	EXPECT_TRUE(process.user.empty());
	EXPECT_TRUE(process.prefix.empty());
	EXPECT_EQ(process.start_id, 99U);
	EXPECT_TRUE(process.start_id_valid);
	EXPECT_EQ(process.cpu_s, 0U);
	EXPECT_EQ(process.cpu_t, 0U);
	EXPECT_EQ(process.death_time, 0U);
	EXPECT_EQ(process.depth, 0U);
	EXPECT_EQ(process.tree_index, 0U);
	EXPECT_FALSE(process.collapsed);
	EXPECT_FALSE(process.filtered);

	Proc::reset_identity_cache(process, 0, false);
	EXPECT_EQ(process.start_id, 0U);
	EXPECT_FALSE(process.start_id_valid);
}


#ifdef __linux__
TEST(cgroup, parses_cpu_and_memory_limits) {
	const auto cpu_limit = Cgroup::parse_cpu_max("150000 100000\n");
	ASSERT_TRUE(cpu_limit.has_value());
	EXPECT_DOUBLE_EQ(*cpu_limit, 1.5);
	EXPECT_DOUBLE_EQ(Cgroup::parse_cpu_max("150000\t100000\r\n").value(), 1.5);
	EXPECT_FALSE(Cgroup::parse_cpu_max("max 100000").has_value());
	EXPECT_EQ(Cgroup::parse_limit("4096\n").value(), 4096U);
	EXPECT_FALSE(Cgroup::parse_limit("max\n").has_value());
	EXPECT_FALSE(Cgroup::parse_limit("-1").has_value());
}

TEST(cgroup, parses_pressure_average_values) {
	Cgroup::pressure_info pressure;
	ASSERT_TRUE(Cgroup::parse_pressure(
		"some avg10=1.25 avg60=2.50 avg300=3.75 total=1000\n"
		"full avg10=0.25 avg60=0.50 avg300=0.75 total=200\n",
		pressure
	));
	ASSERT_TRUE(pressure.some_avg10.has_value());
	ASSERT_TRUE(pressure.full_avg10.has_value());
	EXPECT_DOUBLE_EQ(*pressure.some_avg10, 1.25);
	EXPECT_DOUBLE_EQ(*pressure.full_avg10, 0.25);
}

TEST(cgroup, resolves_unified_mount_and_decodes_mount_paths) {
	const auto path = Cgroup::locate_current_cgroup(
		"0::/user.slice/example.scope\n",
		"29 23 0:26 / /sys/fs/cgroup\\040unified rw,nosuid,nodev,noexec,relatime - cgroup2 cgroup rw\n"
	);
	ASSERT_TRUE(path.has_value());
	EXPECT_EQ(*path, std::filesystem::path("/sys/fs/cgroup unified/user.slice/example.scope"));
}

TEST(cgroup, rejects_parent_traversal) {
	EXPECT_FALSE(Cgroup::locate_current_cgroup(
		"0::/../../etc\n",
		"29 23 0:26 / /sys/fs/cgroup rw - cgroup2 cgroup rw\n"
	).has_value());
}
TEST(cgroup, collector_smoke_handles_host_namespace) {
	Cgroup::collect();
	const auto value = Cgroup::current();
	if (value.available) {
		EXPECT_FALSE(value.path.empty());

	}
}

TEST(cgroup, honors_parent_cgroup_limits) {
	const auto cgroup = Cgroup::locate_current_cgroup_location(
		"0::/tenant/container/worker\n",
		"29 23 0:26 / /sys/fs/cgroup rw - cgroup2 cgroup rw\n"
	);
	ASSERT_TRUE(cgroup.has_value());
	EXPECT_EQ(cgroup->group, std::filesystem::path("/sys/fs/cgroup/tenant/container/worker"));
	EXPECT_EQ(cgroup->mount_point, std::filesystem::path("/sys/fs/cgroup"));
}

#endif


TEST(tools, write_all_handles_small_frames_and_stalled_pipes) {
	int descriptors[2] = {-1, -1};
	ASSERT_EQ(::pipe(descriptors), 0);

	const auto close_descriptors = [&]() {
		if (descriptors[0] >= 0) {
			(void)::close(descriptors[0]);
			descriptors[0] = -1;
		}
		if (descriptors[1] >= 0) {
			(void)::close(descriptors[1]);
			descriptors[1] = -1;
		}
	};

	ASSERT_TRUE(Tools::write_all(descriptors[1], "frame", std::chrono::milliseconds(50)));
	std::array<char, 5> received{};
	EXPECT_EQ(::read(descriptors[0], received.data(), received.size()), 5);
	EXPECT_EQ(std::string(received.data(), received.size()), "frame");

	const int original_flags = ::fcntl(descriptors[1], F_GETFL);
	ASSERT_GE(original_flags, 0);
	ASSERT_EQ(::fcntl(descriptors[1], F_SETFL, original_flags | O_NONBLOCK), 0);

	std::array<char, 4096> filler{};
	for (;;) {
		const auto written = ::write(descriptors[1], filler.data(), filler.size());
		if (written > 0)
			continue;
		ASSERT_LT(written, 0);
		ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
		break;
	}
	ASSERT_EQ(::fcntl(descriptors[1], F_SETFL, original_flags), 0);

	const auto started = std::chrono::steady_clock::now();
	EXPECT_FALSE(Tools::write_all(descriptors[1], "blocked-frame", std::chrono::milliseconds(25)));
	EXPECT_LT(
		std::chrono::steady_clock::now() - started,
		std::chrono::milliseconds(500)
	);
	EXPECT_EQ(::fcntl(descriptors[1], F_GETFL), original_flags);

	close_descriptors();
}
