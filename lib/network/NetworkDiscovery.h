/*
 * NetworkDiscovery.h, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */

#pragma once

#include "NetworkDefines.h"

#include <atomic>

class DLL_LINKAGE ServerDiscovery : public IServerDiscovery, public std::enable_shared_from_this<ServerDiscovery>
{
public:
	ServerDiscovery(NetworkContext & context, ServerDiscoveryCallback observer,
		boost::asio::ip::udp::endpoint discoveryEndpoint = {boost::asio::ip::address_v4::broadcast(), 3030});
	~ServerDiscovery();
	void start() override;
	void abort() override;
	static std::vector<std::string> ipAddresses();
	/// Probe the discovery port and selected game port before sending opt-in lobby packets.
	static bool probeHostPreview(const std::string & host, std::uint16_t tcpPort, std::uint16_t discoveryPort = 3030);

private:
	NetworkContext & context;
	ServerDiscoveryCallback observer;
	const boost::asio::ip::udp::endpoint discoveryEndpoint;
	std::atomic_bool active{false};
	// Socket, timer and discovered servers are accessed only on the network context.
	std::shared_ptr<boost::asio::ip::udp::socket> socket;
	std::shared_ptr<boost::asio::steady_timer> sendTimer;
	struct DiscoveryEntry
	{
		bool supportsPreview;
		std::chrono::steady_clock::time_point lastSeen;
	};
	std::map<std::pair<std::string, uint16_t>, DiscoveryEntry> discoveredServers;
	static constexpr auto serverExpiry = std::chrono::seconds(4);

	void stopOnContext();
	void asyncReceive();
	void sendProbes();
};

class ServerDiscoveryListener : public IServerDiscoveryListener, public std::enable_shared_from_this<ServerDiscoveryListener>
{
public:
	ServerDiscoveryListener(NetworkContext & context, IServerDiscoveryAnnouncer & announcer, uint16_t port = 3030);
	~ServerDiscoveryListener();
	void start() override;
	void stop() override;

private:
	void asyncReceive();
	NetworkContext & context;
	IServerDiscoveryAnnouncer & announcer;
	uint16_t port;
	std::shared_ptr<boost::asio::ip::udp::socket> socket;
	std::array<char, 1024> recvBuffer;
	boost::asio::ip::udp::endpoint remoteEndpoint;
};
