// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace Cgroup {
	struct location {
		std::filesystem::path group;
		std::filesystem::path mount_point;
	};

	struct pressure_info {
		std::optional<double> some_avg10;
		std::optional<double> full_avg10;
	};

	struct stats {
		bool available{};
		std::string path;
		std::optional<double> cpu_limit_cores;
		std::optional<double> cpu_usage_cores;
		std::optional<std::uint64_t> cpu_usage_usec;
		std::optional<std::uint64_t> nr_periods;
		std::optional<std::uint64_t> nr_throttled;
		std::optional<std::uint64_t> throttled_usec;
		std::optional<double> throttle_percent;
		std::optional<std::uint64_t> memory_current_bytes;
		std::optional<std::uint64_t> memory_limit_bytes;
		std::optional<std::uint64_t> memory_anon_bytes;
		std::optional<std::uint64_t> memory_file_bytes;
		std::optional<std::uint64_t> memory_shmem_bytes;
		pressure_info cpu_pressure;
		pressure_info memory_pressure;
		pressure_info io_pressure;
	};

	// An unlimited value ("max") and a malformed value both return nullopt.
	auto parse_limit(std::string_view value) -> std::optional<std::uint64_t>;
	auto parse_cpu_max(std::string_view value) -> std::optional<double>;
	auto parse_pressure(std::string_view content, pressure_info& result) -> bool;

	// Resolves the unified cgroup path against a cgroup2 mount from mountinfo.
	// Rejects non-absolute paths and traversal outside the mount root.
	auto locate_current_cgroup(std::string_view cgroup_file, std::string_view mountinfo)
		-> std::optional<std::filesystem::path>;
	auto locate_current_cgroup_location(std::string_view cgroup_file, std::string_view mountinfo)
		-> std::optional<location>;

	// Called by the Linux collector. All files are read-only and optional.
	void collect();
	[[nodiscard]] auto current() -> stats;
	[[nodiscard]] auto summary() -> std::string;
}
