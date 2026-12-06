// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace FreeBSD::Zfs {

	using Arguments = std::vector<std::string>;

	inline constexpr const char* zpool_executable(const bool has_ports_install) {
		return has_ports_install ? "/usr/local/sbin/zpool" : "/sbin/zpool";
	}

	inline Arguments zpool_list_arguments() {
		return {"zpool", "list", "-H", "-o", "name"};
	}

	inline std::string dataset_oid(const std::string_view pool_name) {
		return "kstat.zfs." + std::string(pool_name) + ".dataset";
	}

	inline Arguments sysctl_dataset_arguments(const std::string_view pool_name) {
		return {"sysctl", dataset_oid(pool_name)};
	}

	inline std::vector<char*> mutable_argv(Arguments& arguments) {
		std::vector<char*> argv;
		argv.reserve(arguments.size() + 1);
		for (auto& argument : arguments) argv.push_back(argument.data());
		argv.push_back(nullptr);
		return argv;
	}

} // namespace FreeBSD::Zfs
