// SPDX-License-Identifier: Apache-2.0

#include "btop_cgroup.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>


namespace {
	using Clock = std::chrono::steady_clock;
	constexpr std::size_t MAX_CGROUP_FILE_SIZE = 64 * 1024;
	constexpr double BYTES_PER_GIB = 1024.0 * 1024.0 * 1024.0;

	std::mutex stats_mutex;
	Cgroup::stats current_stats;
	std::optional<std::uint64_t> previous_cpu_usage_usec;
	std::optional<std::uint64_t> previous_nr_periods;
	std::optional<std::uint64_t> previous_nr_throttled;
	Clock::time_point previous_sample_time{};

	auto split_fields(std::string_view line) -> std::vector<std::string_view> {
		std::vector<std::string_view> fields;
		std::size_t offset = 0;
		while (offset < line.size()) {
			while (offset < line.size() && (line[offset] == ' ' || line[offset] == '\t' || line[offset] == '\r' || line[offset] == '\n'))
				++offset;
			if (offset == line.size())
				break;
			const auto end = line.find_first_of(" \t\r\n", offset);
			if (end == std::string_view::npos) {
				fields.push_back(line.substr(offset));
				break;
			}
			fields.push_back(line.substr(offset, end - offset));
			offset = end;
		}
		return fields;
	}

	auto unescape_mount_field(std::string_view field) -> std::string {
		std::string result;
		result.reserve(field.size());
		for (std::size_t i = 0; i < field.size(); ++i) {
			if (field[i] == '\\' && i + 3 < field.size()
				&& field[i + 1] >= '0' && field[i + 1] <= '7'
				&& field[i + 2] >= '0' && field[i + 2] <= '7'
				&& field[i + 3] >= '0' && field[i + 3] <= '7') {
				const auto value = static_cast<unsigned int>(field[i + 1] - '0') * 64U
					+ static_cast<unsigned int>(field[i + 2] - '0') * 8U
					+ static_cast<unsigned int>(field[i + 3] - '0');
				result.push_back(static_cast<char>(value));
				i += 3;
			}
			else {
				result.push_back(field[i]);
			}
		}
		return result;
	}

	template <typename T>
	auto parse_number(std::string_view value) -> std::optional<T> {
		T parsed{};
		const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
		if (result.ec != std::errc{} || result.ptr != value.data() + value.size())
			return std::nullopt;
		return parsed;
	}

	auto read_small_file(const std::filesystem::path& path) -> std::optional<std::string> {
		std::ifstream input(path);
		if (!input.is_open())
			return std::nullopt;

		std::string result;
		std::string line;
		while (std::getline(input, line)) {
			if (result.size() + line.size() + 1 > MAX_CGROUP_FILE_SIZE)
				return std::nullopt;
			result.append(line);
			result.push_back('\n');
		}
		if (input.bad())
			return std::nullopt;
		return result;
	}

	auto read_stat_value(std::string_view content, std::string_view key)
		-> std::optional<std::uint64_t> {
		std::size_t offset = 0;
		while (offset < content.size()) {
			const auto end = content.find('\n', offset);
			const auto line = content.substr(offset,
				(end == std::string_view::npos ? content.size() : end) - offset);
			const auto fields = split_fields(line);
			if (fields.size() >= 2 && fields.front() == key)
				return parse_number<std::uint64_t>(fields[1]);
			if (end == std::string_view::npos)
				break;
			offset = end + 1;
		}
		return std::nullopt;
	}

	auto format_decimal(double value) -> std::string {
		std::ostringstream output;
		output << std::fixed << std::setprecision(1) << value;
		return output.str();
	}
}

namespace Cgroup {
	auto parse_limit(std::string_view value) -> std::optional<std::uint64_t> {
		while (!value.empty() && (value.front() == ' ' || value.front() == '\t'
			|| value.front() == '\n' || value.front() == '\r'))
			value.remove_prefix(1);
		while (!value.empty() && (value.back() == ' ' || value.back() == '\t'
			|| value.back() == '\n' || value.back() == '\r'))
			value.remove_suffix(1);
		if (value.empty() || value == "max")
			return std::nullopt;
		return parse_number<std::uint64_t>(value);
	}

