/*
 * LanRejoinTarget.h, part of VCMI engine
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

/// User-selected LAN host preserved in the recovery journal for a controlled client relaunch.
struct LanRejoinTarget
{
	std::string hostname;
	std::uint16_t port = 0;
	bool previewCapability = false;
	std::vector<std::string> playerNames{};
	bool loadGame = false;
	std::string approvedHostModsSha256{};

	std::string displayEndpoint() const
	{
		return (hostname.find(':') == std::string::npos ? hostname : "[" + hostname + "]")
			+ ":" + std::to_string(port);
	}
};
