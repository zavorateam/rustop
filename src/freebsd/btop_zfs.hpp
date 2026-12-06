// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>
#include <string_view>

namespace FreeBSD::Zfs {

	inline std::string dataset_oid(const std::string_view pool_name) {
		return "kstat.zfs." + std::string(pool_name) + ".dataset";
	}

} // namespace FreeBSD::Zfs