	auto parse_cpu_max(std::string_view value) -> std::optional<double> {
		const auto fields = split_fields(value);
		if (fields.size() < 2 || fields[0] == "max")
			return std::nullopt;
		const auto quota = parse_number<std::uint64_t>(fields[0]);
		const auto period = parse_number<std::uint64_t>(fields[1]);
		if (!quota || !period || *period == 0)
			return std::nullopt;
		return static_cast<double>(*quota) / static_cast<double>(*period);
	}

	auto parse_pressure(std::string_view content, pressure_info& result) -> bool {
		bool found = false;
		std::size_t offset = 0;
		while (offset < content.size()) {
			const auto end = content.find('\n', offset);
			const auto line = content.substr(offset,
				(end == std::string_view::npos ? content.size() : end) - offset);
			const auto fields = split_fields(line);
			if (!fields.empty() && (fields.front() == "some" || fields.front() == "full")) {
				std::optional<double> avg10;
				for (std::size_t i = 1; i < fields.size(); ++i) {
					if (!fields[i].starts_with("avg10="))
						continue;
					const auto raw = fields[i].substr(6);
					auto parsed = parse_number<double>(raw);
					if (parsed && *parsed >= 0.0)
						avg10 = *parsed;
					break;
				}
				if (fields.front() == "some")
					result.some_avg10 = avg10;
				else
					result.full_avg10 = avg10;
				found = found || avg10.has_value();
			}
			if (end == std::string_view::npos)
				break;
			offset = end + 1;
		}
		return found;
	}

	auto locate_current_cgroup_location(std::string_view cgroup_file, std::string_view mountinfo)
		-> std::optional<location> {
		std::string group_value;
		std::size_t offset = 0;
		while (offset < cgroup_file.size()) {
			const auto end = cgroup_file.find('\n', offset);
			const auto line = cgroup_file.substr(offset,
				(end == std::string_view::npos ? cgroup_file.size() : end) - offset);
			if (line.starts_with("0::")) {
				group_value = std::string(line.substr(3));
				break;
			}
			if (end == std::string_view::npos)
				break;
			offset = end + 1;
		}
		if (group_value.empty() || group_value.front() != '/')
			return std::nullopt;

		const std::filesystem::path raw_group_path(group_value);
		if (!raw_group_path.is_absolute())
			return std::nullopt;
		for (const auto& component : raw_group_path) {
			if (component == "..")
				return std::nullopt;
		}
		const std::filesystem::path group_path = raw_group_path.lexically_normal();

		offset = 0;
		while (offset < mountinfo.size()) {
			const auto end = mountinfo.find('\n', offset);
			const auto line = mountinfo.substr(offset,
				(end == std::string_view::npos ? mountinfo.size() : end) - offset);
			const auto separator = line.find(" - ");
			if (separator != std::string_view::npos) {
				const auto left = split_fields(line.substr(0, separator));
				const auto right = split_fields(line.substr(separator + 3));
				if (left.size() >= 5 && !right.empty() && right.front() == "cgroup2") {
					const std::filesystem::path mount_root =
						std::filesystem::path(unescape_mount_field(left[3])).lexically_normal();
					const std::filesystem::path mount_point =
						std::filesystem::path(unescape_mount_field(left[4])).lexically_normal();
					if (!mount_root.is_absolute() || !mount_point.is_absolute())
						return std::nullopt;

					const auto relative = group_path.lexically_relative(mount_root);
					if (relative.empty() && group_path != mount_root)
						continue;
					bool escapes = false;
					for (const auto& component : relative) {
						if (component == "..") {
							escapes = true;
							break;
						}
					}
					if (escapes)
						continue;

					const auto candidate = (mount_point / relative).lexically_normal();
					const auto beneath = candidate.lexically_relative(mount_point);
					for (const auto& component : beneath) {
						if (component == "..")
							escapes = true;
					}
					if (escapes)
						continue;
					return location{candidate, mount_point};
				}
			}
			if (end == std::string_view::npos)
				break;
			offset = end + 1;
		}
		return std::nullopt;
	}

