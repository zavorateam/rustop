// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <fcntl.h>
#include <iostream>
#include <sys/resource.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "btop_tools.hpp"
#include "btop_config.hpp"
#include "freebsd/btop_zfs.hpp"
#include "freebsd/btop_zfs_process.hpp"

TEST(freebsd_zfs, dataset_oid_keeps_pool_name_in_one_argument) {
	EXPECT_STREQ(FreeBSD::Zfs::zpool_executable(false), "/sbin/zpool");
	EXPECT_STREQ(FreeBSD::Zfs::zpool_executable(true), "/usr/local/sbin/zpool");
	auto zpool_args = FreeBSD::Zfs::zpool_list_arguments();
	ASSERT_EQ(zpool_args, (FreeBSD::Zfs::Arguments{"zpool", "list", "-H", "-o", "name"}));
	auto zpool_argv = FreeBSD::Zfs::mutable_argv(zpool_args);
	ASSERT_EQ(zpool_argv.size(), 6u);
	for (size_t i = 0; i < zpool_args.size(); ++i) EXPECT_STREQ(zpool_argv[i], zpool_args[i].c_str());
	EXPECT_EQ(zpool_argv.back(), nullptr);

	for (const std::string pool : {"tank", "pool;touch /tmp/pwned", "$(touch /tmp/pwned)", "pool name"}) {
		auto sysctl_args = FreeBSD::Zfs::sysctl_dataset_arguments(pool);
		ASSERT_EQ(sysctl_args.size(), 2u);
		EXPECT_EQ(sysctl_args[0], "sysctl");
		EXPECT_EQ(sysctl_args[1], "kstat.zfs." + pool + ".dataset");
		auto sysctl_argv = FreeBSD::Zfs::mutable_argv(sysctl_args);
		ASSERT_EQ(sysctl_argv.size(), 3u);
		EXPECT_STREQ(sysctl_argv[0], "sysctl");
		EXPECT_STREQ(sysctl_argv[1], sysctl_args[1].c_str());
		EXPECT_EQ(sysctl_argv[2], nullptr);
	}
}

TEST(freebsd_zfs_process, executes_explicit_argv_without_shell_interpretation) {
	char marker_template[] = "/tmp/btop-shell-injection-XXXXXX";
	const int marker_fd = mkstemp(marker_template);
	ASSERT_NE(marker_fd, -1);
	close(marker_fd);
	ASSERT_EQ(unlink(marker_template), 0);
	const std::string pool_name = "$(touch " + std::string(marker_template) + "); pool";
	auto arguments = FreeBSD::Zfs::Arguments{"printf", "%s", pool_name};
	auto argv = FreeBSD::Zfs::mutable_argv(arguments);
	EXPECT_EQ(FreeBSD::Zfs::Process::run_command("/usr/bin/printf", argv.data()), pool_name);
	EXPECT_EQ(access(marker_template, F_OK), -1);
}

TEST(freebsd_zfs_process, captures_large_output_and_rejects_failed_commands) {
	const auto count_open_descriptors = [] {
		int count = 0;
		for (int fd = 0; fd < 256; ++fd) {
			if (fcntl(fd, F_GETFD) != -1) ++count;
		}
		return count;
	};
	const int descriptors_before = count_open_descriptors();
	auto output_arguments = FreeBSD::Zfs::Arguments{"printf", "%01000000d", "0"};
	auto output_argv = FreeBSD::Zfs::mutable_argv(output_arguments);
	EXPECT_EQ(FreeBSD::Zfs::Process::run_command("/usr/bin/printf", output_argv.data()).size(), 1000000u);

	auto missing_arguments = FreeBSD::Zfs::Arguments{"missing"};
	auto missing_argv = FreeBSD::Zfs::mutable_argv(missing_arguments);
	EXPECT_TRUE(FreeBSD::Zfs::Process::run_command("/definitely/not/a/btop-test-executable", missing_argv.data()).empty());

	auto failure_arguments = FreeBSD::Zfs::Arguments{"false"};
	auto failure_argv = FreeBSD::Zfs::mutable_argv(failure_arguments);
	EXPECT_TRUE(FreeBSD::Zfs::Process::run_command("/usr/bin/false", failure_argv.data()).empty());
	auto signal_arguments = FreeBSD::Zfs::Arguments{"sh", "-c", "kill -KILL $$"};
	auto signal_argv = FreeBSD::Zfs::mutable_argv(signal_arguments);
	EXPECT_TRUE(FreeBSD::Zfs::Process::run_command("/bin/sh", signal_argv.data()).empty());
	EXPECT_EQ(count_open_descriptors(), descriptors_before);
}

TEST(freebsd_zfs_process, handles_closed_standard_descriptors) {
	for (const bool close_stdin : {false, true}) {
		int result_pipe[2];
		ASSERT_EQ(pipe(result_pipe), 0);
		const pid_t child = fork();
		ASSERT_NE(child, -1);
		if (child == 0) {
			close(result_pipe[0]);
			close(STDOUT_FILENO);
			if (close_stdin) close(STDIN_FILENO);
			auto arguments = FreeBSD::Zfs::Arguments{"printf", "%s", "ok"};
			auto argv = FreeBSD::Zfs::mutable_argv(arguments);
			const auto output = FreeBSD::Zfs::Process::run_command("/usr/bin/printf", argv.data());
			const char result = output == "ok" ? '1' : '0';
			(void)write(result_pipe[1], &result, 1);
			_exit(0);
		}
		close(result_pipe[1]);
		char result{};
		ASSERT_EQ(read(result_pipe[0], &result, 1), 1);
		close(result_pipe[0]);
		int status{};
		ASSERT_EQ(waitpid(child, &status, 0), child);
		ASSERT_TRUE(WIFEXITED(status));
		EXPECT_EQ(result, '1');
	}
}

TEST(freebsd_zfs_process, reports_pipe_and_waitpid_failures) {
	const pid_t pipe_failure_child = fork();
	ASSERT_NE(pipe_failure_child, -1);
	if (pipe_failure_child == 0) {
		const rlimit no_descriptors{0, 0};
		if (setrlimit(RLIMIT_NOFILE, &no_descriptors) != 0) _exit(2);
		auto arguments = FreeBSD::Zfs::Arguments{"true"};
		auto argv = FreeBSD::Zfs::mutable_argv(arguments);
		_exit(FreeBSD::Zfs::Process::run_command("/usr/bin/true", argv.data()).empty() ? 0 : 1);
	}
	int status{};
	ASSERT_EQ(waitpid(pipe_failure_child, &status, 0), pipe_failure_child);
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(WEXITSTATUS(status), 0);

	struct sigaction ignore_sigchld{}, previous_sigchld{};
	ignore_sigchld.sa_handler = SIG_IGN;
	sigemptyset(&ignore_sigchld.sa_mask);
	ASSERT_EQ(sigaction(SIGCHLD, &ignore_sigchld, &previous_sigchld), 0);
	auto arguments = FreeBSD::Zfs::Arguments{"true"};
	auto argv = FreeBSD::Zfs::mutable_argv(arguments);
	const auto output = FreeBSD::Zfs::Process::run_command("/usr/bin/true", argv.data());
	ASSERT_EQ(sigaction(SIGCHLD, &previous_sigchld, nullptr), 0);
	EXPECT_TRUE(output.empty());
}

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