	auto locate_current_cgroup(std::string_view cgroup_file, std::string_view mountinfo)
		-> std::optional<std::filesystem::path> {
		const auto resolved = locate_current_cgroup_location(cgroup_file, mountinfo);
		if (!resolved)
			return std::nullopt;
		return resolved->group;
	}

	namespace {
		auto effective_cpu_limit(const std::filesystem::path& group,
			const std::filesystem::path& mount_point) -> std::optional<double> {
			std::optional<double> effective;
			auto current = group;
			for (;;) {
				if (const auto content = read_small_file(current / "cpu.max")) {
					if (const auto limit = parse_cpu_max(*content))
						effective = effective ? std::min(*effective, *limit) : limit;
				}

				if (current == mount_point)
					break;
				const auto parent = current.parent_path();
				if (parent == current)
					break;
				const auto relative = parent.lexically_relative(mount_point);
				if (relative.empty() && parent != mount_point)
					break;
				bool escapes = false;
				for (const auto& component : relative) {
					if (component == "..") {
						escapes = true;
						break;
					}
				}
				if (escapes)
					break;
				current = parent;
			}
			return effective;
		}

		auto effective_memory_limit(const std::filesystem::path& group,
			const std::filesystem::path& mount_point) -> std::optional<std::uint64_t> {
			std::optional<std::uint64_t> effective;
			auto current = group;
			for (;;) {
				if (const auto content = read_small_file(current / "memory.max")) {
					if (const auto limit = parse_limit(*content))
						effective = effective ? std::min(*effective, *limit) : limit;
				}

				if (current == mount_point)
					break;
				const auto parent = current.parent_path();
				if (parent == current)
					break;
				const auto relative = parent.lexically_relative(mount_point);
				if (relative.empty() && parent != mount_point)
					break;
				bool escapes = false;
				for (const auto& component : relative) {
					if (component == "..") {
						escapes = true;
						break;
					}
				}
				if (escapes)
					break;
				current = parent;
			}
			return effective;
		}
	}

	void collect() {
		stats next;
		const auto cgroup_file = read_small_file("/proc/self/cgroup");
		const auto mountinfo = read_small_file("/proc/self/mountinfo");
		if (!cgroup_file || !mountinfo) {
			std::lock_guard lock(stats_mutex);
			current_stats = {};
			previous_cpu_usage_usec.reset();
			previous_nr_periods.reset();
			previous_nr_throttled.reset();
			previous_sample_time = {};
			return;
		}

		const auto resolved = locate_current_cgroup_location(*cgroup_file, *mountinfo);
		const auto group = resolved ? std::optional<std::filesystem::path>(resolved->group) : std::nullopt;
		if (!group) {
			std::lock_guard lock(stats_mutex);
			current_stats = {};
			previous_cpu_usage_usec.reset();
			previous_nr_periods.reset();
			previous_nr_throttled.reset();
			previous_sample_time = {};
			return;
		}

		next.path = group->string();
		next.available = true;

		next.cpu_limit_cores = effective_cpu_limit(resolved->group, resolved->mount_point);

		if (const auto value = read_small_file(*group / "cpu.stat")) {
			next.cpu_usage_usec = read_stat_value(*value, "usage_usec");
			next.nr_periods = read_stat_value(*value, "nr_periods");
			next.nr_throttled = read_stat_value(*value, "nr_throttled");
			next.throttled_usec = read_stat_value(*value, "throttled_usec");
		}

		if (const auto value = read_small_file(*group / "memory.current"))
			next.memory_current_bytes = parse_limit(*value);
		next.memory_limit_bytes = effective_memory_limit(resolved->group, resolved->mount_point);
		if (const auto value = read_small_file(*group / "memory.stat")) {
			next.memory_anon_bytes = read_stat_value(*value, "anon");
			next.memory_file_bytes = read_stat_value(*value, "file");
			next.memory_shmem_bytes = read_stat_value(*value, "shmem");
		}

		if (const auto value = read_small_file(*group / "cpu.pressure"))
			parse_pressure(*value, next.cpu_pressure);
		if (const auto value = read_small_file(*group / "memory.pressure"))
			parse_pressure(*value, next.memory_pressure);
		if (const auto value = read_small_file(*group / "io.pressure"))
			parse_pressure(*value, next.io_pressure);

		const auto now = Clock::now();
		{
			std::lock_guard lock(stats_mutex);
			if (next.cpu_usage_usec) {
				if (previous_cpu_usage_usec && *next.cpu_usage_usec >= *previous_cpu_usage_usec
					&& previous_sample_time != Clock::time_point{}) {
					const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
						now - previous_sample_time).count();
					if (elapsed > 0) {
						next.cpu_usage_cores = static_cast<double>(
							*next.cpu_usage_usec - *previous_cpu_usage_usec) / static_cast<double>(elapsed);
					}
				}
				previous_cpu_usage_usec = next.cpu_usage_usec;
				previous_sample_time = now;
			}
			else {
				previous_cpu_usage_usec.reset();
				previous_sample_time = {};
			}

			if (next.nr_periods && next.nr_throttled) {
				if (previous_nr_periods && previous_nr_throttled
					&& *next.nr_periods >= *previous_nr_periods
					&& *next.nr_throttled >= *previous_nr_throttled) {
					const auto period_delta = *next.nr_periods - *previous_nr_periods;
					const auto throttled_delta = *next.nr_throttled - *previous_nr_throttled;
					if (period_delta > 0) {
						next.throttle_percent = std::min(
							100.0, static_cast<double>(throttled_delta) * 100.0
								/ static_cast<double>(period_delta));
					}
				}
				previous_nr_periods = next.nr_periods;
				previous_nr_throttled = next.nr_throttled;
			}
			else {
				previous_nr_periods.reset();
				previous_nr_throttled.reset();
			}
			current_stats = std::move(next);
		}
	}

	auto current() -> stats {
		std::lock_guard lock(stats_mutex);
		return current_stats;
	}

	auto summary() -> std::string {
		const auto value = current();
		if (!value.available)
			return {};

		std::string result = "CG";
		if (value.cpu_usage_cores) {
			result += " C" + format_decimal(*value.cpu_usage_cores);
			if (value.cpu_limit_cores)
				result += "/" + format_decimal(*value.cpu_limit_cores) + "c";
			else
				result += "c";
		}
		else if (value.cpu_limit_cores) {
			result += " C/" + format_decimal(*value.cpu_limit_cores) + "c";
		}

		if (value.throttle_percent)
			result += " T" + format_decimal(*value.throttle_percent) + "%";

		if (value.memory_current_bytes) {
			result += " M" + format_decimal(static_cast<double>(*value.memory_current_bytes) / BYTES_PER_GIB);
			if (value.memory_limit_bytes)
				result += "/" + format_decimal(static_cast<double>(*value.memory_limit_bytes) / BYTES_PER_GIB) + "G";
			else
				result += "G";
		}

		if (value.cpu_pressure.some_avg10 || value.memory_pressure.some_avg10 || value.io_pressure.some_avg10) {
			result += " P";
			result += value.cpu_pressure.some_avg10 ? format_decimal(*value.cpu_pressure.some_avg10) : "-";
			result += "/";
			result += value.memory_pressure.some_avg10 ? format_decimal(*value.memory_pressure.some_avg10) : "-";
			result += "/";
			result += value.io_pressure.some_avg10 ? format_decimal(*value.io_pressure.some_avg10) : "-";
		}
		return result == "CG" ? std::string{} : result;
	}
}
